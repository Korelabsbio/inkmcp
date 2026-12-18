// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * InkMCP bridge: local TCP endpoint that lets an external MCP server drive
 * the running Inkscape instance.
 *
 * Added by Kore Anodos, 2026-12-15 (InkMCP fork of Inkscape 1.4.4).
 * F2 commands (doc_info, add_svg, set_attributes, delete_objects, select,
 * get_bbox, list_objects, set_current_layer, new_document) added 2026-12-16.
 * Fix 2026-12-16: the target layer must belong to the active document
 * (the "file-new" action creates a document without a window/desktop).
 * Fix 2026-12-16: all geometry is in root user units. SPItem::i2doc_affine()
 * includes the root viewBox scale (root->c2p, i.e. page px), so
 * i2anc_affine(item, root) is used instead.
 * F3 commands (set_page_size, save_document, save_copy, export_document,
 * open_document) and page size via SPDocument API added 2026-12-16.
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

#include <cctype>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <tuple>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <unistd.h> // close()
#include <giomm.h>
#include <glibmm.h>

#include "desktop.h"
#include "document-undo.h"
#include "document.h"
#include "event.h"
#include "extension/db.h"
#include "extension/extension.h"
#include "extension/output.h"
#include "extension/system.h"
#include "gc-anchored.h"
#include "id-clash.h"
#include "inkscape-application.h"
#include "inkscape-version.h"
#include "inkscape-window.h"
#include "io/sys.h"
#include "layer-manager.h"
#include "object/sp-defs.h"
#include "object/sp-item-group.h"
#include "object/sp-item.h"
#include "object/sp-root.h"
#include "selection.h"
#include "svg/svg.h"
#include "undo-stack-observer.h"
#include "util/cast.h"
#include "util/units.h"
#include "xml/node.h"
#include "xml/repr.h"

#include "mcp-bridge/third_party/json.hpp"

using json = nlohmann::json;

