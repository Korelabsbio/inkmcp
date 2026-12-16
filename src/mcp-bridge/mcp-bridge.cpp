// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * InkMCP bridge: local TCP endpoint that lets an external MCP server drive
 * the running Inkscape instance.
 *
 * Added by Kore Anodos, 2026-12-15 (InkMCP fork of Inkscape 1.4.4).
 *
 * Design notes
 * - Networking uses the plain GIO C API (GSocketService). Its callbacks run on
 *   the default GLib main context, i.e. the Inkscape main thread, so document
 *   access needs no extra synchronisation. The C API is used instead of giomm
 *   to keep the module unchanged when porting to Inkscape 1.5 (glibmm 2.68).
 * - Requests are handled strictly one at a time: the next line is read only
 *   after the previous response has been written.
 * - Actions are looked up in the app, window and document action groups in the
 *   same order as activate_any_actions() (actions/actions-helper-gui.cpp).
 */

#include "mcp-bridge/mcp-bridge.h"

#include <cstdlib>
#include <string>
#include <tuple>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <giomm.h>
#include <glibmm.h>

#include "document.h"
#include "inkscape-application.h"
#include "inkscape-version.h"
#include "inkscape-window.h"
#include "xml/repr.h"

#include "mcp-bridge/third_party/json.hpp"

using json = nlohmann::json;

namespace Inkscape {
namespace MCPBridge {

namespace {

constexpr char const *BRIDGE_VERSION = "0.1.0";

struct State
{
    InkscapeApplication *app = nullptr;
    GSocketService *service = nullptr;
    GSocketConnection *conn = nullptr;
    GDataInputStream *in = nullptr;
    GOutputStream *out = nullptr;
};

State g;

// ---------------------------------------------------------------- helpers

struct BridgeError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

/// Parameter type string of an action ("" if the action takes no parameter).
std::string param_type_of(Glib::RefPtr<Gio::Action> const &action)
{
    if (!action) {
        return {};
    }
    GVariantType const *t = g_action_get_parameter_type(action->gobj());
    if (!t) {
        return {};
    }
    gchar *s = g_variant_type_dup_string(t);
    std::string r(s);
    g_free(s);
    return r;
}

/// Build a typed parameter from JSON, for the types also handled by
/// InkscapeApplication::parse_actions(): b, i, d, s, (dd).
Glib::VariantBase make_param(std::string const &type, json const &arg, std::string const &name)
{
    if (type.empty()) {
        if (!arg.is_null()) {
            throw BridgeError("action '" + name + "' takes no argument");
        }
        return Glib::VariantBase();
    }
    if (arg.is_null()) {
        // Same defaults as InkscapeApplication::parse_actions() (--actions):
        // a missing value means "" for strings and true for booleans.
        if (type == "s") return Glib::Variant<Glib::ustring>::create("");
        if (type == "b") return Glib::Variant<bool>::create(true);
        throw BridgeError("action '" + name + "' requires an argument of type " + type);
    }
    if (type == "b") {
        if (!arg.is_boolean()) throw BridgeError("argument of '" + name + "' must be boolean");
        return Glib::Variant<bool>::create(arg.get<bool>());
    }
    if (type == "i") {
        if (!arg.is_number_integer()) throw BridgeError("argument of '" + name + "' must be integer");
        return Glib::Variant<int>::create(arg.get<int>());
    }
    if (type == "d") {
        if (!arg.is_number()) throw BridgeError("argument of '" + name + "' must be a number");
        return Glib::Variant<double>::create(arg.get<double>());
    }
    if (type == "s") {
        if (!arg.is_string()) throw BridgeError("argument of '" + name + "' must be a string");
        return Glib::Variant<Glib::ustring>::create(arg.get<std::string>());
    }
    if (type == "(dd)") {
        if (!arg.is_array() || arg.size() != 2 || !arg[0].is_number() || !arg[1].is_number()) {
            throw BridgeError("argument of '" + name + "' must be [number, number]");
        }
        return Glib::Variant<std::tuple<double, double>>::create({arg[0].get<double>(), arg[1].get<double>()});
    }
    throw BridgeError("unsupported parameter type '" + type + "' for action '" + name + "'");
}

struct Target
{
    std::string group;
    Glib::RefPtr<Gio::Action> action;
};

/// Find an action in app, window, document groups (same order as activate_any_actions).
Target find_action(std::string const &name)
{
    auto *app = g.app;
    if (app->gio_app()->has_action(name)) {
        return {"app", app->gio_app()->lookup_action(name)};
    }
    if (auto *win = app->get_active_window(); win && win->has_action(name)) {
        return {"win", win->lookup_action(name)};
    }
    if (auto *doc = app->get_active_document(); doc && doc->getActionGroup()->has_action(name)) {
        return {"doc", doc->getActionGroup()->lookup_action(name)};
    }
    throw BridgeError("unknown action: " + name);
}

void activate_in_group(Target const &t, std::string const &name, Glib::VariantBase const &param)
{
    auto *app = g.app;
    if (t.group == "app") {
        app->gio_app()->activate_action(name, param);
    } else if (t.group == "win") {
        app->get_active_window()->activate_action(name, param);
    } else {
        app->get_active_document()->getActionGroup()->activate_action(name, param);
    }
}

/// Validate, then run one action. Returns the group it was found in.
std::string run_action(std::string const &name, json const &arg)
{
    auto t = find_action(name);
    if (!t.action || !t.action->get_enabled()) {
        throw BridgeError("action is disabled: " + name);
    }
    auto param = make_param(param_type_of(t.action), arg, name);
    activate_in_group(t, name, param);
    if (auto *doc = g.app->get_active_document()) {
        doc->ensureUpToDate();
    }
    return t.group;
}

SPDocument *require_document()
{
    auto *doc = g.app->get_active_document();
    if (!doc) {
        throw BridgeError("no active document");
    }
    return doc;
}

// --------------------------------------------------------------- commands

json cmd_list_actions()
{
    json out = json::array();
    auto *app = g.app;
    for (auto const &n : app->gio_app()->list_actions()) {
        auto type = param_type_of(app->gio_app()->lookup_action(n));
        out.push_back({{"name", n.raw()}, {"group", "app"},
                       {"param_type", type.empty() ? json(nullptr) : json(type)}});
    }
    if (auto *win = app->get_active_window()) {
        for (auto const &n : win->list_actions()) {
            auto type = param_type_of(win->lookup_action(n));
            out.push_back({{"name", n.raw()}, {"group", "win"},
                           {"param_type", type.empty() ? json(nullptr) : json(type)}});
        }
    }
    if (auto *doc = app->get_active_document()) {
        auto ag = doc->getActionGroup();
        for (auto const &n : ag->list_actions()) {
            auto type = param_type_of(ag->lookup_action(n));
            out.push_back({{"name", n.raw()}, {"group", "doc"},
                           {"param_type", type.empty() ? json(nullptr) : json(type)}});
        }
    }
    return {{"actions", out}};
}

json cmd_get_xml()
{
    auto *doc = require_document();
    return {{"svg", sp_repr_save_buf(doc->getReprDoc()).raw()}};
}

json cmd_render_png(json const &params)
{
    require_document();

    std::string path = params.value("path", std::string());
    if (path.empty()) {
        gchar *p = g_build_filename(g_get_tmp_dir(), "inkmcp-render.png", nullptr);
        path = p;
        g_free(p);
    }
    double dpi = params.value("dpi", 96.0);
    std::string area = params.value("area", std::string("page"));
    if (area != "page" && area != "drawing") {
        throw BridgeError("area must be 'page' or 'drawing'");
    }

    g_remove(path.c_str()); // stale file must not be mistaken for a fresh render

    run_action("export-type", "png");
    run_action("export-filename", path);
    run_action("export-overwrite", true);
    run_action("export-dpi", dpi);
    run_action("export-area-page", area == "page");
    run_action("export-area-drawing", area == "drawing");
    run_action("export-do", nullptr);

    GStatBuf st;
    if (g_stat(path.c_str(), &st) != 0 || st.st_size == 0) {
        throw BridgeError("export produced no file: " + path);
    }
    return {{"path", path}, {"bytes", static_cast<long long>(st.st_size)}};
}

json dispatch(std::string const &cmd, json const &params)
{
    if (cmd == "ping") {
        return {{"pong", true}};
    }
    if (cmd == "version") {
        return {{"inkscape", Inkscape::version_string}, {"bridge", BRIDGE_VERSION}};
    }
    if (cmd == "list_actions") {
        return cmd_list_actions();
    }
    if (cmd == "run_action") {
        std::string name = params.value("name", std::string());
        if (name.empty()) {
            throw BridgeError("missing params.name");
        }
        json arg = params.contains("arg") ? params["arg"] : json(nullptr);
        return {{"group", run_action(name, arg)}};
    }
    if (cmd == "get_xml") {
        return cmd_get_xml();
    }
    if (cmd == "render_png") {
        return cmd_render_png(params);
    }
    throw BridgeError("unknown command: " + cmd);
}

std::string handle_line(char const *line)
{
    json resp;
    json req = json::parse(line, nullptr, false);
    if (req.is_discarded() || !req.is_object()) {
        resp = {{"id", nullptr}, {"ok", false}, {"error", "invalid JSON request"}};
        return resp.dump() + "\n";
    }
    resp["id"] = req.contains("id") ? req["id"] : json(nullptr);
    try {
        std::string cmd = req.value("cmd", std::string());
        json params = req.contains("params") && req["params"].is_object() ? req["params"] : json::object();
        resp["result"] = dispatch(cmd, params);
        resp["ok"] = true;
    } catch (std::exception const &e) {
        resp["ok"] = false;
        resp["error"] = e.what();
    }
    // Replace invalid UTF-8 (e.g. odd file names) instead of throwing.
    return resp.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
}

// ----------------------------------------------------------- networking

void close_client()
{
    if (g.conn) {
        g_io_stream_close(G_IO_STREAM(g.conn), nullptr, nullptr);
    }
    g_clear_object(&g.in);
    g_clear_object(&g.conn);
    g.out = nullptr; // owned by the connection
}

void read_next();

void on_line(GObject *source, GAsyncResult *res, gpointer)
{
    GError *err = nullptr;
    gsize len = 0;
    gchar *line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(source), res, &len, &err);
    if (!line) {
        if (err) {
            g_message("InkMCP bridge: read error: %s", err->message);
            g_error_free(err);
        }
        close_client(); // EOF or error
        return;
    }
    std::string reply = handle_line(line);
    g_free(line);