namespace Inkscape {
namespace MCPBridge {

namespace {

constexpr char const *BRIDGE_VERSION = "0.4.2";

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

/// Serialize the document as Inkscape saves it (SVG as the default namespace).
/// sp_repr_save_buf() uses the Inkscape namespace as default (svg:svg, ...),
/// and the writer that takes a namespace is file-only: go through a temp file.
json cmd_get_xml()
{
    auto *doc = require_document();
    gchar *tmp = nullptr;
    GError *err = nullptr;
    int fd = g_file_open_tmp("inkmcp-XXXXXX.svg", &tmp, &err);
    if (fd < 0) {
        std::string msg = err ? err->message : "unknown error";
        g_clear_error(&err);
        throw BridgeError("cannot create a temporary file: " + msg);
    }
    close(fd);
    std::string path(tmp);
    g_free(tmp);
    bool ok = sp_repr_save_file(doc->getReprDoc(), path.c_str(), SP_SVG_NS_URI);
    gchar *data = nullptr;
    gsize len = 0;
    if (ok) {
        ok = g_file_get_contents(path.c_str(), &data, &len, nullptr);
    }
    g_remove(path.c_str());
    if (!ok) {
        g_free(data);
        throw BridgeError("cannot serialize the document");
    }
    std::string svg;
    svg.reserve(len);
    for (gsize i = 0; i < len; ++i) {
        if (!(data[i] == '\r' && i + 1 < len && data[i + 1] == '\n')) {
            svg.push_back(data[i]); // text-mode fopen on Windows writes CRLF
        }
    }
    g_free(data);
    return {{"svg", svg}};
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


// ------------------------------------------------------------ F2 commands

constexpr char const *UNDO_ICON = "";

/// SVG user units per millimetre of the active document (from width and viewBox).
double user_per_mm(SPDocument *doc)
{
    double w_mm = doc->getWidth().value("mm");
    Geom::Rect vb = doc->getViewBox();
    if (w_mm <= 0 || vb.width() <= 0) {
        throw BridgeError("document has no usable width/viewBox");
    }
    return vb.width() / w_mm;
}

/// Active desktop, only if it shows `doc` (after "file-new" the active
/// document may have no desktop while another window is still active).
SPDesktop *desktop_for(SPDocument *doc)
{
    auto *dt = g.app->get_active_desktop();
    return (dt && dt->getDocument() == doc) ? dt : nullptr;
}

/// Layer where new objects go: current layer of the desktop showing `doc`;
/// without one, the first top-level layer of `doc`, else its root.
SPGroup *target_layer(SPDocument *doc)
{
    if (auto *dt = desktop_for(doc)) {
        if (auto *layer = dt->layerManager().currentLayer(); layer && layer->document == doc) {
            return layer;
        }
    }
    for (auto &child : doc->getRoot()->children) {
        if (auto *grp = cast<SPGroup>(&child); grp && grp->isLayer()) {
            return grp;
        }
    }
    return doc->getRoot();
}

/// Object by id; the special id ":root" is the <svg> root element.
SPObject *require_object(SPDocument *doc, std::string const &id)
{
    if (id == ":root") {
        return doc->getRoot();
    }
    auto *obj = doc->getObjectById(id);
    if (!obj) {
        throw BridgeError("no object with id '" + id + "'");
    }
    return obj;
}

json rect_json(Geom::OptRect const &r, double upm)
{
    if (!r) {
        return nullptr;
    }
    return {{"x", r->left() / upm}, {"y", r->top() / upm}, {"width", r->width() / upm}, {"height", r->height() / upm}};
}

json cmd_doc_info()
{
    auto *doc = require_document();
    Geom::Rect vb = doc->getViewBox();
    auto *layer = target_layer(doc);
    char const *lid = layer->getId();
    char const *llabel = layer->label();
    auto *unit = doc->getDisplayUnit();
    return {{"width_mm", doc->getWidth().value("mm")},
            {"height_mm", doc->getHeight().value("mm")},
            {"viewbox", {vb.left(), vb.top(), vb.width(), vb.height()}},
            {"user_per_mm", user_per_mm(doc)},
            {"display_unit", unit ? json(unit->abbr.raw()) : json(nullptr)},
            {"layer_id", lid ? json(lid) : json(nullptr)},
            {"layer_label", llabel ? json(llabel) : json(nullptr)},
            {"layer_is_root", layer == doc->getRoot()},
            {"filename", doc->getDocumentFilename() ? json(doc->getDocumentFilename()) : json(nullptr)}};
}

/// Record the id of every element of a subtree (document order).
void collect_ids(Inkscape::XML::Node *n, std::map<Inkscape::XML::Node *, std::string> &out)
{
    if (n->type() != Inkscape::XML::NodeType::ELEMENT_NODE) {
        return;
    }
    if (char const *id = n->attribute("id")) {
        out[n] = id;
    }
    for (auto *c = n->firstChild(); c; c = c->next()) {
        collect_ids(c, out);
    }
}

/// Walk an original subtree and its copy in parallel; report every id that
/// differs between the fragment as written and the document.
void diff_ids(Inkscape::XML::Node *src, Inkscape::XML::Node *dup,
              std::map<Inkscape::XML::Node *, std::string> const &orig, json &renamed)
{
    if (src->type() != Inkscape::XML::NodeType::ELEMENT_NODE) {
        return;
    }
    auto it = orig.find(src);
    char const *now = dup->attribute("id");
    if (it != orig.end() && now && it->second != now) {
        renamed[it->second] = now;
    }
    auto *s = src->firstChild();
    auto *d = dup->firstChild();
    for (; s && d; s = s->next(), d = d->next()) {
        diff_ids(s, d, orig, renamed);
    }
}

/// Insert an SVG fragment (one or more elements, coordinates in document user
/// units) as one undo step. Ids that already exist in the document are renamed
/// (old id + "-digits") and references inside the fragment (url(#..), href)
/// are updated, as Inkscape does on paste. Children of <defs> go into the
/// document <defs>; an imported gradient equivalent to an existing one with
/// the same id is not duplicated (the existing one is reused).
json cmd_add_svg(json const &params)
{
    auto *doc = require_document();
    std::string frag = params.value("svg", std::string());
    if (frag.empty()) {
        throw BridgeError("missing params.svg");
    }
    std::string undo_label = params.value("label", std::string("InkMCP: add"));

    std::string buf = "<svg xmlns=\"http://www.w3.org/2000/svg\""
                      " xmlns:xlink=\"http://www.w3.org/1999/xlink\""
                      " xmlns:inkscape=\"http://www.inkscape.org/namespaces/inkscape\""
                      " xmlns:sodipodi=\"http://sodipodi.sourceforge.net/DTD/sodipodi-0.dtd\">" +
                      frag + "</svg>";

    std::unique_ptr<SPDocument> imported(
        SPDocument::createNewDocFromMem(buf.c_str(), static_cast<int>(buf.size()), false));
    if (!imported || !imported->getRoot()) {
        throw BridgeError("invalid SVG fragment");
    }
    Inkscape::XML::Node *iroot = imported->getReprRoot();
    std::map<Inkscape::XML::Node *, std::string> orig;
    collect_ids(iroot, orig);
    prevent_id_clashes(imported.get(), doc, false);

    std::string parent = params.value("parent", std::string("layer"));
    if (parent != "layer" && parent != "root") {
        throw BridgeError("parent must be 'layer' or 'root'");
    }
    SPGroup *layer = parent == "root" ? doc->getRoot() : target_layer(doc);
    Inkscape::XML::Node *defs = doc->getDefs() ? doc->getDefs()->getRepr() : nullptr;
    if (layer->getRepr()->document() != doc->getReprDoc() || (defs && defs->document() != doc->getReprDoc())) {
        // Never reach the g_assert in SimpleNode::addChild.
        throw BridgeError("internal: target layer does not belong to the active document");
    }
    // Coordinates are given in root user units: compensate a transformed layer
    // (transform up to, but excluding, the root and its viewBox scale).
    Geom::Affine comp = Geom::identity();
    if (layer != doc->getRoot()) {
        Geom::Affine l2root = i2anc_affine(layer, doc->getRoot());
        if (!l2root.isIdentity()) {
            comp = l2root.inverse();
        }
    }

    json renamed = json::object();
    json reused = json::array();
    std::vector<Inkscape::XML::Node *> added;
    std::vector<Inkscape::XML::Node *> added_defs;

    auto insert = [&](Inkscape::XML::Node *child, Inkscape::XML::Node *dest, bool compensate,
                      std::vector<Inkscape::XML::Node *> &list) {
        Inkscape::XML::Node *dup = child->duplicate(doc->getReprDoc());
        if (compensate && !comp.isIdentity()) {
            Geom::Affine t = Geom::identity();
            if (char const *ts = dup->attribute("transform")) {
                sp_svg_transform_read(ts, &t);
            }
            dup->setAttribute("transform", sp_svg_transform_write(t * comp));
        }
        dest->appendChild(dup);
        diff_ids(child, dup, orig, renamed);
        list.push_back(dup);
        Inkscape::GC::release(dup);
    };

    for (auto *child = iroot->firstChild(); child; child = child->next()) {
        if (child->type() != Inkscape::XML::NodeType::ELEMENT_NODE) {
            continue;
        }
        std::string name = child->name();
        if (name == "sodipodi:namedview" || name == "svg:metadata") {
            continue; // added by the temporary document, never by the caller
        }
        if (name == "svg:defs") {
            for (auto *d = child->firstChild(); d; d = d->next()) {
                if (d->type() != Inkscape::XML::NodeType::ELEMENT_NODE) {
                    continue;
                }
                char const *id = d->attribute("id");
                if (id && doc->getObjectById(id)) {
                    // Not renamed by prevent_id_clashes: equivalent gradient.
                    reused.push_back(id);
                    continue;
                }
                if (defs) {
                    insert(d, defs, false, added_defs);
                } else {
                    insert(d, layer->getRepr(), false, added_defs);
                }
            }
            continue;
        }
        insert(child, layer->getRepr(), true, added);
    }

    if (added.empty() && added_defs.empty() && reused.empty()) {
        throw BridgeError("SVG fragment contains no elements");
    }
    doc->ensureUpToDate();
    if (!added.empty() || !added_defs.empty()) {
        DocumentUndo::done(doc, undo_label, UNDO_ICON);
    }

    auto ids_of = [](std::vector<Inkscape::XML::Node *> const &v) {
        json a = json::array();
        for (auto *n : v) {
            char const *id = n->attribute("id");
            a.push_back(id ? json(id) : json(nullptr));
        }
        return a;
    };
    return {{"ids", ids_of(added)},
            {"defs_ids", ids_of(added_defs)},
            {"reused", reused},
            {"renamed", renamed},
            {"layer_id", layer->getId() ? json(layer->getId()) : json(nullptr)}};
}

/// Set (string) or remove (null) attributes of one object, as one undo step.
json cmd_set_attributes(json const &params)
{
    auto *doc = require_document();
    auto *obj = require_object(doc, params.value("id", std::string()));
    if (!params.contains("attrs") || !params["attrs"].is_object() || params["attrs"].empty()) {
        throw BridgeError("params.attrs must be a non-empty object");
    }
    auto *repr = obj->getRepr();
    for (auto const &[k, v] : params["attrs"].items()) {
        if (k == "id") {
            throw BridgeError("changing 'id' is not allowed");
        }
        if (v.is_null()) {
            repr->removeAttribute(k.c_str());
        } else if (v.is_string()) {
            repr->setAttribute(k.c_str(), v.get<std::string>().c_str());
        } else if (v.is_number()) {
            repr->setAttribute(k.c_str(), v.dump().c_str());
        } else {
            throw BridgeError("attribute '" + k + "' must be string, number or null");
        }
    }
    doc->ensureUpToDate();
    DocumentUndo::done(doc, params.value("label", std::string("InkMCP: set attributes")), UNDO_ICON);
    return {{"id", obj->getId()}};
}

json cmd_delete_objects(json const &params)
{
    auto *doc = require_document();
    if (!params.contains("ids") || !params["ids"].is_array() || params["ids"].empty()) {
        throw BridgeError("params.ids must be a non-empty array");
    }
    std::vector<SPObject *> objs;
    for (auto const &id : params["ids"]) {
        auto *obj = require_object(doc, id.get<std::string>()); // all ids checked before deleting
        if (obj == doc->getRoot()) {
            throw BridgeError("cannot delete the root element");
        }
        objs.push_back(obj);
    }
    if (auto *sel = g.app->get_active_selection()) {
        sel->clear();
    }
    for (auto *obj : objs) {
        obj->deleteObject();
    }
    DocumentUndo::done(doc, params.value("label", std::string("InkMCP: delete")), UNDO_ICON);
    return {{"deleted", static_cast<int>(objs.size())}};
}

json cmd_select(json const &params)
{
    auto *doc = require_document();
    auto *sel = g.app->get_active_selection();
    if (!sel) {
        throw BridgeError("no active selection");
    }
    std::vector<Inkscape::XML::Node *> reprs;
    if (params.contains("ids")) {
        if (!params["ids"].is_array()) {
            throw BridgeError("params.ids must be an array");
        }
        for (auto const &id : params["ids"]) {
            reprs.push_back(require_object(doc, id.get<std::string>())->getRepr());
        }
    }
    if (reprs.empty()) {
        sel->clear();
    } else {
        sel->setReprList(reprs);
    }
    return {{"selected", static_cast<int>(reprs.size())}};
}

json cmd_get_bbox(json const &params)
{
    auto *doc = require_document();
    doc->ensureUpToDate();
    double upm = user_per_mm(doc);
    if (!params.contains("ids") || !params["ids"].is_array()) {
        throw BridgeError("params.ids must be an array");
    }
    json out = json::object();
    for (auto const &idj : params["ids"]) {
        auto id = idj.get<std::string>();
        auto *item = cast<SPItem>(require_object(doc, id));
        if (!item) {
            throw BridgeError("object '" + id + "' is not a drawable item");
        }
        Geom::Affine i2root = i2anc_affine(item, doc->getRoot());
        out[id] = {{"geometric", rect_json(item->geometricBounds(i2root), upm)},
                   {"visual", rect_json(item->visualBounds(i2root), upm)}};
    }
    return {{"unit", "mm"}, {"bbox", out}};
}

json cmd_set_current_layer(json const &params)
{
    auto *doc = require_document();
    auto *grp = cast<SPGroup>(require_object(doc, params.value("id", std::string())));
    if (!grp || !(grp->isLayer() || grp == doc->getRoot())) {
        throw BridgeError("object is not a layer");
    }
    auto *dt = desktop_for(doc);
    if (!dt) {
        throw BridgeError("the active document has no window");
    }
    dt->layerManager().setCurrentLayer(grp);
    return {{"layer_id", grp->getId() ? json(grp->getId()) : json(nullptr)}};
}

/// New document in its own window; that window becomes active (window_open()
/// sets active window, desktop, selection and document consistently).
json cmd_new_document(json const &params)
{
    double w = params.value("width_mm", 0.0);
    double h = params.value("height_mm", 0.0);
    if ((w != 0.0 || h != 0.0) && (w <= 0.0 || h <= 0.0)) {
        throw BridgeError("width_mm and height_mm must both be > 0");
    }
    SPDocument *doc = g.app->document_new("");
    if (!doc) {
        throw BridgeError("cannot create a new document");
    }
    if (w > 0.0) {
        // Page size through the SPDocument API: effective immediately.
        doc->setWidthAndHeight(Inkscape::Util::Quantity(w, "mm"), Inkscape::Util::Quantity(h, "mm"), false);
        doc->setViewBox(Geom::Rect(Geom::Point(0, 0), Geom::Point(w, h))); // 1 user unit = 1 mm
        doc->ensureUpToDate();
        DocumentUndo::clearUndo(doc); // a fresh document starts with an empty history
    }
    InkscapeWindow *win = g.app->create_window(doc, false);
    if (!win) {
        throw BridgeError("cannot open a window for the new document");
    }
    doc->ensureUpToDate();
    return {{"ok", true}};
}

json cmd_set_page_size(json const &params)
{
    auto *doc = require_document();
    double w = params.value("width_mm", 0.0);
    double h = params.value("height_mm", 0.0);
    if (w <= 0.0 || h <= 0.0) {
        throw BridgeError("width_mm and height_mm must be > 0");
    }
    // changeSize=true: the viewBox is scaled with the page, so the document
    // scale is kept and existing objects are not resized.
    doc->setWidthAndHeight(Inkscape::Util::Quantity(w, "mm"), Inkscape::Util::Quantity(h, "mm"), true);
    doc->ensureUpToDate();
    DocumentUndo::done(doc, "InkMCP: page size", UNDO_ICON);
    return {{"width_mm", doc->getWidth().value("mm")}, {"height_mm", doc->getHeight().value("mm")}};
}

/// Save `doc` with output extension `ext_id` (see the note on Extension::save() below),
/// translating its exceptions (they do not derive from std::exception).
void save_with(SPDocument *doc, char const *ext_id, std::string const &path, bool official,
               Inkscape::Extension::FileSaveMethod method)
{
    using Out = Inkscape::Extension::Output;
    auto *ext = Inkscape::Extension::db.get(ext_id);
    if (!ext || !dynamic_cast<Out *>(ext)) {
        throw BridgeError(std::string("output extension not available: ") + ext_id);
    }
    if (path.empty()) {
        throw BridgeError("missing path");
    }
    // Same steps as Inkscape::Extension::save() (extension/system.cpp) except
    // Extension::prefs(): in the GUI that opens the extension's options dialog
    // and waits for it, which would block the bridge. The extension uses the
    // options last stored in the preferences, as the command-line export does.
    (void)method;
    auto *omod = static_cast<Out *>(ext);
    try {
        omod->set_state(Inkscape::Extension::Extension::STATE_LOADED);
        if (!omod->loaded()) {
            throw Out::save_failed();
        }
        if (Inkscape::IO::file_test(path.c_str(), G_FILE_TEST_EXISTS) &&
            !Inkscape::IO::file_is_writable(path.c_str())) {
            throw Out::file_read_only();
        }
        bool was_modified = doc->isModifiedSinceSave();
        std::string old_filename = doc->getDocumentFilename() ? doc->getDocumentFilename() : "";
        if (official) {
            doc->changeFilenameAndHrefs(path.c_str());
        }
        try {
            omod->save(doc, path.c_str());
        } catch (...) {
            if (official && !old_filename.empty()) {
                doc->changeFilenameAndHrefs(old_filename.c_str());
            }
            doc->setModifiedSinceSave(was_modified);
            throw;
        }
        doc->setModifiedSinceSave(official ? false : was_modified);
    } catch (Out::no_extension_found &) {
        throw BridgeError("no extension found to save " + path);
    } catch (Out::file_read_only &) {
        throw BridgeError("file is read-only: " + path);
    } catch (Out::save_cancelled &) {
        throw BridgeError("save cancelled: " + path);
    } catch (Out::no_overwrite &) {
        throw BridgeError("file exists and was not overwritten: " + path);
    } catch (Out::export_id_not_found &) {
        throw BridgeError("export id not found");
    } catch (Out::save_failed &) {
        throw BridgeError("save failed: " + path + " (see the Inkscape console for details)");
    } catch (std::exception &e) {
        throw BridgeError(std::string("save failed: ") + e.what());
    }
    GStatBuf st;
    if (g_stat(path.c_str(), &st) != 0 || st.st_size == 0) {
        throw BridgeError("no file written: " + path);
    }
}

json file_result(std::string const &path)
{
    GStatBuf st;
    g_stat(path.c_str(), &st);
    return {{"path", path}, {"bytes", static_cast<long long>(st.st_size)}};
}

json cmd_save_document(json const &params)
{
    auto *doc = require_document();
    std::string path = params.value("path", std::string());
    doc->getReprRoot()->setAttribute("inkscape:version", Inkscape::version_string);
    save_with(doc, SP_MODULE_KEY_OUTPUT_SVG_INKSCAPE, path, true, Inkscape::Extension::FILE_SAVE_METHOD_SAVE_AS);
    auto r = file_result(path);
    r["filename"] = doc->getDocumentFilename() ? json(doc->getDocumentFilename()) : json(nullptr);
    return r;
}

json cmd_save_copy(json const &params)
{
    auto *doc = require_document();
    std::string path = params.value("path", std::string());
    save_with(doc, SP_MODULE_KEY_OUTPUT_SVG_INKSCAPE, path, false, Inkscape::Extension::FILE_SAVE_METHOD_SAVE_COPY);
    return file_result(path);
}

json cmd_export_document(json const &params)
{
    auto *doc = require_document();
    std::string path = params.value("path", std::string());
    std::string ext_id = params.value("extension_id", std::string());
    if (ext_id.empty()) {
        throw BridgeError("missing extension_id");
    }
    save_with(doc, ext_id.c_str(), path, false, Inkscape::Extension::FILE_SAVE_METHOD_EXPORT);
    return file_result(path);
}

json cmd_open_document(json const &params)
{
    std::string path = params.value("path", std::string());
    if (path.empty() || !g_file_test(path.c_str(), G_FILE_TEST_IS_REGULAR)) {
        throw BridgeError("file not found: " + path);
    }
    bool cancelled = false;
    SPDocument *doc = g.app->document_open(Gio::File::create_for_path(path), &cancelled);
    if (!doc) {
        throw BridgeError(cancelled ? "open cancelled" : "cannot open " + path);
    }
    if (!g.app->create_window(doc, false)) {
        throw BridgeError("cannot open a window for " + path);
    }
    return {{"path", path}};
}

struct ListQuery
{
    double upm;
    int max_depth;
    std::string match; // lower-case substring of id or label ("" = all)
    std::size_t limit;
    std::size_t total = 0;
};

std::string lower(std::string s)
{
    for (auto &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

void list_items(json &out, SPObject *parent, ListQuery &q, int depth)
{
    for (auto &child : parent->children) {
        auto *item = cast<SPItem>(&child);
        if (!item) {
            continue; // defs, metadata, namedview, ...
        }
        auto *grp = cast<SPGroup>(item);
        char const *id = item->getId();
        char const *lbl = item->getAttribute("inkscape:label");
        bool hit = q.match.empty() || (id && lower(id).find(q.match) != std::string::npos) ||
                   (lbl && lower(lbl).find(q.match) != std::string::npos);
        if (hit) {
            ++q.total;
            if (out.size() < q.limit) {
                char const *pid = parent->getId();
                json e = {{"id", id ? json(id) : json(nullptr)},
                          {"tag", item->getRepr()->name()},
                          {"label", lbl ? json(lbl) : json(nullptr)},
                          {"layer", grp && grp->isLayer()},
                          {"parent", pid ? json(pid) : json(nullptr)},
                          {"depth", depth},
                          {"children", grp ? json(static_cast<int>(grp->getItemCount())) : json(0)},
                          {"bbox", rect_json(item->geometricBounds(i2anc_affine(item, item->document->getRoot())), q.upm)}};
                out.push_back(e);
            }
        }
        if (grp && depth < q.max_depth) {
            list_items(out, grp, q, depth + 1);
        }
    }
}

/// params: parent (id, default the root), max_depth (default 3, depth 0 =
/// direct children of parent), match (substring of id or label, case
/// insensitive), limit (default 200, 0 = no limit).
json cmd_list_objects(json const &params)
{
    auto *doc = require_document();
    doc->ensureUpToDate();
    SPObject *start = doc->getRoot();
    std::string pid = params.value("parent", std::string());
    if (!pid.empty()) {
        start = doc->getObjectById(pid);
        if (!start || !cast<SPGroup>(start)) {
            throw BridgeError("no group or layer with id '" + pid + "'");
        }
    }
    int lim = params.value("limit", 200);
    ListQuery q{user_per_mm(doc), params.value("max_depth", 3), lower(params.value("match", std::string())),
                lim <= 0 ? std::numeric_limits<std::size_t>::max() : static_cast<std::size_t>(lim)};
    json out = json::array();
    list_items(out, start, q, 0);
    return {{"unit", "mm"},
            {"parent", start->getId() ? json(start->getId()) : json(nullptr)},
            {"objects", out},
            {"total", q.total},
            {"truncated", q.total > out.size()}};
}

/// Captures the description of the event undone or redone.
class EventCatcher : public Inkscape::UndoStackObserver
{
public:
    std::string description;
    bool seen = false;
    void notifyUndoEvent(Inkscape::Event *e) override { take(e); }
    void notifyRedoEvent(Inkscape::Event *e) override { take(e); }
    void notifyUndoCommitEvent(Inkscape::Event *) override {}
    void notifyClearUndoEvent() override {}
    void notifyClearRedoEvent() override {}

private:
    void take(Inkscape::Event *e)
    {
        seen = true;
        if (e) {
            description = e->description.raw();
        }
    }
};

/// params: steps (default 1). Returns the descriptions, most recent first.
json cmd_undo_redo(json const &params, bool redo)
{
    auto *doc = require_document();
    int steps = params.value("steps", 1);
    if (steps < 1 || steps > 100) {
        throw BridgeError("steps must be between 1 and 100");
    }
    json done = json::array();
    for (int i = 0; i < steps; ++i) {
        EventCatcher catcher;
        doc->addUndoObserver(catcher);
        gboolean ok = redo ? DocumentUndo::redo(doc) : DocumentUndo::undo(doc);
        doc->removeUndoObserver(catcher);
        if (!ok) {
            break;
        }
        done.push_back(catcher.description);
    }
    if (done.empty()) {
        throw BridgeError(redo ? "nothing to redo" : "nothing to undo");
    }
    return {{redo ? "redone" : "undone", done}};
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
    if (cmd == "doc_info") {
        return cmd_doc_info();
    }
    if (cmd == "add_svg") {
        return cmd_add_svg(params);
    }
    if (cmd == "set_attributes") {
        return cmd_set_attributes(params);
    }
    if (cmd == "delete_objects") {
        return cmd_delete_objects(params);
    }
    if (cmd == "select") {
        return cmd_select(params);
    }
    if (cmd == "get_bbox") {
        return cmd_get_bbox(params);
    }
    if (cmd == "undo") {
        return cmd_undo_redo(params, false);
    }
    if (cmd == "redo") {
        return cmd_undo_redo(params, true);
    }
    if (cmd == "list_objects") {
        return cmd_list_objects(params);
    }
    if (cmd == "set_current_layer") {
        return cmd_set_current_layer(params);
    }
    if (cmd == "new_document") {
        return cmd_new_document(params);
    }
    if (cmd == "set_page_size") {
        return cmd_set_page_size(params);
    }
    if (cmd == "save_document") {
        return cmd_save_document(params);
    }
    if (cmd == "save_copy") {
        return cmd_save_copy(params);
    }
    if (cmd == "export_document") {
        return cmd_export_document(params);
    }
    if (cmd == "open_document") {
        return cmd_open_document(params);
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