    if (!g.out) {
        return;
    }
    if (!g_output_stream_write_all(g.out, reply.data(), reply.size(), nullptr, nullptr, &err)) {
        g_message("InkMCP bridge: write error: %s", err ? err->message : "?");
        g_clear_error(&err);
        close_client();
        return;
    }
    read_next();
}

void read_next()
{
    if (g.in) {
        g_data_input_stream_read_line_async(g.in, G_PRIORITY_DEFAULT, nullptr, on_line, nullptr);
    }
}

gboolean on_incoming(GSocketService *, GSocketConnection *conn, GObject *, gpointer)
{
    if (g.conn) {
        // One client at a time.
        g_io_stream_close(G_IO_STREAM(conn), nullptr, nullptr);
        return TRUE;
    }
    g.conn = G_SOCKET_CONNECTION(g_object_ref(conn));
    g.in = g_data_input_stream_new(g_io_stream_get_input_stream(G_IO_STREAM(conn)));
    g_data_input_stream_set_newline_type(g.in, G_DATA_STREAM_NEWLINE_TYPE_ANY);
    g.out = g_io_stream_get_output_stream(G_IO_STREAM(conn));
    g_message("InkMCP bridge: client connected");
    read_next();
    return TRUE;
}

} // namespace

void start(InkscapeApplication *app)
{
    if (g.service) {
        return;
    }
    char const *env = std::getenv("INKSCAPE_MCP_BRIDGE_PORT");
    if (!env || !*env) {
        return; // disabled by default
    }
    char *end = nullptr;
    long port = std::strtol(env, &end, 10);
    if (*end != '\0' || port < 1024 || port > 65535) {
        g_warning("InkMCP bridge: invalid INKSCAPE_MCP_BRIDGE_PORT '%s' (expected 1024-65535)", env);
        return;
    }

    g.app = app;
    g.service = g_socket_service_new();

    GInetAddress *loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    GSocketAddress *addr = g_inet_socket_address_new(loopback, static_cast<guint16>(port));
    GError *err = nullptr;
    gboolean ok = g_socket_listener_add_address(G_SOCKET_LISTENER(g.service), addr, G_SOCKET_TYPE_STREAM,
                                                G_SOCKET_PROTOCOL_TCP, nullptr, nullptr, &err);
    g_object_unref(addr);
    g_object_unref(loopback);

    if (!ok) {
        g_warning("InkMCP bridge: cannot listen on 127.0.0.1:%ld: %s", port, err ? err->message : "?");
        g_clear_error(&err);
        g_clear_object(&g.service);
        return;
    }

    g_signal_connect(g.service, "incoming", G_CALLBACK(on_incoming), nullptr);
    g_socket_service_start(g.service);
    g_message("InkMCP bridge %s listening on 127.0.0.1:%ld", BRIDGE_VERSION, port);
}

} // namespace MCPBridge
} // namespace Inkscape
