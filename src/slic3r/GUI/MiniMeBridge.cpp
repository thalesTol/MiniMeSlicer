#include "MiniMeBridge.hpp"

#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "Plater.hpp"
#include "PresetComboBoxes.hpp"
#include "FilamentLookDialog.hpp"
#include "PartPlate.hpp"
#include "GLCanvas3D.hpp"
#include "GLToolbar.hpp"
#include "GUI_ObjectList.hpp"
#include "MiniMePricing.hpp"
#include "MiniMeChat.hpp"
#include "MiniMeShapes.hpp"
#include "ObjectDataViewModel.hpp"
#include "Tab.hpp"
#include "Gizmos/GLGizmosManager.hpp"
#include "slic3r/Utils/UndoRedo.hpp"

#include "libslic3r/libslic3r.h"
#include "libslic3r_version.h"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/PNGReadWrite.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Support/SupportSurroundings.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/Tesselate.hpp"
#include "libslic3r/TriangleMeshSlicer.hpp"
#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/CutUtils.hpp"
#include "libslic3r/Calib.hpp"
#include "libslic3r/AABBMesh.hpp"
#include "libslic3r/QuadricEdgeCollapse.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/MeshBoolean.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Slicing.hpp"
#include "slic3r/Utils/PresetUpdater.hpp"

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cctype>
#include <chrono>
#include <cmath>
#include <future>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

namespace Slic3r::GUI {

// Plater.cpp: adds a mixed filament as the sidebar does (for the mix_filaments tool)
int minime_add_mixed_filament(const std::vector<unsigned int> &components, const std::vector<int> &ratios);

namespace {

using json = nlohmann::json;
namespace http = boost::beast::http;
using tcp      = boost::asio::ip::tcp;

struct ToolError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

struct Tool
{
    std::string                       name;
    std::string                       description;
    json                              schema;
    std::function<json(const json &)> run;
};

const std::vector<Tool> &tools();
json duplicate_part_ids(); // below, with the crash backup
json tool_slice(const json &args);  // below
ExPolygons object_solid_at(const ModelObject *mo, double z); // below

std::atomic_bool s_stop{false};
std::atomic_bool s_running{false};
std::atomic_int  s_port{0};
std::atomic_bool s_chat_needs{false};
std::thread      s_thread;
std::mutex       s_status_mutex;
std::string      s_status{"off"};
std::mutex       s_tool_mutex; // one tool at a time

void set_status(const std::string &status)
{
    std::lock_guard<std::mutex> lock(s_status_mutex);
    s_status = status;
}

// ---------------------------------------------------------------------------------------------------------------------
// helpers

// Runs on the GUI thread and waits for the result (exceptions are passed back).
json on_gui(std::function<json()> fn, int timeout_ms = 60000)
{
    auto task = std::make_shared<std::packaged_task<json()>>(std::move(fn));
    std::future<json> result = task->get_future();
    wxGetApp().CallAfter([task] { (*task)(); });
    for (int waited = 0; result.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready; waited += 100)
        if (s_stop || waited >= timeout_ms)
            throw ToolError(s_stop ? "MiniMe is closing" : "MiniMe did not answer in time (a dialog may be open in MiniMe) - try again");
    return result.get();
}

Plater *plater()
{
    Plater *p = wxGetApp().plater();
    if (p == nullptr)
        throw ToolError("MiniMe is not ready yet");
    return p;
}

double r2(double v) { return std::round(v * 100.) / 100.; }
json   xyz(const Vec3d &v) { return json::array({r2(v.x()), r2(v.y()), r2(v.z())}); }
json   xy(const Vec2d &v) { return json::array({r2(v.x()), r2(v.y())}); }

std::string lower(std::string s)
{
    for (char &c : s)
        c = char(std::tolower((unsigned char) c));
    return s;
}

double num(const json &args, const char *key, double def)
{
    if (!args.contains(key) || args[key].is_null())
        return def;
    if (!args[key].is_number())
        throw ToolError(std::string("'") + key + "' must be a number");
    return args[key].get<double>();
}

std::string str(const json &args, const char *key, const std::string &def)
{
    if (!args.contains(key) || args[key].is_null())
        return def;
    if (!args[key].is_string())
        throw ToolError(std::string("'") + key + "' must be text");
    return args[key].get<std::string>();
}

bool flag(const json &args, const char *key, bool def)
{
    if (!args.contains(key) || args[key].is_null())
        return def;
    if (!args[key].is_boolean())
        throw ToolError(std::string("'") + key + "' must be true or false");
    return args[key].get<bool>();
}

// a name no other object has: "Badge", then "Badge 2", "Badge 3"...
std::string unique_object_name(const std::string &wanted, const ModelObject *self = nullptr)
{
    const Model &model = plater()->model();
    auto taken = [&](const std::string &n) {
        for (const ModelObject *o : model.objects)
            if (o != self && o->name == n)
                return true;
        return false;
    };
    const std::string base = wanted.empty() ? "Object" : wanted;
    if (!taken(base))
        return base;
    for (int i = 2;; ++i)
        if (const std::string n = base + " " + std::to_string(i); !taken(n))
            return n;
}

// an object by index or name
int find_object(const json &args, const char *key = "object")
{
    Model &model = plater()->model();
    if (!args.contains(key) || args[key].is_null()) {
        if (model.objects.size() == 1)
            return 0;
        throw ToolError("say which object (its index or name; get_scene lists them)");
    }
    const json &v = args[key];
    if (v.is_number_integer()) {
        const int idx = v.get<int>();
        if (idx < 0 || idx >= int(model.objects.size()))
            throw ToolError("there is no object " + std::to_string(idx) + " (there are " + std::to_string(model.objects.size()) + ")");
        return idx;
    }
    if (v.is_string()) {
        const std::string name = v.get<std::string>();
        std::vector<int>  exact;
        for (size_t i = 0; i < model.objects.size(); ++i)
            if (model.objects[i]->name == name)
                exact.push_back(int(i));
        if (exact.size() == 1)
            return exact.front();
        if (exact.size() > 1) {
            std::string list;
            for (int i : exact)
                list += (list.empty() ? "" : ", ") + std::to_string(i);
            throw ToolError(std::to_string(exact.size()) + " objects are called '" + name + "' (indexes " + list +
                            "); use the index, or rename one with transform_object 'name'");
        }
        int found = -1, count = 0;
        for (size_t i = 0; i < model.objects.size(); ++i)
            if (lower(model.objects[i]->name).find(lower(name)) != std::string::npos) {
                found = int(i);
                ++count;
            }
        if (count == 1)
            return found;
        throw ToolError(count == 0 ? "no object is called '" + name + "'" : "several objects match '" + name + "', use the index");
    }
    throw ToolError("'object' must be an index or a name");
}

int plate_of_instance(int obj_idx, int inst_idx)
{
    PartPlateList &plates = plater()->get_partplate_list();
    for (int i = 0; i < plates.get_plate_count(); ++i)
        if (plates.get_plate(i)->contain_instance(obj_idx, inst_idx))
            return i;
    return -1;
}

Vec2d plate_origin(int plate_idx)
{
    PartPlateList &plates = plater()->get_partplate_list();
    if (plate_idx < 0 || plate_idx >= plates.get_plate_count())
        plate_idx = plates.get_curr_plate_index();
    const Vec3d o = plates.get_plate(plate_idx)->get_origin();
    return {o.x(), o.y()};
}

int plate_arg(const json &args)
{
    PartPlateList &plates = plater()->get_partplate_list();
    if (!args.contains("plate") || args["plate"].is_null())
        return plates.get_curr_plate_index();
    const int idx = int(num(args, "plate", 0));
    if (idx < 0 || idx >= plates.get_plate_count())
        throw ToolError("there is no plate " + std::to_string(idx) + " (there are " + std::to_string(plates.get_plate_count()) + ")");
    return idx;
}

// closes an open tool (gizmo), so that its own copy of the paint or the plate zones does not overwrite the change
void close_gizmo()
{
    if (GLCanvas3D *canvas = plater()->get_view3D_canvas3D()) {
        GLGizmosManager &gizmos = canvas->get_gizmos_manager();
        if (gizmos.get_current_type() != GLGizmosManager::Undefined)
            gizmos.reset_all_states();
    }
}

std::string value_text(const json &v)
{
    if (v.is_string())
        return v.get<std::string>();
    if (v.is_boolean())
        return v.get<bool>() ? "1" : "0";
    if (v.is_number())
        return v.dump();
    if (v.is_array()) {
        std::string out;
        for (const json &e : v)
            out += (out.empty() ? "" : ",") + value_text(e);
        return out;
    }
    throw ToolError("a setting value must be text, a number, true/false or a list");
}

std::string base64(const std::string &in)
{
    static const char *tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string        out;
    out.reserve((in.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const uint32_t n = (uint32_t((unsigned char) in[i]) << 16) | (uint32_t((unsigned char) in[i + 1]) << 8) | uint32_t((unsigned char) in[i + 2]);
        out += tbl[(n >> 18) & 63];
        out += tbl[(n >> 12) & 63];
        out += tbl[(n >> 6) & 63];
        out += tbl[n & 63];
    }
    if (i < in.size()) {
        uint32_t n = uint32_t((unsigned char) in[i]) << 16;
        if (i + 1 < in.size())
            n |= uint32_t((unsigned char) in[i + 1]) << 8;
        out += tbl[(n >> 18) & 63];
        out += tbl[(n >> 12) & 63];
        out += i + 1 < in.size() ? tbl[(n >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

std::string format_time(double seconds)
{
    const int s = int(std::round(seconds));
    std::ostringstream out;
    if (s >= 3600)
        out << s / 3600 << "h ";
    out << (s % 3600) / 60 << "m " << s % 60 << "s";
    return out.str();
}

const char *ZONE_KEYS[2] = {"support_plate_block_area", "support_plate_allow_area"};

ExPolygons zone_areas(const ConfigOptionPointsGroups *opt)
{
    Polygons polys;
    if (opt != nullptr)
        for (const Vec2ds &pts : opt->values) {
            if (pts.size() < 3)
                continue;
            Polygon poly;
            for (const Vec2d &pt : pts)
                poly.points.emplace_back(coord_t(scale_(pt.x())), coord_t(scale_(pt.y())));
            polys.emplace_back(std::move(poly));
        }
    return union_ex(polys);
}

double area_mm2(const ExPolygons &areas)
{
    double a = 0.;
    for (const ExPolygon &ex : areas)
        a += ex.area();
    return a * SCALING_FACTOR * SCALING_FACTOR;
}

// ---------------------------------------------------------------------------------------------------------------------
// parts, filaments and layers: exact data and edits, so Claude does not have to guess from pictures

int filament_count() { return int(wxGetApp().preset_bundle->filament_presets.size()); }

int check_filament(int f, bool allow_zero)
{
    const int n = filament_count();
    if (f < (allow_zero ? 0 : 1) || f > n)
        throw ToolError("filament must be " + std::string(allow_zero ? "0 (the object's own) or " : "") + "1.." + std::to_string(n) +
                        " (get_scene lists the filaments)");
    return f;
}

// the filaments of the project: number (1-based, as MiniMe shows them), preset, colour, type
json filaments_json()
{
    PresetBundle            *pb   = wxGetApp().preset_bundle;
    const DynamicPrintConfig full = pb->full_config();
    const auto *colours = full.option<ConfigOptionStrings>("filament_colour");
    const auto *types   = full.option<ConfigOptionStrings>("filament_type");
    json out = json::array();
    for (size_t i = 0; i < pb->filament_presets.size(); ++i)
        out.push_back({{"filament", i + 1},
                       {"preset", pb->filament_presets[i]},
                       {"colour", colours != nullptr && i < colours->values.size() ? colours->values[i] : ""},
                       {"type", types != nullptr && i < types->values.size() ? types->values[i] : ""}});
    return out;
}

int object_filament(const ModelObject *mo)
{
    const ConfigOption *opt = mo->config.option("extruder");
    return opt != nullptr && opt->getInt() > 0 ? opt->getInt() : 1;
}

// the filament a part prints with where it is not painted
int part_filament(const ModelObject *mo, const ModelVolume *mv)
{
    const ConfigOption *opt = mv->config.option("extruder");
    return opt != nullptr && opt->getInt() > 0 ? opt->getInt() : object_filament(mo);
}

const char *volume_type_name(const ModelVolume *mv)
{
    return mv->is_model_part() ? "part" :
           mv->is_negative_volume() ? "negative" :
           mv->is_modifier() ? "modifier" :
           mv->is_support_enforcer() ? "support_enforcer" :
           mv->is_support_blocker() ? "support_blocker" : "other";
}

// a part where it is on the plate (instance 0)
BoundingBoxf3 part_box(const ModelObject *mo, const ModelVolume *mv, int inst_idx = 0)
{
    return mv->mesh().transformed_bounding_box(mo->instances[inst_idx]->get_matrix() * mv->get_matrix());
}

// a part of an object by index or name
int find_part(const ModelObject *mo, const json &args, const char *key = "part")
{
    if (!args.contains(key) || args[key].is_null())
        throw ToolError("say which part (its index or name, as get_scene lists them under the object's parts)");
    const json &v = args[key];
    if (v.is_number_integer()) {
        const int idx = v.get<int>();
        if (idx < 0 || idx >= int(mo->volumes.size()))
            throw ToolError("the object has parts 0.." + std::to_string(int(mo->volumes.size()) - 1));
        return idx;
    }
    if (v.is_string()) {
        const std::string name = v.get<std::string>();
        for (size_t i = 0; i < mo->volumes.size(); ++i)
            if (mo->volumes[i]->name == name)
                return int(i);
        int found = -1, count = 0;
        for (size_t i = 0; i < mo->volumes.size(); ++i)
            if (lower(mo->volumes[i]->name).find(lower(name)) != std::string::npos) {
                found = int(i);
                ++count;
            }
        if (count == 1)
            return found;
        throw ToolError(count == 0 ? "the object has no part called '" + name + "'" : "several parts match '" + name + "', use the index");
    }
    throw ToolError("'part' must be an index or a name");
}

json box_on_plate(const BoundingBoxf3 &bb, int plate_idx)
{
    const Vec2d o = plate_origin(plate_idx);
    return {{"min", xyz(Vec3d(bb.min.x() - o.x(), bb.min.y() - o.y(), bb.min.z()))},
            {"max", xyz(Vec3d(bb.max.x() - o.x(), bb.max.y() - o.y(), bb.max.z()))},
            {"z_mm", json::array({r2(bb.min.z()), r2(bb.max.z())})}};
}

// which filaments are painted on a part, and between which heights
json painted_json(const ModelObject *mo, const ModelVolume *mv)
{
    json out = json::array();
    if (mv->mmu_segmentation_facets.empty())
        return out;
    const Transform3d trafo = mo->instances.front()->get_matrix() * mv->get_matrix();
    for (int f = 1; f <= filament_count(); ++f) {
        const indexed_triangle_set facets = mv->mmu_segmentation_facets.get_facets(*mv, EnforcerBlockerType(f));
        if (facets.indices.empty())
            continue;
        double zmin = DBL_MAX, zmax = -DBL_MAX;
        for (const Vec3f &v : facets.vertices) {
            const double z = (trafo * v.cast<double>()).z();
            zmin = std::min(zmin, z);
            zmax = std::max(zmax, z);
        }
        out.push_back({{"filament", f}, {"triangles", facets.indices.size()}, {"z_mm", json::array({r2(zmin), r2(zmax)})}});
    }
    return out;
}

// the parts of an object with what Claude needs to plan: type, filament, where they are, paint, mesh errors
json parts_json(int obj_idx, const ModelObject *mo, int plate_idx)
{
    json parts = json::array();
    for (size_t vi = 0; vi < mo->volumes.size(); ++vi) {
        const ModelVolume *mv = mo->volumes[vi];
        json jp;
        jp["index"]  = vi;
        jp["name"]   = mv->name;
        jp["type"]   = volume_type_name(mv);
        if (mv->is_model_part() || mv->is_modifier()) {
            jp["filament"] = part_filament(mo, mv);
            if (!mv->config.has("extruder") || mv->config.option("extruder")->getInt() <= 0)
                jp["filament_from"] = "object";
        }
        jp["box_on_plate_mm"] = box_on_plate(part_box(mo, mv), plate_idx);
        jp["size_mm"]         = xyz(part_box(mo, mv).size());
        if (mv->is_model_part()) {
            const json painted = painted_json(mo, mv);
            if (!painted.empty())
                jp["painted_filaments"] = painted;
        }
        MeshIssueCounts issues;
        wxGetApp().obj_list()->get_mesh_errors_info(obj_idx, int(vi), nullptr, &issues);
        if (issues.open_edges > 0 || issues.non_manifold_edges > 0 || issues.non_manifold_vertices > 0 || issues.has_reversed_faces)
            jp["mesh_errors"] = {{"open_edges", issues.open_edges}, {"non_manifold_edges", issues.non_manifold_edges},
                                 {"non_manifold_vertices", issues.non_manifold_vertices}, {"reversed_faces", issues.has_reversed_faces}};
        json overrides = json::object();
        for (const std::string &key : mv->config.keys())
            if (key != "extruder")
                overrides[key] = mv->config.opt_serialize(key);
        if (!overrides.empty())
            jp["setting_overrides"] = overrides;
        parts.push_back(jp);
    }
    return parts;
}

json tool_layers(const json &args)
{
    const int max_rows = std::clamp(int(num(args, "max_rows", 80)), 5, 1000);
    return on_gui([max_rows]() -> json {
        Plater    *p     = plater();
        PartPlate *plate = p->get_partplate_list().get_curr_plate();
        Print     *print = plate->fff_print();
        if (print == nullptr || !plate->is_slice_result_valid())
            throw ToolError("the current plate is not sliced (or the slice is outdated): call slice first");
        const ToolOrdering &order = print->tool_ordering();
        struct Run
        {
            int                       first, last;
            double                    z0, z1;
            std::vector<unsigned int> filaments;
        };
        std::vector<Run>   runs;
        std::map<int, int> layers_of;
        json               custom = json::array();
        int                layer_no = 0, changes = 0, current = -1;
        for (const LayerTools &lt : order.layer_tools()) {
            if (lt.extruders.empty())
                continue;
            ++layer_no;
            std::vector<unsigned int> fil;
            for (unsigned int e : lt.extruders) {
                if (current >= 0 && int(e) != current)
                    ++changes;
                current = int(e);
                fil.push_back(e + 1);
                ++layers_of[int(e) + 1];
            }
            if (lt.custom_gcode != nullptr)
                custom.push_back({{"layer", layer_no}, {"z_mm", r2(lt.print_z)}, {"type", int(lt.custom_gcode->type)}, {"filament", lt.custom_gcode->extruder}});
            if (!runs.empty() && runs.back().filaments == fil && runs.back().last == layer_no - 1) {
                runs.back().last = layer_no;
                runs.back().z1   = lt.print_z;
            } else
                runs.push_back({layer_no, layer_no, lt.print_z, lt.print_z, fil});
        }
        json rows = json::array();
        for (const Run &r : runs) {
            if (int(rows.size()) >= max_rows) {
                rows.push_back({{"note", "more rows left out; call again with a higher max_rows"}});
                break;
            }
            rows.push_back({{"layers", r.first == r.last ? std::to_string(r.first) : std::to_string(r.first) + "-" + std::to_string(r.last)},
                            {"top_z_mm", r.first == r.last ? json(r2(r.z1)) : json::array({r2(r.z0), r2(r.z1)})},
                            {"filaments_in_print_order", r.filaments}});
        }
        json per = json::object();
        for (const auto &[f, n] : layers_of)
            per[std::to_string(f)] = n;
        json j;
        j["layers"]                   = layer_no;
        j["filament_changes"]         = changes;
        j["layers_per_filament"]      = per;
        j["layer_rows"]               = rows;
        if (!custom.empty())
            j["custom_gcodes"] = custom;
        j["note"] = "Each row is a run of layers with the same filaments in the same print order; every switch between two "
                    "filaments is one filament change (purge). Filament numbers are MiniMe's (1-based).";
        return j;
    });
}

json tool_set_filament(const json &args)
{
    if (!args.contains("filament"))
        throw ToolError("give 'filament', the filament number (get_scene lists them)");
    return on_gui([args]() -> json {
        Plater      *p       = plater();
        const int    obj_idx = find_object(args);
        ModelObject *mo      = p->model().objects[obj_idx];
        const bool   is_part = args.contains("part") && !args["part"].is_null();
        const int    f       = check_filament(int(num(args, "filament", 1)), is_part);
        close_gizmo();
        json reset = json::array();
        std::vector<ObjectVolumeID> ids;
        if (is_part) {
            const int vol_idx = find_part(mo, args);
            ModelVolume *mv   = mo->volumes[vol_idx];
            if (!mv->is_model_part() && !mv->is_modifier())
                throw ToolError("only parts and modifiers have a filament");
            ids.push_back({mo, mv});
        } else {
            for (const ModelVolume *mv : mo->volumes)
                if (mv->is_model_part() && mv->config.has("extruder") && mv->config.option("extruder")->getInt() > 0 && mo->volumes.size() > 1)
                    reset.push_back(mv->name);
            ids.push_back({mo, nullptr});
        }
        ObjectList *list = wxGetApp().obj_list();
        list->select_items(ids);
        list->set_extruder_for_selected_items(f);
        p->set_plater_dirty(true);
        json j = {{"object", mo->name}, {"parts", parts_json(obj_idx, mo, plate_of_instance(obj_idx, 0))}};
        if (!reset.empty())
            j["note"] = "setting the object's filament also set these parts to it: " + reset.dump();
        return j;
    });
}

// a filament's colour (what the plate shows and what the Filament look window sets): solid, gradient or multi-color, and glow
json tool_set_filament_colour(const json &args)
{
    if (!args.contains("filament") || !args.contains("colours") || !args["colours"].is_array() || args["colours"].empty())
        throw ToolError("give 'filament' (1-based) and 'colours', e.g. [\"#5E43B7\"] or two to four for a gradient / multi-color");
    std::vector<std::string> colours;
    for (const json &c : args["colours"]) {
        const std::string text = c.is_string() ? c.get<std::string>() : std::string();
        const wxColour    clr(wxString::FromUTF8(text));
        if (text.empty() || text[0] != '#' || !clr.IsOk())
            throw ToolError("colours are #RRGGBB or #RRGGBBAA (AA = opacity), not '" + text + "'");
        colours.push_back(clr.GetAsString(wxC2S_HTML_SYNTAX).ToStdString());
    }
    if (colours.size() > 4)
        throw ToolError("at most 4 colours");
    const std::string style = lower(str(args, "style", colours.size() > 1 ? "gradient" : "solid"));
    if (style != "solid" && style != "gradient" && style != "multi")
        throw ToolError("'style' is solid, gradient or multi");
    if (style == "solid" && colours.size() > 1)
        throw ToolError("a solid colour is one colour; use style gradient or multi for more");
    if (style != "solid" && colours.size() < 2)
        throw ToolError("a gradient or multi-color filament needs 2 to 4 colours");
    return on_gui([args, colours, style]() -> json {
        std::vector<PlaterPresetComboBox *> &combos = wxGetApp().sidebar().combos_filament();
        const int f = int(num(args, "filament", 0));
        if (f < 1 || f > int(combos.size()) || combos[f - 1] == nullptr)
            throw ToolError("there is no filament " + std::to_string(f) + " (there are " + std::to_string(combos.size()) + ")");
        DynamicPrintConfig *cfg = &wxGetApp().preset_bundle->project_config;
        // glow first, as the Filament look window does, so the colour change below redraws with it
        if (args.contains("glow")) {
            std::string glow = args["glow"].is_string() ? args["glow"].get<std::string>() : std::string();
            if (!glow.empty() && !wxColour(wxString::FromUTF8(glow)).IsOk())
                throw ToolError("glow is a #RRGGBB colour, or \"\" for no glow");
            if (auto *glow_opt = cfg->option<ConfigOptionStrings>("filament_glow_colour")) {
                if (int(glow_opt->values.size()) < f)
                    glow_opt->values.resize(f, "");
                glow_opt->values[f - 1] = glow.empty() ? std::string() : wxColour(wxString::FromUTF8(glow)).GetAsString(wxC2S_HTML_SYNTAX).ToStdString();
            }
        }
        // not a gradient: one colour is solid, several are a multi-color filament
        combos[f - 1]->sync_colour_config(colours, style == "gradient");
        json j = {{"filament", f}, {"colours", colours}, {"style", style}};
        if (const auto *glow_opt = cfg->option<ConfigOptionStrings>("filament_glow_colour"); glow_opt && int(glow_opt->values.size()) >= f)
            j["glow"] = glow_opt->values[f - 1];
        return j;
    });
}

// a mixed filament: a new filament slot printed by alternating layers of two or more real filaments (MiniMe's sidebar
// "add mixed filament")
json tool_mix_filaments(const json &args)
{
    if (!args.contains("filaments") || !args["filaments"].is_array() || args["filaments"].size() < 2)
        throw ToolError("give 'filaments': two or more filament numbers to mix, e.g. [1, 2]");
    std::vector<unsigned int> comps;
    for (const json &f : args["filaments"])
        comps.push_back(f.is_number_integer() ? (unsigned int) std::max(0, f.get<int>()) : 0u);
    std::vector<int> ratios;
    if (args.contains("percent") && args["percent"].is_array()) {
        for (const json &r : args["percent"])
            ratios.push_back(r.is_number() ? int(std::lround(r.get<double>())) : 0);
        if (ratios.size() != comps.size())
            throw ToolError("'percent' needs one value per filament");
        int sum = 0;
        for (int r : ratios) {
            if (r <= 0)
                throw ToolError("every percentage must be above 0");
            sum += r;
        }
        if (sum != 100)
            throw ToolError("the percentages must add up to 100");
    } else {
        const int n = int(comps.size());
        ratios.assign(n, 100 / n);
        ratios[0] += 100 - (100 / n) * n;
    }
    return on_gui([comps, ratios]() -> json {
        const size_t physical = wxGetApp().sidebar().combos_filament().size();
        std::set<unsigned int> seen;
        for (unsigned int c : comps) {
            if (c < 1 || c > physical)
                throw ToolError("filament " + std::to_string(c) + " is not a real filament (1 to " + std::to_string(physical) + ")");
            if (!seen.insert(c).second)
                throw ToolError("each filament once");
        }
        const int idx = minime_add_mixed_filament(comps, ratios);
        if (idx < 0)
            throw ToolError("MiniMe could not add a mixed filament (it needs two filaments, and has a limit of filaments)");
        const auto *colours = wxGetApp().preset_bundle->project_config.option<ConfigOptionStrings>("filament_colour");
        json j = {{"filament", idx + 1}, {"mixes", comps}, {"percent", ratios}};
        if (colours && idx < int(colours->values.size()))
            j["colour"] = colours->values[idx];
        return j;
    });
}

// test only (registered when MINIME_BRIDGE_TEST is set): drives the Filament look window as clicks would
json tool_test_filament_look(const json &args)
{
    return on_gui([args]() -> json {
        PresetBundle *pb     = wxGetApp().preset_bundle;
        auto         &combos = wxGetApp().sidebar().combos_filament();
        const int     f      = int(num(args, "filament", 1));
        if (f < 1 || f > int(combos.size()))
            throw ToolError("no such filament");
        const Preset *preset = pb->filaments.find_preset(pb->filament_presets[f - 1]);
        const wxString fila_id = preset ? wxString::FromUTF8(preset->filament_id) : wxString();
        std::string    type;
        if (preset) {
            std::string        display;
            DynamicPrintConfig cfg = preset->config;
            type = cfg.get_filament_type(display);
        }
        FilamentColor current;
        if (const auto *colours = pb->project_config.option<ConfigOptionStrings>("filament_colour"); colours && f <= int(colours->values.size()))
            current.AddColor(wxColour(wxString::FromUTF8(colours->values[f - 1])));
        current.EndSet(1);
        FilamentLookDialog dialog(combos[f - 1], fila_id, current, wxNullColour, type);
        std::string        result;
        // inside the dialog's own modal loop, as when the user opens it
        dialog.CallAfter([&dialog, &result]() {
            result = dialog.exercise_for_test();
            dialog.EndModal(wxID_CANCEL);
        });
        dialog.ShowModal();
        return json{{"result", result}};
    });
}

// pauses and custom G-code at a layer of the current plate (what the preview's layer slider adds with right-click)
json tool_layer_gcode(const json &args)
{
    const std::string action = lower(str(args, "action", "list"));
    if (action != "list" && action != "add_pause" && action != "add_gcode" && action != "remove")
        throw ToolError("'action' is list, add_pause, add_gcode or remove");
    return on_gui([args, action]() -> json {
        Plater    *p     = plater();
        Model     &model = p->model();
        PartPlate *plate = p->get_partplate_list().get_curr_plate();
        const int  pi    = p->get_partplate_list().get_curr_plate_index();
        CustomGCode::Info &info = model.plates_custom_gcodes[pi];

        // the plate's layer heights, from the last slice
        std::vector<double> zs;
        if (Print *print = plate->fff_print(); print != nullptr && plate->is_slice_result_valid()) {
            for (const PrintObject *po : print->objects())
                for (const Layer *l : po->layers())
                    zs.push_back(l->print_z);
            std::sort(zs.begin(), zs.end());
            zs.erase(std::unique(zs.begin(), zs.end(), [](double a, double b) { return std::abs(a - b) < 1e-4; }), zs.end());
        }
        auto layer_of = [&zs](double z) -> int {
            for (size_t i = 0; i < zs.size(); ++i)
                if (std::abs(zs[i] - z) < 1e-3)
                    return int(i) + 1;
            return 0;
        };
        auto list_json = [&]() {
            json items = json::array();
            for (const CustomGCode::Item &it : info.gcodes) {
                json j = {{"height_mm", r2(it.print_z)}};
                if (int l = layer_of(it.print_z); l > 0)
                    j["layer"] = l;
                j["type"] = it.type == CustomGCode::PausePrint ? "pause" : it.type == CustomGCode::Custom ? "gcode" :
                            it.type == CustomGCode::ColorChange ? "colour change" : it.type == CustomGCode::ToolChange ? "filament change" : "other";
                if (it.type == CustomGCode::Custom)
                    j["gcode"] = it.extra;
                items.push_back(j);
            }
            return items;
        };
        if (action == "list")
            return json{{"plate", pi}, {"layer_gcodes", list_json()}, {"layers", zs.size()}};

        // where: a layer number (1 = first layer, needs a slice) or a height
        double z = -1.;
        if (args.contains("layer")) {
            const int layer = int(num(args, "layer", 0));
            if (zs.empty())
                throw ToolError("slice the plate first to give a layer number, or give height_mm");
            if (layer < 2 || layer > int(zs.size()))
                throw ToolError("layer is 2 to " + std::to_string(zs.size()) + " (the pause or G-code runs before that layer prints)");
            z = zs[layer - 1];
        } else if (args.contains("height_mm")) {
            z = num(args, "height_mm", 0.);
            if (!zs.empty()) { // the top of the nearest layer
                double best = zs.front();
                for (double lz : zs)
                    if (std::abs(lz - z) < std::abs(best - z))
                        best = lz;
                z = best;
            }
        } else
            throw ToolError("give 'layer' (from the slice) or 'height_mm'");

        Plater::TakeSnapshot snapshot(p, "Claude: layer G-code");
        if (action == "remove") {
            const size_t before = info.gcodes.size();
            info.gcodes.erase(std::remove_if(info.gcodes.begin(), info.gcodes.end(),
                                             [z](const CustomGCode::Item &it) {
                                                 return std::abs(it.print_z - z) < 1e-3 &&
                                                        (it.type == CustomGCode::PausePrint || it.type == CustomGCode::Custom);
                                             }),
                              info.gcodes.end());
            if (info.gcodes.size() == before)
                throw ToolError("there is no pause or G-code at " + std::to_string(r2(z)) + " mm");
        } else {
            CustomGCode::Item item;
            item.print_z  = z;
            item.extruder = 1;
            if (action == "add_pause") {
                item.type = CustomGCode::PausePrint;
            } else {
                item.type  = CustomGCode::Custom;
                item.extra = str(args, "gcode", "");
                if (item.extra.empty())
                    throw ToolError("give the G-code text in 'gcode'");
            }
            for (const CustomGCode::Item &it : info.gcodes)
                if (std::abs(it.print_z - z) < 1e-3 && it.type == item.type)
                    throw ToolError("there is already one at " + std::to_string(r2(z)) + " mm");
            if (info.mode == CustomGCode::Undef)
                info.mode = wxGetApp().preset_bundle->filament_presets.size() > 1 ? CustomGCode::MultiAsSingle : CustomGCode::SingleExtruder;
            info.gcodes.push_back(item);
            std::sort(info.gcodes.begin(), info.gcodes.end());
        }
        // as the layer slider does: the slice is outdated, the G-code gets the pause on the next slice
        plate->update_slice_result_valid_state(false);
        p->set_plater_dirty(true);
        if (MainFrame *mf = wxGetApp().mainframe)
            mf->update_slice_print_status(MainFrame::SlicePrintEventType::eEventSliceUpdate, true, false);
        json j = {{"plate", pi}, {"height_mm", r2(z)}, {"layer_gcodes", list_json()},
                  {"note", "slice again to put it in the G-code; the preview's layer slider shows it"}};
        if (int l = layer_of(z); l > 0)
            j["layer"] = l;
        if (action == "add_pause")
            j["pause_gcode"] = wxGetApp().preset_bundle->printers.get_edited_preset().config.opt_string("machine_pause_gcode");
        return j;
    });
}

json tool_assemble(const json &args)
{
    if (!args.contains("objects") || !args["objects"].is_array() || args["objects"].size() < 2)
        throw ToolError("give 'objects', a list of at least two objects (index or name)");
    return on_gui([args]() -> json {
        Plater             *p = plater();
        std::vector<size_t> idxs;
        for (const json &o : args["objects"]) {
            const int idx = find_object(json{{"object", o}});
            if (std::find(idxs.begin(), idxs.end(), size_t(idx)) == idxs.end())
                idxs.push_back(size_t(idx));
        }
        if (idxs.size() < 2)
            throw ToolError("give at least two different objects");
        close_gizmo();
        const size_t before = p->model().objects.size();
        std::set<size_t> old_ids;
        for (const ModelObject *o : p->model().objects)
            old_ids.insert(o->id().id);
        wxGetApp().obj_list()->merge_objects(idxs);
        Model &model = p->model();
        if (model.objects.size() != before - idxs.size() + 1)
            throw ToolError("MiniMe did not assemble them (are they on the same plate?)");
        // the assembled object is the one that was not there before
        int best = -1;
        for (size_t i = 0; i < model.objects.size(); ++i)
            if (old_ids.count(model.objects[i]->id().id) == 0)
                best = int(i);
        if (best < 0)
            throw ToolError("MiniMe assembled them, but the new object was not found; call get_scene");
        ModelObject *mo = model.objects[best];
        // a name of its own, so that no other object answers to it
        mo->name = unique_object_name(str(args, "name", mo->name), mo);
        wxGetApp().obj_list()->sync_name_from_model(best, -1);
        return {{"assembled_object", best}, {"name", mo->name}, {"parts", parts_json(best, mo, plate_of_instance(best, 0))},
                {"note", "the parts kept their places; parts can now sit at any height inside the object (move_part)"}};
    });
}

json tool_move_part(const json &args)
{
    return on_gui([args]() -> json {
        Plater      *p       = plater();
        const int    obj_idx = find_object(args);
        ModelObject *mo      = p->model().objects[obj_idx];
        const int    vol_idx = find_part(mo, args);
        ModelVolume *mv      = mo->volumes[vol_idx];
        if (mo->volumes.size() < 2)
            throw ToolError("the object has a single part; move the object with transform_object");
        close_gizmo();
        Plater::TakeSnapshot snapshot(p, "Claude: move part " + mv->name);
        const ModelInstance *inst = mo->instances.front();
        const int            pi   = plate_of_instance(obj_idx, 0);
        if (args.contains("size_mm")) {
            const json &s = args["size_mm"];
            if (!s.is_array() || s.size() != 3)
                throw ToolError("'size_mm' is [x, y, z]; 0 keeps that size");
            const Vec3d now = part_box(mo, mv).size();
            Vec3d       f(1., 1., 1.);
            for (int a = 0; a < 3; ++a)
                if (s[a].get<double>() > 0. && now[a] > 1e-6)
                    f[a] = s[a].get<double>() / now[a];
            mv->set_scaling_factor(mv->get_scaling_factor().cwiseProduct(f));
        }
        const BoundingBoxf3 bb = part_box(mo, mv);
        Vec3d               d  = Vec3d::Zero();
        if (args.contains("bottom_z_mm"))
            d.z() = num(args, "bottom_z_mm", 0.) - bb.min.z();
        if (args.contains("center_on_plate_mm")) {
            const json &c = args["center_on_plate_mm"];
            if (!c.is_array() || c.size() != 2)
                throw ToolError("'center_on_plate_mm' is [x, y] on the plate");
            const Vec2d o = plate_origin(pi);
            d.x()         = o.x() + c[0].get<double>() - bb.center().x();
            d.y()         = o.y() + c[1].get<double>() - bb.center().y();
        }
        if (args.contains("move_by_mm")) {
            const json &m = args["move_by_mm"];
            if (!m.is_array() || m.size() < 2)
                throw ToolError("'move_by_mm' is [x, y] or [x, y, z]");
            d += Vec3d(m[0].get<double>(), m[1].get<double>(), m.size() > 2 ? m[2].get<double>() : 0.);
        }
        // from plate to object coordinates
        const Vec3d d_obj = inst->get_matrix(true).inverse() * d;
        mv->set_offset(mv->get_offset() + d_obj);
        mo->invalidate_bounding_box();
        mo->ensure_on_bed(false);
        p->changed_object(obj_idx);
        wxGetApp().obj_list()->update_info_items(size_t(obj_idx));
        p->set_plater_dirty(true);
        return {{"object", mo->name}, {"parts", parts_json(obj_idx, mo, pi)},
                {"note", "the object as a whole always stands on the plate: its lowest part is at z 0"}};
    });
}

json tool_delete(const json &args)
{
    if (args.contains("objects")) {
        // several whole objects in one step
        if (!args["objects"].is_array() || args["objects"].empty())
            throw ToolError("'objects' is a list of objects (index or name)");
        return on_gui([args]() -> json {
            Plater          *p = plater();
            std::vector<int> idxs;
            for (const json &o : args["objects"]) {
                const int idx = find_object(json{{"object", o}});
                if (std::find(idxs.begin(), idxs.end(), idx) == idxs.end())
                    idxs.push_back(idx);
            }
            // ObjectList deletes from the end of the list and expects it sorted: unsorted, it deleted the wrong objects and crashed
            std::sort(idxs.begin(), idxs.end());
            close_gizmo();
            Plater::TakeSnapshot       snapshot(p, "Claude: delete objects");
            json                       names = json::array();
            std::vector<ItemForDelete> items;
            for (int idx : idxs) {
                names.push_back(p->model().objects[idx]->name);
                items.emplace_back(itObject, idx, -1);
            }
            wxGetApp().obj_list()->delete_from_model_and_list(items);
            p->set_plater_dirty(true);
            return {{"deleted_objects", names}, {"objects_left", p->model().objects.size()}};
        }, 120000);
    }
    return on_gui([args]() -> json {
        Plater      *p       = plater();
        const int    obj_idx = find_object(args);
        ModelObject *mo      = p->model().objects[obj_idx];
        close_gizmo();
        if (args.contains("parts") && args["parts"].is_array() && !args["parts"].empty()) {
            // several parts, highest index first so that the others keep theirs
            std::vector<int> idxs;
            for (const json &e : args["parts"]) {
                const int vi = find_part(mo, json{{"part", e}});
                if (std::find(idxs.begin(), idxs.end(), vi) == idxs.end())
                    idxs.push_back(vi);
            }
            std::sort(idxs.rbegin(), idxs.rend());
            int solid_left = 0;
            for (int vi = 0; vi < int(mo->volumes.size()); ++vi)
                if (mo->volumes[vi]->is_model_part() && std::find(idxs.begin(), idxs.end(), vi) == idxs.end())
                    ++solid_left;
            if (solid_left == 0)
                throw ToolError("that would delete every solid part; delete the object instead");
            Plater::TakeSnapshot snapshot(p, "Claude: delete parts of " + mo->name);
            json names = json::array();
            for (int vi : idxs) {
                names.push_back(mo->volumes[vi]->name);
                wxGetApp().obj_list()->delete_from_model_and_list(itVolume, obj_idx, vi);
            }
            p->set_plater_dirty(true);
            return {{"deleted_parts", names}, {"object", mo->name}, {"parts", parts_json(obj_idx, mo, plate_of_instance(obj_idx, 0))}};
        }
        if (args.contains("part") && !args["part"].is_null()) {
            const int vol_idx = find_part(mo, args);
            const int parts   = int(std::count_if(mo->volumes.begin(), mo->volumes.end(), [](const ModelVolume *v) { return v->is_model_part(); }));
            if (mo->volumes[vol_idx]->is_model_part() && parts < 2)
                throw ToolError("that is the object's only part; delete the object instead");
            const std::string name = mo->volumes[vol_idx]->name;
            wxGetApp().obj_list()->delete_from_model_and_list(itVolume, obj_idx, vol_idx);
            p->set_plater_dirty(true);
            return {{"deleted_part", name}, {"object", mo->name}, {"parts", parts_json(obj_idx, mo, plate_of_instance(obj_idx, 0))}};
        }
        const std::string name = mo->name;
        wxGetApp().obj_list()->delete_from_model_and_list(itObject, obj_idx, -1);
        p->set_plater_dirty(true);
        json left = json::array();
        for (size_t i = 0; i < p->model().objects.size(); ++i)
            left.push_back({{"index", i}, {"name", p->model().objects[i]->name}});
        return {{"deleted_object", name}, {"objects_now", left}};
    });
}

// a solid from outlines: bottom at z0, top at z1 (unscaled mm, plate world coordinates)
indexed_triangle_set extrude_outlines(const ExPolygons &outlines_in, double z0, double z1)
{
    // 5 micrometres: invisible, but no two corners closer than a float vertex can tell apart, no slivers
    ExPolygons outlines = union_ex(expolygons_simplify(outlines_in, scale_(0.005)));
    indexed_triangle_set its;
    auto add_tri = [&its](const Vec3d &a, const Vec3d &b, const Vec3d &c) {
        const int i = int(its.vertices.size());
        its.vertices.emplace_back(a.cast<float>());
        its.vertices.emplace_back(b.cast<float>());
        its.vertices.emplace_back(c.cast<float>());
        its.indices.emplace_back(i, i + 1, i + 2);
    };
    const std::vector<Vec3d> top    = triangulate_expolygons_3d(outlines, z1, NORMALS_UP);
    const std::vector<Vec3d> bottom = triangulate_expolygons_3d(outlines, z0, !NORMALS_UP);
    for (size_t i = 0; i + 2 < top.size(); i += 3)
        add_tri(top[i], top[i + 1], top[i + 2]);
    for (size_t i = 0; i + 2 < bottom.size(); i += 3)
        add_tri(bottom[i], bottom[i + 1], bottom[i + 2]);
    auto walls = [&](const Polygon &poly) {
        const size_t n = poly.points.size();
        for (size_t i = 0; i < n; ++i) {
            const Vec2d a = unscale(poly.points[i]), b = unscale(poly.points[(i + 1) % n]);
            add_tri(Vec3d(a.x(), a.y(), z0), Vec3d(b.x(), b.y(), z0), Vec3d(b.x(), b.y(), z1));
            add_tri(Vec3d(a.x(), a.y(), z0), Vec3d(b.x(), b.y(), z1), Vec3d(a.x(), a.y(), z1));
        }
    };
    for (const ExPolygon &ex : outlines) {
        walls(ex.contour);
        for (const Polygon &hole : ex.holes)
            walls(hole);
    }
    its_merge_vertices(its);
    return its;
}

ExPolygon rounded_rect(double w, double h, double r, double cx, double cy)
{
    r = std::clamp(r, 0., std::min(w, h) / 2. - 0.01);
    Polygon     poly;
    const int   seg = r > 0. ? std::max(4, int(std::ceil(r * 2.))) : 0;
    const Vec2d corners[4] = {{cx + w / 2 - r, cy - h / 2 + r}, {cx + w / 2 - r, cy + h / 2 - r}, {cx - w / 2 + r, cy + h / 2 - r}, {cx - w / 2 + r, cy - h / 2 + r}};
    for (int c = 0; c < 4; ++c) {
        const double a0 = -M_PI / 2. + c * M_PI / 2.;
        if (seg == 0)
            poly.points.emplace_back(scaled(corners[c].x() + (c == 0 || c == 1 ? r : -r)), scaled(corners[c].y() + (c == 1 || c == 2 ? r : -r)));
        for (int i = 0; i <= seg && seg > 0; ++i) {
            const double a = a0 + (M_PI / 2.) * i / seg;
            poly.points.emplace_back(scaled(corners[c].x() + r * std::cos(a)), scaled(corners[c].y() + r * std::sin(a)));
        }
    }
    if (r <= 0.) {
        poly.points = {Point(scaled(cx - w / 2), scaled(cy - h / 2)), Point(scaled(cx + w / 2), scaled(cy - h / 2)),
                       Point(scaled(cx + w / 2), scaled(cy + h / 2)), Point(scaled(cx - w / 2), scaled(cy + h / 2))};
    }
    return ExPolygon(poly);
}

// the outline of an object's parts at a height, in plate world coordinates
ExPolygons object_outline(const ModelObject *mo, double z, int only_part)
{
    ExPolygons all;
    for (size_t vi = 0; vi < mo->volumes.size(); ++vi) {
        const ModelVolume *mv = mo->volumes[vi];
        if (!mv->is_model_part() || (only_part >= 0 && int(vi) != only_part))
            continue;
        indexed_triangle_set its = mv->mesh().its;
        const Transform3f    t   = (mo->instances.front()->get_matrix() * mv->get_matrix()).cast<float>();
        for (Vec3f &v : its.vertices)
            v = t * v;
        const std::vector<ExPolygons> cut = slice_mesh_ex(its, std::vector<float>{float(z)});
        if (!cut.empty())
            append(all, cut.front());
    }
    return union_ex(all);
}

// a circle as a polygon (scaled), 'seg' corners (0 = by size)
Polygon circle_polygon(double cx, double cy, double r, int seg = 0)
{
    if (seg <= 0)
        seg = std::clamp(int(std::ceil(2. * M_PI * r / 0.3)), 24, 240);
    Polygon poly;
    for (int i = 0; i < seg; ++i) {
        const double a = 2. * M_PI * i / seg;
        poly.points.emplace_back(scaled(cx + r * std::cos(a)), scaled(cy + r * std::sin(a)));
    }
    return poly;
}

// a cone or frustum standing on z0: bottom diameter d0, top diameter d1 (0 = a point)
indexed_triangle_set make_frustum(double cx, double cy, double z0, double d0, double d1, double h)
{
    indexed_triangle_set its;
    const int seg = std::clamp(int(std::ceil(M_PI * std::max(d0, d1) / 0.3)), 24, 240);
    const double r0 = d0 / 2., r1 = d1 / 2.;
    // centre bottom, centre top, then the bottom ring, then the top ring
    its.vertices.emplace_back(float(cx), float(cy), float(z0));
    its.vertices.emplace_back(float(cx), float(cy), float(z0 + h));
    for (int i = 0; i < seg; ++i) {
        const double a = 2. * M_PI * i / seg;
        its.vertices.emplace_back(float(cx + r0 * std::cos(a)), float(cy + r0 * std::sin(a)), float(z0));
    }
    for (int i = 0; i < seg; ++i) {
        const double a = 2. * M_PI * i / seg;
        its.vertices.emplace_back(float(cx + r1 * std::cos(a)), float(cy + r1 * std::sin(a)), float(z0 + h));
    }
    for (int i = 0; i < seg; ++i) {
        const int j = (i + 1) % seg;
        const int b0 = 2 + i, b1 = 2 + j, t0 = 2 + seg + i, t1 = 2 + seg + j;
        its.indices.emplace_back(0, b1, b0); // bottom, facing down
        if (r1 > 1e-6) {
            its.indices.emplace_back(1, t0, t1); // top, facing up
            its.indices.emplace_back(b0, b1, t1);
            its.indices.emplace_back(b0, t1, t0);
        } else
            its.indices.emplace_back(b0, b1, 1); // to the point
    }
    its_compactify_vertices(its);
    return its;
}

// turns a flat outline about (cx, cy) by deg, and mirrors it left-right first when asked
void turn_outline(ExPolygons &shape, double cx, double cy, double deg, bool mirror)
{
    if (!mirror && std::abs(deg) < 1e-9)
        return;
    const Point c(scaled(cx), scaled(cy));
    for (ExPolygon &ex : shape) {
        ex.translate(-c.x(), -c.y());
        if (mirror)
            ex.scale(-1., 1.);
        if (std::abs(deg) > 1e-9)
            ex.rotate(deg * M_PI / 180.);
        ex.translate(c);
        ex.contour.make_counter_clockwise();
        for (Polygon &h : ex.holes)
            h.make_clockwise();
    }
}

// The solid of one add_part / create_object shape, in plate world coordinates: its middle at 'center', its bottom at z0.
// 'mo' is the object the part goes into (for 'outline'); may be null.
indexed_triangle_set make_shape(const json &args, const ModelObject *mo, const Vec2d &center, double z0, std::string &made)
{
    Plater           *p     = plater();
    const std::string shape = lower(str(args, "shape", "box"));
    const double      turn  = num(args, "rotate_deg", 0.);
    const bool        flip  = flag(args, "mirror", false);
    auto size_arg = [&](int n, const char *what) {
        if (!args.contains("size_mm") || !args["size_mm"].is_array() || int(args["size_mm"].size()) != n)
            throw ToolError(std::string("give 'size_mm' as ") + what);
        std::vector<double> v;
        for (const json &e : args["size_mm"]) {
            if (!e.is_number())
                throw ToolError("'size_mm' holds numbers");
            v.push_back(e.get<double>());
        }
        return v;
    };
    auto positive = [](const std::vector<double> &v) {
        for (double e : v)
            if (e <= 0.)
                throw ToolError("sizes must be above 0");
    };
    // a flat outline (centred on 'center') made into a solid of height h
    auto slab = [&](ExPolygons outline, double h) {
        turn_outline(outline, center.x(), center.y(), turn, flip);
        return extrude_outlines(outline, z0, z0 + h);
    };
    auto mm = [](double v) {
        std::ostringstream o;
        o << r2(v);
        return o.str();
    };
    indexed_triangle_set its;
    if (shape == "box" || shape == "rounded_box") {
        const std::vector<double> s = size_arg(3, "[x, y, z]");
        positive(s);
        const double r = shape == "rounded_box" ? num(args, "corner_radius_mm", 2.) : 0.;
        its  = slab({rounded_rect(s[0], s[1], r, center.x(), center.y())}, s[2]);
        made = shape + " " + mm(s[0]) + " x " + mm(s[1]) + " x " + mm(s[2]) + " mm";
    } else if (shape == "cylinder") {
        const std::vector<double> s = size_arg(2, "[diameter, height]");
        positive(s);
        its  = slab({ExPolygon(circle_polygon(center.x(), center.y(), s[0] / 2.))}, s[1]);
        made = "cylinder d " + mm(s[0]) + " x " + mm(s[1]) + " mm";
    } else if (shape == "tube") {
        // a ring: a keyring loop, a spacer, a bushing
        const std::vector<double> s = size_arg(3, "[outer diameter, inner diameter, height]");
        if (s[0] <= 0. || s[2] <= 0. || s[1] < 0. || s[1] >= s[0])
            throw ToolError("tube: the outer diameter must be bigger than the inner one, and the height above 0");
        ExPolygon ring(circle_polygon(center.x(), center.y(), s[0] / 2.));
        if (s[1] > 0.) {
            Polygon hole = circle_polygon(center.x(), center.y(), s[1] / 2.);
            hole.make_clockwise();
            ring.holes.push_back(hole);
        }
        its  = slab({ring}, s[2]);
        made = "tube d " + mm(s[0]) + " / hole " + mm(s[1]) + " x " + mm(s[2]) + " mm";
    } else if (shape == "cone") {
        const std::vector<double> s = size_arg(3, "[bottom diameter, top diameter (0 = a point), height]");
        if (s[0] < 0. || s[1] < 0. || s[2] <= 0. || (s[0] <= 0. && s[1] <= 0.))
            throw ToolError("cone: diameters 0 or more (not both 0), height above 0");
        if (s[0] <= 0.) {
            // a point at the bottom: build it the other way up
            its = make_frustum(center.x(), center.y(), 0., s[1], 0., s[2]);
            for (Vec3f &v : its.vertices)
                v.z() = float(z0 + s[2]) - v.z();
            for (stl_triangle_vertex_indices &f : its.indices)
                std::swap(f[1], f[2]);
        } else
            its = make_frustum(center.x(), center.y(), z0, s[0], s[1], s[2]);
        made = "cone d " + mm(s[0]) + " to " + mm(s[1]) + " x " + mm(s[2]) + " mm";
    } else if (shape == "sphere") {
        const std::vector<double> s = size_arg(1, "[diameter]");
        positive(s);
        its = its_make_sphere(s[0] / 2., 2. * M_PI / std::clamp(std::ceil(M_PI * s[0] / 0.4), 24., 180.));
        for (Vec3f &v : its.vertices)
            v += Vec3f(float(center.x()), float(center.y()), float(z0 + s[0] / 2.));
        made = "sphere d " + mm(s[0]) + " mm";
    } else if (shape == "polygon") {
        // any flat outline: [[x, y], ...] around (0, 0)
        if (!args.contains("points_mm") || !args["points_mm"].is_array() || args["points_mm"].size() < 3)
            throw ToolError("polygon: give 'points_mm', at least 3 [x, y] corners around (0, 0)");
        Polygon poly;
        for (const json &pt : args["points_mm"]) {
            if (!pt.is_array() || pt.size() != 2 || !pt[0].is_number() || !pt[1].is_number())
                throw ToolError("each of 'points_mm' is [x, y]");
            poly.points.emplace_back(scaled(center.x() + pt[0].get<double>()), scaled(center.y() + pt[1].get<double>()));
        }
        const double h = num(args, "height_mm", 0.);
        if (h <= 0.)
            throw ToolError("polygon: give 'height_mm', its thickness");
        ExPolygons outline = union_ex(Polygons{poly});
        if (outline.empty())
            throw ToolError("polygon: the corners make no area (they must not cross each other)");
        its  = slab(outline, h);
        made = "polygon with " + std::to_string(poly.points.size()) + " corners, " + mm(h) + " mm thick";
    } else if (shape == "text") {
        // letters from a font on this computer, as one part (raised text, or a negative part for engraved text)
        const double h  = num(args, "height_mm", 1.);
        const double th = num(args, "text_height_mm", 8.);
        if (h <= 0.)
            throw ToolError("text: 'height_mm' is its thickness, above 0");
        std::string font_used;
        ExPolygons  outline;
        try {
            outline = MiniMe::text_outline(str(args, "text", ""), str(args, "font", ""), th, font_used);
        } catch (const std::exception &e) {
            throw ToolError(std::string("text: ") + e.what());
        }
        for (ExPolygon &ex : outline)
            ex.translate(Point(scaled(center.x()), scaled(center.y())));
        const BoundingBox b = get_extents(outline);
        its  = slab(outline, h);
        made = "text '" + str(args, "text", "") + "', " + mm(unscale<double>(b.size().x())) + " x " + mm(th) + " mm, " + mm(h) +
               " mm thick, font " + boost::filesystem::path(font_used).filename().string();
    } else if (shape == "hull" || shape == "mesh") {
        // 3D shapes from points [x, y, z] around (center x, center y, bottom_z_mm): hull = the convex solid around the points
        // (wedges, ramps, angled cutters, chamfers); mesh = exactly these triangles (any closed solid)
        if (!args.contains("points_mm") || !args["points_mm"].is_array() || args["points_mm"].size() < 4)
            throw ToolError(shape + ": give 'points_mm', at least 4 [x, y, z] points around (0, 0, 0) = the middle at bottom_z_mm");
        std::vector<Vec3f> pts;
        for (const json &pt : args["points_mm"]) {
            if (!pt.is_array() || pt.size() != 3 || !pt[0].is_number() || !pt[1].is_number() || !pt[2].is_number())
                throw ToolError("each of 'points_mm' is [x, y, z] here");
            pts.emplace_back(float(center.x() + pt[0].get<double>()), float(center.y() + pt[1].get<double>()), float(z0 + pt[2].get<double>()));
        }
        if (shape == "hull") {
            its = its_convex_hull(pts);
            if (its.indices.size() < 4)
                throw ToolError("hull: the points are flat or in a line (no volume)");
            made = "convex solid around " + std::to_string(pts.size()) + " points";
        } else {
            if (!args.contains("triangles") || !args["triangles"].is_array() || args["triangles"].size() < 4)
                throw ToolError("mesh: give 'triangles', [[a, b, c], ...] point indexes, counter-clockwise seen from outside, closed");
            its.vertices = pts;
            for (const json &t : args["triangles"]) {
                if (!t.is_array() || t.size() != 3)
                    throw ToolError("each triangle is [a, b, c]");
                stl_triangle_vertex_indices f(t[0].get<int>(), t[1].get<int>(), t[2].get<int>());
                for (int k = 0; k < 3; ++k)
                    if (f[k] < 0 || f[k] >= int(pts.size()))
                        throw ToolError("triangle point " + std::to_string(f[k]) + " does not exist");
                its.indices.push_back(f);
            }
            if (its_num_open_edges(its) > 0)
                throw ToolError("mesh: the triangles do not close the solid (" + std::to_string(its_num_open_edges(its)) +
                                " open edges); every edge must be shared by exactly two triangles");
            made = "mesh with " + std::to_string(its.indices.size()) + " triangles";
        }
    } else if (shape == "outline") {
        // the outline of an object (or one of its parts) at a height, made into a slab
        const ModelObject *src = mo;
        if (args.contains("outline_of") && !args["outline_of"].is_null())
            src = p->model().objects[find_object(json{{"object", args["outline_of"]}})];
        if (src == nullptr)
            throw ToolError("outline: give 'outline_of', the object to take the outline from");
        int src_part = -1;
        if (args.contains("outline_part") && !args["outline_part"].is_null())
            src_part = find_part(src, json{{"part", args["outline_part"]}});
        // by default the middle of the part (or of the object)
        const BoundingBoxf3 sbb   = src_part >= 0 ? part_box(src, src->volumes[src_part]) : src->instance_bounding_box(0);
        const double        at    = num(args, "outline_at_z_mm", (sbb.min.z() + sbb.max.z()) / 2.);
        const double        h     = num(args, "height_mm", 0.);
        const double        inset = num(args, "inset_mm", 0.);
        if (h <= 0.)
            throw ToolError("give 'height_mm', the thickness of the slab");
        // the outline of what prints there: negative parts (holes, cut-outs) are subtracted unless only one part is asked for
        ExPolygons outline = src_part >= 0 || flag(args, "ignore_negative_parts", false) ? object_outline(src, at, src_part) : object_solid_at(src, at);
        if (outline.empty())
            throw ToolError("nothing of that object is at z " + mm(at) + " mm");
        if (inset != 0.)
            outline = offset_ex(outline, float(scale_(-inset)));
        if (outline.empty())
            throw ToolError("the inset leaves nothing");
        const Vec2d oc = unscale(get_extents(outline).center());
        if (args.contains("center_on_plate_mm") || mo == nullptr)
            for (ExPolygon &ex : outline)
                ex.translate(Point(scaled(center.x() - oc.x()), scaled(center.y() - oc.y())));
        else {
            // where it is: turn it about its own middle
            ExPolygons turned = outline;
            turn_outline(turned, oc.x(), oc.y(), turn, flip);
            its  = extrude_outlines(turned, z0, z0 + h);
            made = "outline of '" + src->name + "' at z " + mm(at) + " mm, inset " + mm(inset) + " mm, " + mm(h) + " mm thick";
            return its;
        }
        its  = slab(outline, h);
        made = "outline of '" + src->name + "' at z " + mm(at) + " mm, inset " + mm(inset) + " mm, " + mm(h) + " mm thick";
    } else if (shape == "file") {
        const std::string path = str(args, "path", "");
        const std::string ext  = lower(boost::filesystem::path(path).extension().string());
        if (path.empty() || (ext != ".stl" && ext != ".obj") || !boost::filesystem::exists(path))
            throw ToolError("give 'path', an existing .stl or .obj file");
        // the file's own solids as they are in the file (it has no placed instance, so Model::mesh() would be empty)
        Model        loaded = Model::read_from_file(path, nullptr, nullptr, LoadStrategy::LoadModel);
        TriangleMesh m;
        for (const ModelObject *lo : loaded.objects)
            for (const ModelVolume *lv : lo->volumes)
                if (lv->is_model_part()) {
                    TriangleMesh vm = lv->mesh();
                    vm.transform(lv->get_matrix());
                    m.merge(vm);
                }
        if (m.empty())
            throw ToolError("the file has no solid in it");
        if (std::abs(turn) > 1e-9)
            m.rotate_z(float(turn * M_PI / 180.));
        if (flip)
            m.mirror_x();
        const BoundingBoxf3 mb = m.bounding_box();
        m.translate(float(center.x() - mb.center().x()), float(center.y() - mb.center().y()), float(z0 - mb.min.z()));
        its  = m.its;
        made = "from " + boost::filesystem::path(path).filename().string() + " (" + mm(mb.size().x()) + " x " + mm(mb.size().y()) + " x " +
               mm(mb.size().z()) + " mm)";
    } else
        throw ToolError("'shape' is box, rounded_box, cylinder, tube, cone, sphere, polygon, text, hull, mesh, outline or file");
    if (its.indices.empty())
        throw ToolError("the shape came out empty");
    // tilt: turn the solid about its middle around x, then y (angled cuts, chamfers, slanted pins); it keeps its middle and
    // its bottom stays at bottom_z_mm unless keep_position (hull/mesh points stay where they were given)
    if (args.contains("tilt_deg")) {
        const json &t = args["tilt_deg"];
        if (!t.is_array() || t.size() != 2 || !t[0].is_number() || !t[1].is_number())
            throw ToolError("'tilt_deg' is [around x, around y] in degrees");
        BoundingBoxf3 bb = bounding_box(its);
        const Vec3d   c  = bb.center();
        const Transform3d tr = Geometry::translation_transform(c) *
                               Geometry::rotation_transform(Vec3d(t[0].get<double>() * M_PI / 180., t[1].get<double>() * M_PI / 180., 0.)) *
                               Geometry::translation_transform(-c);
        for (Vec3f &v : its.vertices)
            v = (tr * v.cast<double>()).cast<float>();
        if (!flag(args, "keep_position", false) && shape != "hull" && shape != "mesh") {
            const double dz = z0 - bounding_box(its).min.z();
            for (Vec3f &v : its.vertices)
                v.z() += float(dz);
        }
        made += ", tilted " + std::to_string(int(std::round(t[0].get<double>()))) + "/" + std::to_string(int(std::round(t[1].get<double>()))) + " deg";
    }
    return its;
}

// one add_part (on the GUI thread)
json add_part_gui(const json &args)
{
    const std::string type  = lower(str(args, "type", "part"));
    if (type != "part" && type != "modifier" && type != "negative" && type != "support_blocker" && type != "support_enforcer")
        throw ToolError("'type' is part, modifier, negative, support_blocker or support_enforcer");
    {
        Plater      *p       = plater();
        const int    obj_idx = find_object(args);
        ModelObject *mo      = p->model().objects[obj_idx];
        const int    pi      = plate_of_instance(obj_idx, 0);
        const Vec2d  o       = plate_origin(pi);
        const BoundingBoxf3 obj_bb = mo->instance_bounding_box(0);
        Vec2d center(obj_bb.center().x(), obj_bb.center().y());
        if (args.contains("center_on_plate_mm")) {
            const json &c = args["center_on_plate_mm"];
            if (!c.is_array() || c.size() != 2)
                throw ToolError("'center_on_plate_mm' is [x, y] on the plate");
            center = Vec2d(o.x() + c[0].get<double>(), o.y() + c[1].get<double>());
        }
        const double         z0 = num(args, "bottom_z_mm", 0.);
        std::string          made;
        indexed_triangle_set its = make_shape(args, mo, center, z0, made);

        close_gizmo();
        Plater::TakeSnapshot snapshot(p, "Claude: add part to " + mo->name);
        TriangleMesh mesh(std::move(its));
        // from plate to object coordinates
        mesh.transform(mo->instances.front()->get_matrix().inverse(), true);
        const ModelVolumeType vtype = type == "modifier" ? ModelVolumeType::PARAMETER_MODIFIER :
                                      type == "negative" ? ModelVolumeType::NEGATIVE_VOLUME :
                                      type == "support_blocker" ? ModelVolumeType::SUPPORT_BLOCKER :
                                      type == "support_enforcer" ? ModelVolumeType::SUPPORT_ENFORCER : ModelVolumeType::MODEL_PART;
        ModelVolume *mv = mo->add_volume(std::move(mesh), vtype);
        mv->name        = str(args, "name", type == "part" ? "Claude part" : type == "modifier" ? "Claude modifier" :
                                               type == "support_blocker" ? "Claude support blocker" :
                                               type == "support_enforcer" ? "Claude support enforcer" : "Claude hole");
        if (args.contains("filament") && (type == "part" || type == "modifier")) {
            const int f = check_filament(int(num(args, "filament", 1)), false);
            mv->config.set_key_value("extruder", new ConfigOptionInt(f));
        }
        mo->invalidate_bounding_box();
        if (vtype == ModelVolumeType::MODEL_PART)
            mo->ensure_on_bed(false);
        wxGetApp().obj_list()->add_volumes_to_object_in_list(size_t(obj_idx));
        p->changed_object(obj_idx);
        p->set_plater_dirty(true);
        return {{"added", made}, {"object", mo->name}, {"part_index", int(mo->volumes.size()) - 1}, {"parts", parts_json(obj_idx, mo, pi)}};
    }
}

json tool_add_part(const json &args)
{
    if (!args.contains("parts"))
        return on_gui([args]() -> json { return add_part_gui(args); });
    if (!args["parts"].is_array() || args["parts"].empty())
        throw ToolError("'parts' is a list of parts, each with the same fields as one add_part");
    // several parts in one undo step: each item's fields over the shared ones
    return on_gui([args]() -> json {
        Plater *p = plater();
        close_gizmo();
        Plater::TakeSnapshot snapshot(p, "Claude: add parts");
        json added = json::array(), last;
        for (const json &item : args["parts"]) {
            if (!item.is_object())
                throw ToolError("each item of 'parts' is an object like one add_part");
            json one = args;
            one.erase("parts");
            for (auto &[k, v] : item.items())
                one[k] = v;
            try {
                last = add_part_gui(one);
            } catch (const std::exception &e) {
                throw ToolError("parts[" + std::to_string(added.size()) + "]: " + e.what() +
                                (added.empty() ? "" : " (the parts before it were added; one undo removes them all)"));
            }
            added.push_back({{"added", last["added"]}, {"object", last["object"]}, {"part_index", last["part_index"]}});
        }
        return {{"added", added}, {"parts", last["parts"]}};
    });
}

// the printer's printable area on a plate, in plate world coordinates (the printable_area setting, moved to the plate)
BoundingBoxf printable_area_world(int pi)
{
    BoundingBoxf bb;
    const DynamicPrintConfig full = wxGetApp().preset_bundle->full_config();
    if (const auto *area = full.option<ConfigOptionPoints>("printable_area"); area != nullptr)
        for (const Vec2d &pt : area->values)
            bb.merge(pt);
    if (!bb.defined) {
        const BoundingBoxf3 b3 = plater()->get_partplate_list().get_plate(pi)->get_build_volume();
        return BoundingBoxf(Vec2d(b3.min.x(), b3.min.y()), Vec2d(b3.max.x(), b3.max.y()));
    }
    const Vec2d o = plate_origin(pi);
    return BoundingBoxf(bb.min + o, bb.max + o);
}

// ------------------------------------------------------------------------------------------------ new objects, plates

// MiniMe adds no plate while it slices in the background (that is what keeps the preview safe): when a tool is about to make a
// new plate, wait here, off the GUI thread, until the slice is done (at most 'seconds')
void wait_while_slicing(const json &args, bool always = false)
{
    const bool wants_new_plate = always || (args.contains("plate") && args["plate"].is_number_integer() &&
                                            on_gui([]() -> json { return plater()->get_partplate_list().get_plate_count(); }).get<int>() ==
                                                args["plate"].get<int>());
    if (!wants_new_plate)
        return;
    for (int waited = 0; waited < 60000; waited += 250) {
        if (!on_gui([]() -> json { return plater()->is_background_process_slicing(); }).get<bool>())
            return;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
}

// the plate a new object goes to: 'plate' (the plate count = a new plate), else the current one
int target_plate(const json &args)
{
    Plater        *p      = plater();
    PartPlateList &plates = p->get_partplate_list();
    if (args.contains("plate") && args["plate"].is_number_integer() && args["plate"].get<int>() == plates.get_plate_count()) {
        if (!p->can_add_plate())
            throw ToolError("MiniMe cannot add another plate now (it is slicing, or has the most plates it can)");
        plates.create_plate();
        plates.update_plate_trans(plates.get_plate_count());
        return plates.get_plate_count() - 1;
    }
    return plate_arg(args);
}

// where something of this size goes on a plate: [x, y] given, the middle of an empty plate, or the nearest free spot
Vec2d spot_on_plate(const json &args, int pi, const Vec2d &size)
{
    Plater        *p      = plater();
    PartPlateList &plates = p->get_partplate_list();
    if (args.contains("center_on_plate_mm")) {
        const json &c = args["center_on_plate_mm"];
        if (!c.is_array() || c.size() != 2 || !c[0].is_number() || !c[1].is_number())
            throw ToolError("'center_on_plate_mm' is [x, y] on the plate");
        return plate_origin(pi) + Vec2d(c[0].get<double>(), c[1].get<double>());
    }
    const Vec3d mid = plates.get_plate(pi)->get_build_volume().center();
    if (plates.get_plate(pi)->get_obj_and_inst_set().empty())
        return Vec2d(mid.x(), mid.y());
    if (pi != plates.get_curr_plate_index())
        p->select_plate(pi);
    const Vec2f cell = p->canvas3D()->get_nearest_empty_cell(Vec2f(float(mid.x()), float(mid.y())), Vec2f(float(size.x() + 1.), float(size.y() + 1.)));
    return cell.cast<double>();
}

struct NewPart
{
    indexed_triangle_set its; // plate world coordinates
    std::string          name;
    int                  filament{0};
    ModelVolumeType      type{ModelVolumeType::MODEL_PART};
};

// a new object made of these parts, where they are; returns its index
int add_new_object(const std::string &name, std::vector<NewPart> parts)
{
    Plater *p     = plater();
    Model  &model = p->model();
    BoundingBoxf3 bb;
    for (const NewPart &np : parts)
        if (np.type == ModelVolumeType::MODEL_PART)
            bb.merge(bounding_box(np.its));
    if (!bb.defined)
        throw ToolError("nothing solid to make");
    const Vec3d  off(bb.center().x(), bb.center().y(), bb.min.z());
    ModelObject *obj = model.add_object();
    obj->name        = unique_object_name(name, obj);
    for (NewPart &np : parts) {
        TriangleMesh mesh(std::move(np.its));
        mesh.translate(-off.cast<float>());
        ModelVolume *mv = obj->add_volume(std::move(mesh), np.type);
        mv->name        = np.name;
        if (np.filament > 0 && np.type != ModelVolumeType::NEGATIVE_VOLUME)
            mv->config.set_key_value("extruder", new ConfigOptionInt(np.filament));
    }
    if (!parts.empty() && parts.front().filament > 0)
        obj->config.set_key_value("extruder", new ConfigOptionInt(parts.front().filament));
    ModelInstance *inst = obj->add_instance();
    inst->set_offset(off);
    obj->invalidate_bounding_box();
    obj->ensure_on_bed(false);
    model.set_assembly_pos(obj);
    const size_t idx = model.objects.size() - 1;
    wxGetApp().obj_list()->paste_objects_into_list({idx});
    p->set_plater_dirty(true);
    return int(idx);
}

json object_summary(int idx)
{
    const ModelObject  *mo = plater()->model().objects[idx];
    const BoundingBoxf3 bb = mo->instance_bounding_box(0);
    const int           pi = plate_of_instance(idx, 0);
    const Vec2d         o  = plate_origin(pi);
    return {{"index", idx}, {"name", mo->name}, {"plate", pi}, {"center_on_plate_mm", xy(Vec2d(bb.center().x() - o.x(), bb.center().y() - o.y()))},
            {"size_mm", xyz(bb.size())}};
}

json tool_create_object(const json &args)
{
    wait_while_slicing(args);
    return on_gui([args]() -> json {
        Plater *p = plater();
        close_gizmo();
        Plater::TakeSnapshot snapshot(p, "Claude: new object");
        const int   pi = target_plate(args);
        std::string made;
        // made at the plate's middle first, then moved to its spot
        const Vec3d          mid = p->get_partplate_list().get_plate(pi)->get_build_volume().center();
        indexed_triangle_set its = make_shape(args, nullptr, Vec2d(mid.x(), mid.y()), 0., made);
        const BoundingBoxf3  bb  = bounding_box(its);
        const Vec2d          at  = spot_on_plate(args, pi, Vec2d(bb.size().x(), bb.size().y()));
        for (Vec3f &v : its.vertices)
            v += Vec3f(float(at.x() - bb.center().x()), float(at.y() - bb.center().y()), 0.f);
        const int fil = args.contains("filament") ? check_filament(int(num(args, "filament", 1)), false) : 0;
        const int idx = add_new_object(str(args, "name", lower(str(args, "shape", "box"))), {NewPart{std::move(its), str(args, "name", made), fil}});
        json j = object_summary(idx);
        j["made"] = made;
        j["note"] = "add more with add_part (shapes, text, holes as negative parts); move it with transform_object";
        return j;
    }, 120000);
}

json tool_add_filament(const json &args)
{
    return on_gui([args]() -> json {
        PresetBundle     *pb     = wxGetApp().preset_bundle;
        const size_t      before = pb->filament_presets.size();
        const std::string col    = str(args, "colour", "");
        wxColour          c      = col.empty() ? Plater::get_next_color_for_filament() : wxColour(wxString::FromUTF8(col));
        if (!c.IsOk())
            throw ToolError("'colour' is #RRGGBB");
        std::string preset = str(args, "preset", "");
        if (!preset.empty() && pb->filaments.find_preset(preset, false) == nullptr)
            throw ToolError("no filament preset called '" + preset + "' (get_scene lists the ones in use)");
        close_gizmo();
        plater()->sidebar().add_custom_filament(c, preset);
        const size_t after = pb->filament_presets.size();
        if (after <= before)
            throw ToolError("MiniMe did not add a filament (it has the most it can, or it is busy)");
        plater()->set_plater_dirty(true);
        return {{"added_filament", int(after)}, {"filaments", int(after)}, {"preset", pb->filament_presets.back()},
                {"note", "set its colour with set_filament_colour if needed; give it to parts with set_filament / paint_color"}};
    });
}

// the filament settings people change most, shown by filament_profile get
const std::vector<std::string> &filament_profile_keys()
{
    static const std::vector<std::string> keys = {
        "filament_type", "filament_vendor", "nozzle_temperature_initial_layer", "nozzle_temperature", "nozzle_temperature_range_low",
        "nozzle_temperature_range_high", "textured_plate_temp_initial_layer", "textured_plate_temp", "hot_plate_temp_initial_layer",
        "hot_plate_temp", "cool_plate_temp_initial_layer", "cool_plate_temp", "eng_plate_temp_initial_layer", "eng_plate_temp",
        "filament_flow_ratio", "filament_max_volumetric_speed", "filament_density", "filament_cost", "filament_diameter",
        "enable_pressure_advance", "pressure_advance", "fan_min_speed", "fan_max_speed", "slow_down_layer_time", "slow_down_min_speed",
        "filament_retraction_length", "filament_retraction_speed", "filament_z_hop", "filament_z_hop_types", "filament_wipe",
        "temperature_vitrification", "filament_minimal_purge_on_wipe_tower"};
    return keys;
}

static std::string unsaved_settings_text(); // below, with set_printer

json tool_filament_profile(const json &args)
{
    const std::string action = lower(str(args, "action", "get"));
    if (action != "get" && action != "save")
        throw ToolError("'action' is get or save");
    return on_gui([args, action]() -> json {
        PresetBundle     *pb   = wxGetApp().preset_bundle;
        PresetCollection &fc   = pb->filaments;
        const int         slot = check_filament(int(num(args, "filament", 1)), false);
        if (action == "get") {
            const std::string name = str(args, "preset", pb->filament_presets[slot - 1]);
            const Preset     *pr   = fc.find_preset(name, false);
            if (pr == nullptr)
                throw ToolError("no filament preset called '" + name + "'");
            std::vector<std::string> keys = filament_profile_keys();
            if (args.contains("keys") && args["keys"].is_array())
                keys = args["keys"].get<std::vector<std::string>>();
            json values = json::object();
            for (const std::string &k : keys)
                if (pr->config.has(k))
                    values[k] = pr->config.opt_serialize(k);
            return {{"filament", slot}, {"preset", pr->name}, {"system_preset", pr->is_system}, {"inherits", pr->inherits()}, {"values", values},
                    {"note", "save makes a profile of your own from this one with other values, and puts it in the slot"}};
        }
        // save: a user filament profile from a base one with these values, put in the slot
        const std::string new_name = str(args, "name", "");
        if (new_name.empty())
            throw ToolError("give the new profile's 'name', e.g. 'Multifila PLA @BBL A1'");
        if (const Preset *existing = fc.find_preset(new_name, false); existing != nullptr && (existing->is_system || existing->is_default))
            throw ToolError("'" + new_name + "' is a system profile; give your own profile another name");
        if (wxGetApp().has_current_preset_changes())
            throw ToolError("there are unsaved setting changes in MiniMe (" + unsaved_settings_text() +
                            "); ask the user to save or discard them first, so they are not lost");
        const std::string base_name = str(args, "from", pb->filament_presets[slot - 1]);
        const Preset     *base      = fc.find_preset(base_name, false);
        if (base == nullptr)
            throw ToolError("no filament preset called '" + base_name + "'");
        // check every value before changing anything
        DynamicPrintConfig cfg = base->config;
        json               changed = json::object();
        json               values  = args.contains("values") && args["values"].is_object() ? args["values"] : json::object();
        // the brand and type the filament lists group it under
        if (args.contains("vendor"))
            values["filament_vendor"] = str(args, "vendor", "");
        if (args.contains("type"))
            values["filament_type"] = str(args, "type", "");
        if (flag(args, "all_printers", false)) {
            values["compatible_printers"]           = "";
            values["compatible_printers_condition"] = "";
        }
        if (args.contains("values") && !args["values"].is_object())
            throw ToolError("'values' is {setting: value}");
        {
            for (auto &[k, v] : values.items()) {
                if (!cfg.has(k))
                    throw ToolError("'" + k + "' is not a filament setting (filament_profile get lists the usual ones)");
                const std::string text = v.is_string() ? v.get<std::string>() : v.is_boolean() ? (v.get<bool>() ? "1" : "0") : v.dump();
                ConfigSubstitutionContext ctx(ForwardCompatibilitySubstitutionRule::Disable);
                try {
                    cfg.set_deserialize(k, text, ctx);
                } catch (const std::exception &e) {
                    throw ToolError("'" + k + "' = " + text + ": " + e.what());
                }
                changed[k] = cfg.opt_serialize(k);
            }
        }
        close_gizmo();
        const std::string shown = fc.get_edited_preset().name;
        // as the filament tab's Save as: the base becomes the edited preset, gets the values, is saved under the new name
        fc.select_preset_by_name(base->name, true);
        fc.get_edited_preset().config.apply(cfg);
        fc.save_current_preset(new_name, false, false);
        pb->update_compatible(PresetSelectCompatibleType::Never);
        if (fc.find_preset(new_name, false) == nullptr)
            throw ToolError("MiniMe did not save the profile");
        pb->set_filament_preset(slot - 1, new_name);
        plater()->on_filament_change(size_t(slot - 1));
        // the filament settings tab shows the first slot's filament again
        if (Tab *tab = wxGetApp().get_tab(Preset::TYPE_FILAMENT))
            tab->select_preset(pb->filament_presets[0]);
        plater()->sidebar().update_presets(Preset::TYPE_FILAMENT);
        plater()->on_config_change(pb->full_config());
        plater()->update_project_dirty_from_presets();
        pb->export_selections(*wxGetApp().app_config);
        (void) shown;
        return {{"filament", slot}, {"saved_profile", new_name}, {"based_on", base->name}, {"changed", changed},
                {"note", "a profile of the user's own (it shows under user presets, also in other projects); slice again to use it"}};
    });
}

json tool_variable_layer_height(const json &args)
{
    const std::string action = lower(str(args, "action", "get"));
    if (action != "get" && action != "reset" && action != "adaptive")
        throw ToolError("'action' is get, reset or adaptive");
    const double quality = std::clamp(num(args, "quality", 0.5), 0., 1.);
    return on_gui([args, action, quality]() -> json {
        Plater          *p = plater();
        std::vector<int> idxs;
        if (args.contains("objects") && args["objects"].is_array()) {
            for (const json &o : args["objects"])
                idxs.push_back(find_object(json{{"object", o}}));
        } else if (args.contains("object"))
            idxs.push_back(find_object(args));
        else
            for (size_t i = 0; i < p->model().objects.size(); ++i)
                idxs.push_back(int(i));
        json out = json::array();
        bool changed = false;
        std::unique_ptr<Plater::TakeSnapshot> snapshot;
        for (int idx : idxs) {
            ModelObject *mo = p->model().objects[idx];
            const std::vector<coordf_t> prof = mo->layer_height_profile.get();
            json j = {{"object", mo->name}, {"variable_layer_height", !prof.empty()}};
            if (prof.size() >= 4) {
                double hmin = 1e9, hmax = 0.;
                for (size_t k = 1; k < prof.size(); k += 2) {
                    hmin = std::min(hmin, double(prof[k]));
                    hmax = std::max(hmax, double(prof[k]));
                }
                j["layer_heights_mm"] = json::array({r2(hmin * 1000.) / 1000., r2(hmax * 1000.) / 1000.});
            }
            if ((action == "reset" && !prof.empty()) || action == "adaptive") {
                if (!snapshot) {
                    close_gizmo();
                    // the variable layer height editor keeps its own copy: close it first
                    if (GLCanvas3D *canvas = p->get_view3D_canvas3D(); canvas != nullptr && canvas->is_layers_editing_enabled())
                        canvas->enable_layers_editing(false);
                    snapshot = std::make_unique<Plater::TakeSnapshot>(p, "Claude: reset variable layer height");
                }
                if (action == "adaptive") {
                    // as the Variable layer height tool's Adaptive: thin layers where the surface slopes, thick ones elsewhere
                    const DynamicPrintConfig full = wxGetApp().preset_bundle->full_config();
                    const SlicingParameters  sp   = PrintObject::slicing_parameters(full, *mo, float(mo->instance_bounding_box(0).size().z()));
                    std::vector<double>      prof2 = layer_height_profile_adaptive(sp, *mo, float(quality));
                    if (prof2.empty())
                        throw ToolError("MiniMe made no adaptive layer heights for " + mo->name);
                    double hmin = 1e9, hmax = 0.;
                    for (size_t k = 1; k < prof2.size(); k += 2) {
                        hmin = std::min(hmin, prof2[k]);
                        hmax = std::max(hmax, prof2[k]);
                    }
                    mo->layer_height_profile.set(std::vector<coordf_t>(prof2.begin(), prof2.end()));
                    j["variable_layer_height"] = true;
                    j["layer_heights_mm"]      = json::array({std::round(hmin * 1000.) / 1000., std::round(hmax * 1000.) / 1000.});
                    j["made_adaptive"]         = true;
                } else {
                    mo->layer_height_profile.clear();
                    j["variable_layer_height"] = false;
                    j["reset"]                 = true;
                }
                p->changed_object(idx);
                wxGetApp().obj_list()->update_info_items(size_t(idx));
                changed = true;
            }
            if (action == "get" || j.contains("reset") || j.contains("made_adaptive") || args.contains("object") || args.contains("objects"))
                out.push_back(j);
        }
        if (changed)
            p->set_plater_dirty(true);
        return {{"objects", out},
                {"note", "a variable layer height (from the toolbar's Variable layer height, or saved in a project) wins over "
                         "layer_height and height ranges; after a reset the object prints with the normal layer height again"}};
    });
}

json tool_rename_chat(const json &args)
{
    const std::string title = str(args, "title", "");
    return on_gui([title]() -> json {
        const std::string err = ChatPanel::rename_current(title);
        if (!err.empty())
            throw ToolError(err);
        return {{"chat_name", title}};
    });
}

// a tool by name (for batch)
const Tool *find_tool(const std::string &name)
{
    for (const Tool &t : tools())
        if (t.name == name)
            return &t;
    return nullptr;
}

json tool_batch(const json &args)
{
    if (!args.contains("calls") || !args["calls"].is_array() || args["calls"].empty())
        throw ToolError("give 'calls': a list of {\"tool\": name, \"args\": {...}}");
    if (args["calls"].size() > 200)
        throw ToolError("at most 200 calls in one batch");
    const bool stop    = flag(args, "stop_on_error", true);
    const bool full    = flag(args, "full_results", false);
    json       results = json::array();
    int        done = 0, failed = 0;
    for (const json &c : args["calls"]) {
        const std::string name = c.is_object() ? c.value("tool", "") : "";
        json              r    = {{"tool", name}};
        try {
            if (name.empty() || name == "batch")
                throw ToolError("each call is {\"tool\": name, \"args\": {...}} (no batch inside batch)");
            const Tool *t = find_tool(name);
            if (t == nullptr)
                throw ToolError("there is no tool '" + name + "'");
            const json a   = c.contains("args") && c["args"].is_object() ? c["args"] : json::object();
            json       out = t->run(a);
            if (out.is_object() && out.contains("content")) // pictures are left out of a batch
                out = {{"note", "this tool's picture is not part of a batch result; call it on its own"}};
            std::string text = out.dump();
            if (!full && text.size() > 400)
                r["result"] = text.substr(0, 400) + " ...";
            else
                r["result"] = out;
            r["ok"] = true;
            ++done;
        } catch (const std::exception &e) {
            r["ok"]    = false;
            r["error"] = e.what();
            ++failed;
            results.push_back(r);
            if (stop) {
                results.push_back({{"stopped", "the calls after this one were not run (stop_on_error)"}});
                break;
            }
            continue;
        }
        results.push_back(r);
    }
    return {{"done", done}, {"failed", failed}, {"results", results},
            {"note", "each call is its own undo step; check the result with get_scene, section or slice"}};
}

// what an object prints at a height: its solid parts minus its negative parts, in plate world coordinates
ExPolygons object_solid_at(const ModelObject *mo, double z)
{
    ExPolygons solid, holes;
    for (const ModelVolume *mv : mo->volumes) {
        if (!mv->is_model_part() && !mv->is_negative_volume())
            continue;
        indexed_triangle_set its = mv->mesh().its;
        const Transform3f    t   = (mo->instances.front()->get_matrix() * mv->get_matrix()).cast<float>();
        for (Vec3f &v : its.vertices)
            v = t * v;
        const std::vector<ExPolygons> cut = slice_mesh_ex(its, std::vector<float>{float(z)});
        if (!cut.empty())
            append(mv->is_negative_volume() ? holes : solid, cut.front());
    }
    ExPolygons out = union_ex(solid);
    if (!holes.empty())
        out = diff_ex(out, union_ex(holes));
    return out;
}

json tool_overhangs(const json &args)
{
    return on_gui([args]() -> json {
        Plater            *p       = plater();
        const int          obj_idx = find_object(args);
        const ModelObject *mo      = p->model().objects[obj_idx];
        const BoundingBoxf3 bb     = mo->instance_bounding_box(0);
        const double step  = std::clamp(num(args, "step_mm", 0.2), 0.05, 2.);
        const double angle = std::clamp(num(args, "angle_deg", 45.), 0., 89.);
        const double min_a = std::max(0.01, num(args, "min_area_mm2", 1.));
        const double z_min = std::max(bb.min.z() + step, num(args, "z_min_mm", bb.min.z() + step));
        const double z_max = std::min(bb.max.z(), num(args, "z_max_mm", bb.max.z()));
        const int    pi    = plate_of_instance(obj_idx, 0);
        const Vec2d  o     = plate_origin(pi);
        // how far a layer may stick out past the one below without support
        const float  reach = float(scale_(step * std::tan(angle * M_PI / 180.)));
        json         found = json::array();
        ExPolygons   below = object_solid_at(mo, z_min - step * 0.5);
        int          count = 0;
        for (double z = z_min; z <= z_max - step * 0.25 && count < 400; z += step) {
            const ExPolygons here = object_solid_at(mo, z + step * 0.5);
            const ExPolygons out  = diff_ex(here, offset_ex(below, reach));
            for (const ExPolygon &ex : out) {
                const double a = ex.area() * SCALING_FACTOR * SCALING_FACTOR;
                if (a < min_a)
                    continue;
                const BoundingBox b = get_extents(ex);
                // the narrowest width: shrink until nothing is left (a bridge this short prints without support)
                double lo = 0., hi = unscale<double>(std::min(b.size().x(), b.size().y()));
                for (int it = 0; it < 12; ++it) {
                    const double mid = (lo + hi) / 2.;
                    if (offset_ex(ExPolygons{ex}, float(-scale_(mid / 2.))).empty())
                        hi = mid;
                    else
                        lo = mid;
                }
                // how much of its edge rests on the layer below: all around = a ceiling over a pocket or slot (bridges if narrow),
                // nothing = hanging over air, partly = a ledge out of a wall
                const ExPolygons ring    = diff_ex(offset_ex(ExPolygons{ex}, reach + float(scale_(0.6))), offset_ex(ExPolygons{ex}, reach + float(scale_(0.05))));
                double           ring_a  = 0., held_a = 0.;
                for (const ExPolygon &r : ring)
                    ring_a += r.area();
                for (const ExPolygon &r : intersection_ex(ring, below))
                    held_a += r.area();
                const double held = ring_a > 0. ? held_a / ring_a : 0.;
                const std::string kind = held > 0.85 ? "ceiling over a pocket or slot" : held < 0.05 ? "over nothing" : "ledge out of a wall";
                const json box = json::array({r2(unscale<double>(b.min.x()) - o.x()), r2(unscale<double>(b.min.y()) - o.y()),
                                              r2(unscale<double>(b.max.x()) - o.x()), r2(unscale<double>(b.max.y()) - o.y())});
                // the same area on the layer before (a slope): one entry over a range of heights
                bool merged = false;
                for (json &f : found) {
                    if (std::abs(f["z_mm"][1].get<double>() - r2(z - step)) > 1e-6 || f["kind"] != kind)
                        continue;
                    const json &fb = f["box_on_plate_mm"];
                    if (fb[0].get<double>() <= box[2].get<double>() + 0.5 && box[0].get<double>() <= fb[2].get<double>() + 0.5 &&
                        fb[1].get<double>() <= box[3].get<double>() + 0.5 && box[1].get<double>() <= fb[3].get<double>() + 0.5) {
                        f["z_mm"][1]          = r2(z);
                        f["area_mm2"]         = r2(std::max(f["area_mm2"].get<double>(), a));
                        f["narrowest_mm"]     = r2(std::max(f["narrowest_mm"].get<double>(), hi));
                        f["layers"]           = f["layers"].get<int>() + 1;
                        f["box_on_plate_mm"]  = json::array({std::min(fb[0].get<double>(), box[0].get<double>()), std::min(fb[1].get<double>(), box[1].get<double>()),
                                                             std::max(fb[2].get<double>(), box[2].get<double>()), std::max(fb[3].get<double>(), box[3].get<double>())});
                        merged = true;
                        break;
                    }
                }
                if (!merged) {
                    found.push_back({{"z_mm", json::array({r2(z), r2(z)})}, {"area_mm2", r2(a)}, {"narrowest_mm", r2(hi)}, {"layers", 1},
                                     {"box_on_plate_mm", box}, {"kind", kind}});
                    ++count;
                }
            }
            below = here;
        }
        return {{"object", mo->name}, {"step_mm", step}, {"angle_deg", angle}, {"regions", found},
                {"how_to_read", "z_mm [from, to]: one entry over several layers is a slope; narrowest_mm is the area's narrowest width (the "
                                "largest of its layers)"},
                {"note", "areas that stick out more than angle_deg past the layer below (negative parts subtracted). Narrow ceilings "
                         "(narrowest_mm under about 10) print as bridges; the rest needs supports, or a support_blocker part "
                         "where supports would only fill a sealed pocket"}};
    }, 180000);
}

// a support blocker over every sealed hole (negative part) of the objects that has none yet
json tool_pocket_blockers(const json &args)
{
    const double margin    = std::clamp(num(args, "margin_mm", 0.3), 0., 5.);
    const bool   sealed    = flag(args, "only_sealed", true);
    return on_gui([args, margin, sealed]() -> json {
        Plater          *p = plater();
        std::vector<int> idxs;
        if (args.contains("objects") && args["objects"].is_array())
            for (const json &o : args["objects"])
                idxs.push_back(find_object(json{{"object", o}}));
        else if (args.contains("object"))
            idxs.push_back(find_object(args));
        else if (args.contains("plate")) {
            const int pi = plate_arg(args);
            for (size_t i = 0; i < p->model().objects.size(); ++i)
                if (plate_of_instance(int(i), 0) == pi)
                    idxs.push_back(int(i));
        } else
            throw ToolError("give 'object', 'objects' or 'plate'");
        close_gizmo();
        Plater::TakeSnapshot snapshot(p, "Claude: support blockers in pockets");
        json out = json::array();
        int  total = 0;
        for (int idx : idxs) {
            ModelObject        *mo  = p->model().objects[idx];
            const BoundingBoxf3 obb = mo->instance_bounding_box(0);
            const Transform3d   inst = mo->instances.front()->get_matrix();
            std::vector<BoundingBoxf3> blockers;
            for (const ModelVolume *mv : mo->volumes)
                if (mv->is_support_blocker())
                    blockers.push_back(part_box(mo, mv));
            int added = 0, skipped = 0;
            std::vector<const ModelVolume *> negs;
            for (const ModelVolume *mv : mo->volumes)
                if (mv->is_negative_volume())
                    negs.push_back(mv);
            for (const ModelVolume *mv : negs) {
                const BoundingBoxf3 nb = part_box(mo, mv);
                // sealed: closed above and below by the object (a pocket under a skin), not a hole open to the plate or the top
                if (sealed && (nb.min.z() <= obb.min.z() + 0.05 || nb.max.z() >= obb.max.z() - 0.05)) {
                    ++skipped;
                    continue;
                }
                bool covered = false;
                for (const BoundingBoxf3 &bb : blockers)
                    if (bb.min.x() <= nb.center().x() && nb.center().x() <= bb.max.x() && bb.min.y() <= nb.center().y() &&
                        nb.center().y() <= bb.max.y() && bb.min.z() <= nb.max.z() && nb.min.z() <= bb.max.z())
                        covered = true;
                if (covered)
                    continue;
                // round holes get a cylinder, the others a box, a little bigger than the hole
                const Vec3d  s     = nb.size();
                const bool   round = std::abs(s.x() - s.y()) < 0.05 * std::max(s.x(), s.y());
                const double z0    = std::max(obb.min.z(), nb.min.z() - margin);
                const double h     = nb.max.z() + margin - z0;
                indexed_triangle_set its;
                if (round) {
                    its = extrude_outlines({ExPolygon(circle_polygon(nb.center().x(), nb.center().y(), s.x() / 2. + margin))}, z0, z0 + h);
                } else {
                    its = extrude_outlines({rounded_rect(s.x() + 2. * margin, s.y() + 2. * margin, 0., nb.center().x(), nb.center().y())}, z0, z0 + h);
                }
                TriangleMesh mesh(std::move(its));
                mesh.transform(inst.inverse(), true);
                ModelVolume *nv = mo->add_volume(std::move(mesh), ModelVolumeType::SUPPORT_BLOCKER);
                nv->name        = "Pocket blocker";
                blockers.push_back(part_box(mo, nv));
                ++added;
            }
            if (added > 0) {
                mo->invalidate_bounding_box();
                wxGetApp().obj_list()->add_volumes_to_object_in_list(size_t(idx));
                p->changed_object(idx);
            }
            total += added;
            json r = {{"object", mo->name}, {"blockers_added", added}, {"holes", int(negs.size())}};
            if (skipped > 0)
                r["open_holes_skipped"] = skipped;
            out.push_back(r);
        }
        if (total > 0)
            p->set_plater_dirty(true);
        return {{"objects", out}, {"blockers_added", total},
                {"note", "one support_blocker per sealed hole, a little bigger than the hole; slice to see the support grams drop"}};
    }, 120000);
}

// slices several plates one after another and gives one table
json tool_slice_plates(const json &args)
{
    std::vector<int> plates;
    const int        count = on_gui([]() -> json { return plater()->get_partplate_list().get_plate_count(); }).get<int>();
    if (args.contains("plates") && args["plates"].is_array()) {
        for (const json &p : args["plates"])
            if (p.is_number_integer() && p.get<int>() >= 0 && p.get<int>() < count)
                plates.push_back(p.get<int>());
    } else
        for (int i = 0; i < count; ++i)
            plates.push_back(i);
    if (plates.empty())
        throw ToolError("give 'plates', a list of plate numbers (or leave it out for all)");
    const auto start  = std::chrono::steady_clock::now();
    const int  budget = std::clamp(int(num(args, "max_seconds", 240)), 30, 600);
    json       rows   = json::array();
    std::vector<int> left;
    for (size_t k = 0; k < plates.size(); ++k) {
        const int p = plates[k];
        json      r;
        for (;;) {
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            if (elapsed > budget) {
                r = {{"state", "not sliced: out of time"}};
                break;
            }
            try {
                r = tool_slice(json{{"plate", p}, {"wait_seconds", 45}});
            } catch (const std::exception &e) {
                r = {{"error", e.what()}};
                break;
            }
            if (!r.contains("state"))
                break;
        }
        if (r.contains("state")) {
            for (size_t m = k; m < plates.size(); ++m)
                left.push_back(plates[m]);
            break;
        }
        json row = {{"plate", p}};
        for (const char *key : {"print_time", "support_print_time", "filament_g", "filament_breakdown_g", "error"})
            if (r.contains(key))
                row[key] = r[key];
        if (r.contains("warnings")) {
            json w = json::array();
            for (const json &x : r["warnings"])
                if (x.value("message", "").find("timelapse") == std::string::npos)
                    w.push_back(x.value("message", ""));
            if (!w.empty())
                row["warnings"] = w;
        }
        rows.push_back(row);
    }
    json j = {{"plates", rows}};
    if (!left.empty())
        j["not_sliced_yet"] = {{"plates", left}, {"what_to_do", "call slice_plates again with these plates"}};
    return j;
}

// the footprint an object prints (holes subtracted), from several heights
ExPolygons object_footprint(const ModelObject *mo)
{
    const BoundingBoxf3 bb = mo->instance_bounding_box(0);
    ExPolygons          all;
    const int           n  = 12;
    for (int k = 0; k < n; ++k) {
        const double z = bb.min.z() + (bb.size().z() * (k + 0.5)) / n;
        append(all, object_solid_at(mo, z));
    }
    append(all, object_solid_at(mo, bb.min.z() + 0.1));
    return union_ex(all);
}

// gaps between the objects of a plate and objects outside its printable area
json tool_check_plate(const json &args)
{
    const double min_gap = std::max(0., num(args, "min_gap_mm", 2.));
    return on_gui([args, min_gap]() -> json {
        Plater        *p     = plater();
        PartPlateList &plates = p->get_partplate_list();
        const int      pi     = plate_arg(args);
        const BoundingBoxf area = printable_area_world(pi);
        const Vec2d    o      = plate_origin(pi);
        struct Item { int idx; std::string name; ExPolygons fp; BoundingBox bb; };
        std::vector<Item> items;
        for (size_t i = 0; i < p->model().objects.size(); ++i)
            if (plate_of_instance(int(i), 0) == pi) {
                const ModelObject *mo = p->model().objects[i];
                ExPolygons fp = object_footprint(mo);
                items.push_back({int(i), mo->name, fp, get_extents(fp)});
            }
        json problems = json::array(), close = json::array();
        // outside the printable area
        const Polygon plate_rect({Point(scaled(area.min.x()), scaled(area.min.y())), Point(scaled(area.max.x()), scaled(area.min.y())),
                                  Point(scaled(area.max.x()), scaled(area.max.y())), Point(scaled(area.min.x()), scaled(area.max.y()))});
        for (const Item &it : items) {
            const ExPolygons outside = diff_ex(it.fp, ExPolygons{ExPolygon(plate_rect)});
            double a = 0.;
            for (const ExPolygon &ex : outside)
                a += ex.area() * SCALING_FACTOR * SCALING_FACTOR;
            if (a > 0.5)
                problems.push_back({{"object", it.name}, {"outside_printable_area_mm2", r2(a)}});
        }
        // gaps between neighbours (footprints at all heights, holes subtracted): an L-shaped piece can nest in another
        const float probe = float(scale_(min_gap));
        for (size_t a = 0; a < items.size(); ++a)
            for (size_t b = a + 1; b < items.size(); ++b) {
                BoundingBox ba = items[a].bb, bbx = items[b].bb;
                ba.offset(probe);
                if (!ba.overlap(bbx))
                    continue;
                const ExPolygons touching = intersection_ex(offset_ex(items[a].fp, probe), items[b].fp);
                if (touching.empty())
                    continue;
                const bool overlap = !intersection_ex(items[a].fp, items[b].fp).empty();
                // the gap: grow A until it reaches B
                double lo = 0., hi = min_gap;
                if (!overlap)
                    for (int k = 0; k < 10; ++k) {
                        const double mid = (lo + hi) / 2.;
                        if (intersection_ex(offset_ex(items[a].fp, float(scale_(mid))), items[b].fp).empty())
                            lo = mid;
                        else
                            hi = mid;
                    }
                const BoundingBox nb = get_extents(touching);
                json j = {{"objects", json::array({items[a].name, items[b].name})}, {"gap_mm", overlap ? 0. : r2(hi)},
                          {"where_on_plate_mm", json::array({r2(unscale<double>(nb.min.x()) - o.x()), r2(unscale<double>(nb.min.y()) - o.y()),
                                                             r2(unscale<double>(nb.max.x()) - o.x()), r2(unscale<double>(nb.max.y()) - o.y())})}};
                if (overlap)
                    j["overlap"] = true;
                (overlap ? problems : close).push_back(j);
            }
        return {{"plate", pi}, {"objects", items.size()}, {"problems", problems}, {"closer_than_min_gap", close}, {"min_gap_mm", min_gap},
                {"note", "footprints are what prints (holes subtracted) at 12 heights; after slicing, also read the slice warnings "
                         "(e.g. conflicts of G-code paths)"}};
    }, 180000);
}

// the printed area of an object at heights (holes subtracted): proves a piece is hollow where it should be
json tool_profile(const json &args)
{
    return on_gui([args]() -> json {
        Plater            *p  = plater();
        const int          oi = find_object(args);
        const ModelObject *mo = p->model().objects[oi];
        const BoundingBoxf3 bb = mo->instance_bounding_box(0);
        std::vector<double> zs;
        if (args.contains("heights_mm") && args["heights_mm"].is_array())
            for (const json &z : args["heights_mm"])
                zs.push_back(z.get<double>());
        else {
            const int n = std::clamp(int(num(args, "count", 12)), 2, 60);
            for (int k = 0; k < n; ++k)
                zs.push_back(bb.min.z() + bb.size().z() * (k + 0.5) / n);
        }
        json rows = json::array();
        for (double z : zs) {
            const ExPolygons s = object_solid_at(mo, z);
            double a = 0.;
            int    holes = 0;
            for (const ExPolygon &ex : s) {
                a += ex.area() * SCALING_FACTOR * SCALING_FACTOR;
                holes += int(ex.holes.size());
            }
            const BoundingBox b = get_extents(s);
            json r = {{"z_mm", r2(z)}, {"area_mm2", r2(a)}, {"islands", s.size()}, {"holes", holes}};
            if (!s.empty())
                r["size_mm"] = json::array({r2(unscale<double>(b.size().x())), r2(unscale<double>(b.size().y()))});
            rows.push_back(r);
        }
        return {{"object", mo->name}, {"profile", rows},
                {"note", "printed area at each height, negative parts subtracted, as the slicer cuts them"}};
    }, 120000);
}

json tool_list_fonts(const json &args)
{
    const std::vector<std::string> names = MiniMe::font_names(str(args, "query", ""), size_t(std::clamp(int(num(args, "limit", 60)), 1, 500)));
    return {{"fonts", names}, {"note", "use the name as 'font' for the text shape (add_part / create_object)"}};
}

json tool_plates(const json &args)
{
    const std::string action = lower(str(args, "action", "list"));
    // a plate deleted while MiniMe slices it leaves MiniMe "slicing" for ever (no more plates can be added): wait for the slice
    if (action == "add" || action == "delete")
        wait_while_slicing(args, true);
    return on_gui([args, action]() -> json {
        Plater        *p      = plater();
        PartPlateList &plates = p->get_partplate_list();
        auto list = [&]() {
            json out = json::array();
            for (int i = 0; i < plates.get_plate_count(); ++i) {
                json objs = json::array();
                for (size_t oi = 0; oi < p->model().objects.size(); ++oi)
                    if (plate_of_instance(int(oi), 0) == i)
                        objs.push_back({{"index", oi}, {"name", p->model().objects[oi]->name}});
                out.push_back({{"plate", i}, {"objects", objs}});
            }
            return json{{"plates", out}, {"current_plate", plates.get_curr_plate_index()}};
        };
        if (action == "list")
            return list();
        close_gizmo();
        if (action == "add") {
            if (!p->can_add_plate())
                throw ToolError("MiniMe cannot add another plate now (it is slicing, or has the most plates it can)");
            Plater::TakeSnapshot snapshot(p, "Claude: add plate");
            plates.create_plate();
            plates.update_plate_trans(plates.get_plate_count());
            json j = list();
            j["added_plate"] = plates.get_plate_count() - 1;
            return j;
        }
        if (action == "delete") {
            if (!args.contains("plate") || !args["plate"].is_number_integer())
                throw ToolError("give the 'plate' to delete");
            const int pi = plate_arg(args);
            if (plates.get_plate_count() < 2)
                throw ToolError("the only plate cannot be deleted");
            std::vector<int> on_it;
            for (size_t oi = 0; oi < p->model().objects.size(); ++oi)
                if (plate_of_instance(int(oi), 0) == pi)
                    on_it.push_back(int(oi));
            if (!on_it.empty() && !flag(args, "delete_objects", false))
                throw ToolError("plate " + std::to_string(pi) + " has " + std::to_string(on_it.size()) +
                                " object(s); move them away first, or give delete_objects=true to delete them with the plate");
            Plater::TakeSnapshot snapshot(p, "Claude: delete plate");
            // The preview draws the current plate's slice result, which dies with the plate: show the Prepare view and make
            // a plate that stays current first (deleting the plate shown in the preview crashed MiniMe).
            if (MainFrame *frame = wxGetApp().mainframe)
                frame->select_tab(size_t(MainFrame::tp3DEditor));
            p->select_plate(pi == 0 ? 1 : 0);
            json gone = json::array();
            std::vector<ItemForDelete> items;
            for (int oi : on_it) {
                gone.push_back(p->model().objects[oi]->name);
                items.emplace_back(itObject, oi, -1);
            }
            if (!items.empty())
                wxGetApp().obj_list()->delete_from_model_and_list(items);
            if (p->delete_plate(pi) < 0)
                throw ToolError("MiniMe did not delete the plate");
            p->set_plater_dirty(true);
            json j = list();
            j["deleted_plate"] = pi;
            if (!gone.empty())
                j["deleted_objects"] = gone;
            j["note"] = "the plates after it moved down one number";
            return j;
        }
        if (action == "prime_tower") {
            // moves a plate's prime tower: its front left corner on the plate, as dragging it does
            const int pi = plate_arg(args);
            if (!args.contains("corner_on_plate_mm") || !args["corner_on_plate_mm"].is_array() || args["corner_on_plate_mm"].size() != 2)
                throw ToolError("give 'corner_on_plate_mm' [x, y], the prime tower's front left corner on the plate");
            const double       x    = args["corner_on_plate_mm"][0].get<double>(), y = args["corner_on_plate_mm"][1].get<double>();
            DynamicConfig     &proj = wxGetApp().preset_bundle->project_config;
            ConfigOptionFloats *tx  = proj.option<ConfigOptionFloats>("wipe_tower_x", true);
            ConfigOptionFloats *ty  = proj.option<ConfigOptionFloats>("wipe_tower_y", true);
            Plater::TakeSnapshot snapshot(p, "Claude: move prime tower");
            const ConfigOptionFloat ox(x), oy(y);
            tx->set_at(&ox, pi, 0);
            ty->set_at(&oy, pi, 0);
            plates.get_plate(pi)->update_slice_result_valid_state(false);
            p->on_config_change(wxGetApp().preset_bundle->full_config());
            p->update();
            p->set_plater_dirty(true);
            return {{"plate", pi}, {"prime_tower_corner_on_plate_mm", json::array({r2(tx->get_at(pi)), r2(ty->get_at(pi))})},
                    {"note", "slice again; get_scene shows the box it takes after slicing"}};
        }
        throw ToolError("'action' is list, add, delete or prime_tower");
    });
}

// ------------------------------------------------------------------------------------------------ split, boolean

json tool_split_object(const json &args)
{
    const std::string to = lower(str(args, "to", "objects"));
    if (to != "objects" && to != "parts")
        throw ToolError("'to' is objects or parts");
    return on_gui([args, to]() -> json {
        Plater      *p       = plater();
        Model       &model   = p->model();
        const int    obj_idx = find_object(args);
        ModelObject *mo      = model.objects[obj_idx];
        ObjectList  *list    = wxGetApp().obj_list();
        close_gizmo();
        if (to == "parts") {
            int vi = 0;
            if (args.contains("part") && !args["part"].is_null())
                vi = find_part(mo, args);
            else if (mo->volumes.size() > 1)
                throw ToolError("the object has several parts; say which 'part' to split");
            ModelVolume *mv = mo->volumes[vi];
            if (!mv->is_model_part() || !mv->is_splittable())
                throw ToolError("that part is one piece (nothing separate to split off)");
            const size_t before = mo->volumes.size();
            list->select_items(std::vector<ObjectVolumeID>{{mo, mo->volumes.size() > 1 ? mv : nullptr}});
            list->split(true);
            if (mo->volumes.size() == before)
                throw ToolError("MiniMe did not split it (it may be one piece)");
            p->set_plater_dirty(true);
            return {{"object", mo->name}, {"parts", parts_json(obj_idx, mo, plate_of_instance(obj_idx, 0))},
                    {"note", "every separate piece is now its own part, in place; set_filament / delete / move_part them"}};
        }
        // to objects
        bool splittable = false;
        for (const ModelVolume *mv : mo->volumes)
            if (mv->is_model_part() && (mo->volumes.size() > 1 || mv->is_splittable()))
                splittable = true;
        if (!splittable)
            throw ToolError("the object is one piece: nothing separate to split off (use cut_object to cut it)");
        const std::string name = mo->name;
        std::set<size_t>  old;
        for (const ModelObject *o : model.objects)
            old.insert(o->id().id);
        list->select_items(std::vector<ObjectVolumeID>{{mo, nullptr}});
        p->split_object(mo, true);
        json made = json::array();
        int  n    = 0;
        for (size_t i = 0; i < model.objects.size(); ++i) {
            ModelObject *o = model.objects[i];
            if (old.count(o->id().id) != 0)
                continue;
            o->name = unique_object_name(name + " piece " + std::to_string(++n), o);
            list->sync_name_from_model(int(i), -1);
            made.push_back(object_summary(int(i)));
        }
        if (made.empty())
            throw ToolError("MiniMe did not split it (it may be one piece)");
        p->set_plater_dirty(true);
        return {{"split_into", made},
                {"note", "each piece is its own object, where it was; transform_object moves one to another plate ('plate' = the "
                         "plate count makes a new plate)"}};
    }, 120000);
}

// a part's mesh in object coordinates
TriangleMesh part_mesh(const ModelVolume *mv)
{
    TriangleMesh m = mv->mesh();
    m.transform(mv->get_matrix());
    return m;
}

// A = A op B, with CGAL, then MCUT if CGAL gives up. Both meshes must be closed solids: on open or broken meshes the boolean
// libraries crashed MiniMe, "succeeded" without cutting, or merged instead of subtracting.
TriangleMesh mesh_boolean_raw(const TriangleMesh &a, const TriangleMesh &b, const std::string &op);

TriangleMesh mesh_boolean(const TriangleMesh &a, const TriangleMesh &b, const std::string &op)
{
    auto check_closed = [](const TriangleMesh &m, const char *which) {
        const size_t open = its_num_open_edges(m.its);
        if (open > 0)
            throw ToolError(std::string(which) + " has " + std::to_string(open) +
                            " open edges: a boolean on it is unsafe (it can crash MiniMe or cut nothing). Run repair_object, then try "
                            "again; if it stays open, keep the negative part as it is (it cuts when slicing all the same)");
    };
    check_closed(a, "the part");
    check_closed(b, "the other part");
    if (op != "union" && !BoundingBoxf3(a.bounding_box()).intersects(b.bounding_box()))
        throw ToolError("the two parts do not touch: nothing to " + op + ", nothing changed");
    const double va = std::abs(its_volume(a.its)), vb = std::abs(its_volume(b.its));
    TriangleMesh r  = mesh_boolean_raw(a, b, op);
    // the result must make sense, or nothing changes
    const double vr   = std::abs(its_volume(r.its));
    const double tol  = 0.002 * std::max(va, 1.);
    const size_t open = its_num_open_edges(r.its);
    std::string  why;
    if (r.empty())
        why = "the result is empty";
    else if (op == "subtract" && vr > va + tol)
        why = "the result is bigger than the part (it merged instead of cutting)";
    else if (op == "subtract" && vr > va - tol && BoundingBoxf3(a.bounding_box()).intersects(b.bounding_box()))
        why = "nothing was cut although the parts overlap";
    else if (op == "union" && vr + tol < std::max(va, vb))
        why = "the result is smaller than one of the parts";
    else if (op == "intersect" && vr > std::min(va, vb) + tol)
        why = "the result is bigger than the overlap can be";
    else if (open > 0)
        why = "the result is not a closed solid (" + std::to_string(open) + " open edges)";
    if (!why.empty())
        throw ToolError("the boolean was refused, nothing changed: " + why + ". Keep the negative part as a cut-out (the slicer "
                        "cuts it all the same), or repair_object and try again");
    return r;
}

TriangleMesh mesh_boolean_raw(const TriangleMesh &a, const TriangleMesh &b, const std::string &op)
{
    try {
        TriangleMesh r = a;
        if (op == "union")
            MeshBoolean::cgal::plus(r, b);
        else if (op == "subtract")
            MeshBoolean::cgal::minus(r, b);
        else
            MeshBoolean::cgal::intersect(r, b);
        if (!r.empty() || op != "union")
            return r;
    } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(warning) << "MiniMe boolean: CGAL failed (" << e.what() << "), trying MCUT";
    }
    std::vector<TriangleMesh> out;
    MeshBoolean::mcut::make_boolean(a, b, out, op == "union" ? "UNION" : op == "subtract" ? "A_NOT_B" : "INTERSECTION");
    if (out.empty())
        throw ToolError("the boolean failed on these meshes (repair_object first, or check that they are closed solids)");
    TriangleMesh r = std::move(out.front());
    for (size_t i = 1; i < out.size(); ++i)
        r.merge(out[i]);
    return r;
}

// puts a new mesh (object coordinates) into a part, keeping its place in the list, its settings and as much paint as fits
void replace_part_mesh(ModelVolume *mv, TriangleMesh mesh)
{
    // into the part's own coordinates
    mesh.transform(mv->get_matrix().inverse(), true);
    its_merge_vertices(mesh.its, true);
    its_remove_degenerate_faces(mesh.its, true);
    its_compactify_vertices(mesh.its, true);
    mesh = TriangleMesh(std::move(mesh.its));
    if (!mv->set_mesh_keep_paint(std::move(mesh)))
        throw ToolError("MiniMe could not update the part");
    mv->calculate_convex_hull();
    mv->invalidate_convex_hull_2d();
    mv->set_new_unique_id();
}

json tool_boolean(const json &args)
{
    const std::string op = lower(str(args, "operation", ""));
    if (op != "union" && op != "subtract" && op != "intersect" && op != "bake_holes")
        throw ToolError("'operation' is union, subtract, intersect or bake_holes");
    return on_gui([args, op]() -> json {
        Plater      *p       = plater();
        const int    obj_idx = find_object(args);
        ModelObject *mo      = p->model().objects[obj_idx];
        close_gizmo();
        Plater::TakeSnapshot snapshot(p, "Claude: " + op + " in " + mo->name);
        json changed = json::array();
        std::vector<int> to_delete;
        if (op == "bake_holes") {
            // every negative part is cut out of the solid parts it touches, then removed
            std::vector<int> negs, solids;
            for (int vi = 0; vi < int(mo->volumes.size()); ++vi) {
                if (mo->volumes[vi]->is_negative_volume())
                    negs.push_back(vi);
                else if (mo->volumes[vi]->is_model_part())
                    solids.push_back(vi);
            }
            if (negs.empty())
                throw ToolError("the object has no negative parts to bake");
            for (int si : solids) {
                ModelVolume *mv  = mo->volumes[si];
                TriangleMesh m   = part_mesh(mv);
                bool         cut = false;
                for (int ni : negs) {
                    const TriangleMesh n = part_mesh(mo->volumes[ni]);
                    if (!m.bounding_box().intersects(n.bounding_box()))
                        continue;
                    m   = mesh_boolean(m, n, "subtract");
                    cut = true;
                }
                if (cut) {
                    if (m.empty())
                        throw ToolError("the holes would remove all of part '" + mv->name + "'");
                    replace_part_mesh(mv, std::move(m));
                    changed.push_back(mv->name);
                }
            }
            to_delete = negs;
        } else {
            if (!args.contains("part") || !args.contains("with_part"))
                throw ToolError("give 'part' (the one that changes) and 'with_part' (the one it is combined with, then removed)");
            const int ai = find_part(mo, args);
            const int bi = find_part(mo, args, "with_part");
            if (ai == bi)
                throw ToolError("'part' and 'with_part' must be two different parts");
            ModelVolume *a = mo->volumes[ai];
            if (!a->is_model_part())
                throw ToolError("'part' must be a solid part");
            TriangleMesh r = mesh_boolean(part_mesh(a), part_mesh(mo->volumes[bi]), op);
            if (r.empty())
                throw ToolError(op == "intersect" ? "the two parts do not overlap" : "nothing is left of the part");
            replace_part_mesh(a, std::move(r));
            changed.push_back(a->name);
            if (!flag(args, "keep_with_part", false))
                to_delete.push_back(bi);
        }
        // remove the used parts, highest index first
        std::sort(to_delete.rbegin(), to_delete.rend());
        json removed = json::array();
        for (int vi : to_delete) {
            removed.push_back(mo->volumes[vi]->name);
            wxGetApp().obj_list()->delete_from_model_and_list(itVolume, obj_idx, vi);
        }
        mo->invalidate_bounding_box();
        mo->ensure_on_bed(false);
        p->changed_object(obj_idx);
        wxGetApp().obj_list()->update_info_items(size_t(obj_idx));
        p->set_plater_dirty(true);
        return {{"changed_parts", changed}, {"removed_parts", removed}, {"object", mo->name},
                {"parts", parts_json(obj_idx, mo, plate_of_instance(obj_idx, 0))},
                {"note", "the result is a real mesh now (exports as STL with it); paint is kept where the surface stayed"}};
    }, 300000);
}

// ------------------------------------------------------------------------------------------------ picture -> colour parts

unsigned parse_hex_colour(const std::string &s)
{
    std::string h = s;
    if (!h.empty() && h[0] == '#')
        h = h.substr(1);
    if (h.size() < 6 || !std::all_of(h.begin(), h.begin() + 6, [](unsigned char c) { return std::isxdigit(c); }))
        throw ToolError("colours are #RRGGBB, not '" + s + "'");
    return unsigned(std::stoul(h.substr(0, 6), nullptr, 16));
}

std::string hex_colour(unsigned rgb)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "#%06X", rgb & 0xFFFFFF);
    return buf;
}

json tool_image_to_model(const json &args)
{
    const std::string style = lower(str(args, "style", "inlay"));
    const std::string face  = lower(str(args, "face", "top"));
    if (style != "inlay" && style != "raised" && style != "flat")
        throw ToolError("'style' is inlay, raised or flat");
    if (face != "top" && face != "bottom")
        throw ToolError("'face' is top or bottom");
    if (style == "raised" && face == "bottom")
        throw ToolError("raised colours can only be on the top face (the bottom lies on the plate); use style=inlay for the bottom");
    MiniMe::PictureOptions o;
    o.width_mm        = num(args, "width_mm", 0.);
    o.height_mm       = num(args, "height_mm", 0.);
    o.max_colours     = int(num(args, "colours", 4));
    o.drop_background = flag(args, "drop_background", false);
    o.min_detail_mm   = num(args, "min_detail_mm", 0.3);
    o.mirror          = face == "bottom";
    if (args.contains("drop_colours")) {
        if (!args["drop_colours"].is_array())
            throw ToolError("'drop_colours' is a list of #RRGGBB");
        for (const json &c : args["drop_colours"])
            o.drop_colours.push_back(parse_hex_colour(c.get<std::string>()));
    }
    const std::string path = str(args, "path", "");
    wait_while_slicing(args);
    std::string       note;
    std::vector<MiniMe::ColourArea> areas;
    try {
        areas = MiniMe::picture_colour_areas(path, o, note); // heavy: off the GUI thread
    } catch (const ToolError &) {
        throw;
    } catch (const std::exception &e) {
        throw ToolError(e.what());
    }
    return on_gui([args, style, face, areas, note, path]() mutable -> json {
        Plater *p = plater();
        // the project's filament colours
        std::vector<unsigned> fil_rgb;
        if (const auto *cols = wxGetApp().preset_bundle->project_config.option<ConfigOptionStrings>("filament_colour"))
            for (const std::string &c : cols->values) {
                unsigned v = 0x808080;
                try { v = parse_hex_colour(c); } catch (...) {}
                fil_rgb.push_back(v);
            }
        if (fil_rgb.empty())
            throw ToolError("the project has no filaments");
        // each colour area gets a filament: the one given (biggest area first), else the nearest filament colour
        std::vector<int> given;
        if (args.contains("filaments")) {
            if (!args["filaments"].is_array())
                throw ToolError("'filaments' is a list of filament numbers, biggest colour area first");
            for (const json &f : args["filaments"])
                given.push_back(check_filament(f.get<int>(), false));
        }
        auto distance = [](unsigned a, unsigned b) {
            const double dr = double(int((a >> 16) & 0xFF) - int((b >> 16) & 0xFF)), dg = double(int((a >> 8) & 0xFF) - int((b >> 8) & 0xFF)),
                         db = double(int(a & 0xFF) - int(b & 0xFF));
            return std::sqrt(dr * dr + dg * dg + db * db);
        };
        std::map<int, ExPolygons>  by_fil;
        std::map<int, std::string> colours_of;
        std::vector<int>           order;
        json                       mapping = json::array();
        for (size_t i = 0; i < areas.size(); ++i) {
            int f = i < given.size() ? given[i] : 0;
            if (f == 0) {
                double best = 1e9;
                for (size_t k = 0; k < fil_rgb.size(); ++k)
                    if (const double d = distance(areas[i].rgb, fil_rgb[k]); d < best) {
                        best = d;
                        f    = int(k) + 1;
                    }
            }
            append(by_fil[f], areas[i].shape);
            colours_of[f] += (colours_of[f].empty() ? "" : " + ") + hex_colour(areas[i].rgb);
            if (std::find(order.begin(), order.end(), f) == order.end())
                order.push_back(f);
            mapping.push_back({{"picture_colour", hex_colour(areas[i].rgb)}, {"area_mm2", r2(areas[i].area_mm2)}, {"filament", f},
                               {"filament_colour", hex_colour(fil_rgb[f - 1])}});
        }
        for (auto &[f, s] : by_fil)
            s = union_ex(s);
        const int base = args.contains("base_filament") ? check_filament(int(num(args, "base_filament", 1)), false) : order.front();
        const double thick = num(args, "thickness_mm", 2.);
        const double layer = num(args, "colour_mm", 0.6);
        if (thick <= 0. || layer <= 0. || (style == "inlay" && layer >= thick))
            throw ToolError("'thickness_mm' and 'colour_mm' must be above 0 (and for inlay colour_mm below thickness_mm)");

        close_gizmo();
        Plater::TakeSnapshot snapshot(p, "Claude: picture to model");
        const int   pi  = target_plate(args);
        ExPolygons  all;
        for (auto &[f, s] : by_fil)
            append(all, s);
        // the body: all colours together, with the hairline seams between them sealed (a closing keeps the outline)
        all = closing_ex(union_ex(all), float(scale_(0.05)));
        for (ExPolygon &ex : all)
            ex.holes.erase(std::remove_if(ex.holes.begin(), ex.holes.end(), [](const Polygon &h) { return std::abs(h.area()) < scale_(0.2) * scale_(0.2); }),
                           ex.holes.end());
        const BoundingBox ab  = get_extents(all);
        const Vec2d       at  = spot_on_plate(args, pi, unscale(ab.size()));
        const Point       mov = Point(scaled(at.x()), scaled(at.y())) - ab.center();
        auto placed = [&mov](ExPolygons s) {
            for (ExPolygon &ex : s)
                ex.translate(mov);
            return s;
        };
        std::vector<NewPart> parts;
        auto name_of = [&](int f) { return "filament " + std::to_string(f) + " (" + colours_of[f] + ")"; };
        if (style == "flat") {
            for (int f : order)
                parts.push_back({extrude_outlines(placed(by_fil[f]), 0., thick), name_of(f), f});
        } else if (style == "raised") {
            parts.push_back({extrude_outlines(placed(all), 0., thick), "body", base});
            for (int f : order)
                if (f != base)
                    parts.push_back({extrude_outlines(placed(by_fil[f]), thick, thick + layer), name_of(f), f});
        } else {
            // inlay: the colours fill the face's top (or bottom) colour_mm, the rest is the body in the base filament
            const double body0 = face == "top" ? 0. : layer, body1 = face == "top" ? thick - layer : thick;
            const double band0 = face == "top" ? thick - layer : 0., band1 = face == "top" ? thick : layer;
            parts.push_back({extrude_outlines(placed(all), body0, body1), "body", base});
            for (int f : order)
                parts.push_back({extrude_outlines(placed(by_fil[f]), band0, band1), name_of(f), f});
        }
        const std::string name = str(args, "name", boost::filesystem::path(path).stem().string());
        const int         idx  = add_new_object(name, std::move(parts));
        json j = object_summary(idx);
        j["style"]           = style;
        j["face"]            = face;
        j["colours"]         = mapping;
        j["picture"]         = note;
        j["parts"]           = parts_json(idx, p->model().objects[idx], plate_of_instance(idx, 0));
        j["note"] = std::string("one part per filament; slice + layers to count filament changes. ") +
                    (face == "bottom" ? "The face is printed face down, mirrored, so it reads right when the piece is turned over. " : "") +
                    "Colours that should be the same filament: give 'filaments'. Fewer changes: style=raised (one change per colour) "
                    "or colours=2.";
        return j;
    }, 180000);
}

json tool_repair(const json &args)
{
    return on_gui([args]() -> json {
        Plater      *p       = plater();
        const int    obj_idx = find_object(args);
        ModelObject *mo      = p->model().objects[obj_idx];
        close_gizmo();
        ObjectList *list = wxGetApp().obj_list();
        list->select_items(std::vector<ObjectVolumeID>{{mo, nullptr}});
        list->fix_through_netfabb();
        // the object may have been replaced
        mo = p->model().objects[std::min(obj_idx, int(p->model().objects.size()) - 1)];
        return {{"object", mo->name}, {"parts", parts_json(obj_idx, mo, plate_of_instance(obj_idx, 0))}};
    }, 300000);
}

// ---------------------------------------------------------------------------------------------------------------------
// tools

json get_scene_full();

// a short scene: one line per object (plate, box, part counts by type, holes without a support blocker, warnings), for
// checking big projects without reading every part
json tool_get_scene(const json &args)
{
    json j = on_gui([]() -> json { return get_scene_full(); });
    const bool summary = flag(args, "summary", false);
    std::set<std::string> want;
    if (args.contains("objects") && args["objects"].is_array())
        for (const json &o : args["objects"])
            want.insert(o.is_string() ? o.get<std::string>() : std::to_string(o.get<int>()));
    const int only_plate = args.contains("plate") && args["plate"].is_number_integer() ? args["plate"].get<int>() : -1;
    if (!summary && want.empty() && only_plate < 0)
        return j;
    json objs = json::array();
    for (const json &o : j["objects"]) {
        const int plate = o["instances"].empty() ? -1 : o["instances"][0].value("plate", -1);
        if (only_plate >= 0 && plate != only_plate)
            continue;
        if (!want.empty() && want.count(o.value("name", "")) == 0 && want.count(std::to_string(o.value("index", -1))) == 0)
            continue;
        if (!summary) {
            objs.push_back(o);
            continue;
        }
        std::map<std::string, int> types;
        int  errors = 0, negatives = 0, blocked = 0;
        json negs = json::array(), blocks = json::array();
        for (const json &pt : o["parts"]) {
            const std::string t = pt.value("type", "");
            ++types[t];
            if (pt.contains("mesh_errors"))
                ++errors;
            if (t == "negative")
                negs.push_back(pt["box_on_plate_mm"]);
            if (t == "support_blocker")
                blocks.push_back(pt["box_on_plate_mm"]);
        }
        // holes with no support blocker over them
        for (const json &n : negs) {
            ++negatives;
            for (const json &bl : blocks)
                if (bl["min"][0].get<double>() <= n["max"][0].get<double>() && n["min"][0].get<double>() <= bl["max"][0].get<double>() &&
                    bl["min"][1].get<double>() <= n["max"][1].get<double>() && n["min"][1].get<double>() <= bl["max"][1].get<double>() &&
                    bl["min"][2].get<double>() <= n["max"][2].get<double>() && n["min"][2].get<double>() <= bl["max"][2].get<double>()) {
                    ++blocked;
                    break;
                }
        }
        json s = {{"index", o["index"]}, {"name", o["name"]}, {"plate", plate}, {"filament", o["filament"]},
                  {"size_mm", o["instances"].empty() ? json() : o["instances"][0]["size_mm"]},
                  {"bbox_min_on_plate_mm", o["instances"].empty() ? json() : o["instances"][0]["bbox_min_on_plate_mm"]},
                  {"parts_by_type", types}};
        if (negatives > 0)
            s["holes_without_support_blocker"] = negatives - blocked;
        if (errors > 0)
            s["parts_with_mesh_errors"] = errors;
        if (o.contains("variable_layer_height"))
            s["variable_layer_height"] = true;
        if (o.contains("setting_overrides") && !o["setting_overrides"].empty())
            s["setting_overrides"] = o["setting_overrides"];
        objs.push_back(s);
    }
    j["objects"] = objs;
    if (summary)
        j["note"] = "summary: get_scene with 'objects' (and no summary) gives every part of those objects";
    return j;
}

json get_scene_full()
{
    {
        Plater             *p      = plater();
        Model              &model  = p->model();
        PartPlateList      &plates = p->get_partplate_list();
        PresetBundle       *pb     = wxGetApp().preset_bundle;
        const DynamicPrintConfig full = pb->full_config();

        json j;
        j["current_plate"] = plates.get_curr_plate_index();
        j["view"]          = p->is_preview_shown() ? "preview" : "3d";
        j["printer"]       = pb->printers.get_edited_preset().name;
        j["process"]       = pb->prints.get_edited_preset().name + (pb->prints.get_edited_preset().is_dirty ? " (modified, not saved)" : "");
        j["filaments"]     = filaments_json();
        if (const auto *area = full.option<ConfigOptionPoints>("printable_area"); area != nullptr && !area->values.empty()) {
            BoundingBoxf bb;
            for (const Vec2d &pt : area->values)
                bb.merge(pt);
            j["plate_size_mm"] = xy(bb.size());
            // most printers' beds start at the plate's front left corner; some (deltas, Flashforge...) have the origin in the middle
            j["printable_area_on_plate_mm"] = {{"min", xy(bb.min)}, {"max", xy(bb.max)}, {"center", xy(bb.center())}};
        }
        if (full.has("printable_height"))
            j["printable_height_mm"] = full.opt_float("printable_height");
        json settings;
        for (const char *key : {"layer_height", "enable_support", "support_type", "support_style", "support_threshold_angle", "support_on_build_plate_only",
                                "tree_support_branch_diameter", "wall_loops", "sparse_infill_density", "sparse_infill_pattern", "brim_type", "print_sequence",
                                "top_shell_layers", "bottom_shell_layers", "interior_filament", "interior_skin_layers", "enable_prime_tower"})
            if (full.has(key))
                settings[key] = full.opt_serialize(key);
        j["key_process_settings"] = settings;

        json jplates = json::array();
        for (int i = 0; i < plates.get_plate_count(); ++i) {
            PartPlate *plate = plates.get_plate(i);
            json       jp;
            jp["index"]     = i;
            jp["origin_mm"] = xy(plate_origin(i));
            jp["sliced"]    = plate->is_slice_result_valid();
            json zones;
            const char *names[2] = {"no_supports", "supports_only_here"};
            for (int z = 0; z < 2; ++z) {
                const ExPolygons areas = zone_areas(plate->config()->option<ConfigOptionPointsGroups>(ZONE_KEYS[z]));
                if (!areas.empty())
                    zones[names[z]] = {{"areas", areas.size()}, {"total_mm2", r2(area_mm2(areas))}, {"bbox", [&] {
                                           const BoundingBox bb = get_extents(areas);
                                           return json::array({r2(unscale<double>(bb.min.x())), r2(unscale<double>(bb.min.y())),
                                                               r2(unscale<double>(bb.max.x())), r2(unscale<double>(bb.max.y()))});
                                       }()}};
            }
            jp["support_zones"] = zones.is_null() ? json::object() : zones;
            json objs = json::array();
            for (const auto &oi : plate->get_obj_and_inst_set())
                objs.push_back(json::array({oi.first, oi.second}));
            jp["object_instances"] = objs;
            // the prime tower: where it is set (its front left corner) and, after slicing, the box it really takes
            {
                const DynamicPrintConfig full = wxGetApp().preset_bundle->full_config();
                const DynamicPrintConfig &proj = wxGetApp().preset_bundle->project_config;
                if (full.has("enable_prime_tower") && full.opt_bool("enable_prime_tower")) {
                    json pt;
                    const auto *tx = proj.option<ConfigOptionFloats>("wipe_tower_x");
                    const auto *ty = proj.option<ConfigOptionFloats>("wipe_tower_y");
                    if (tx != nullptr && ty != nullptr && !tx->values.empty() && !ty->values.empty())
                        pt["corner_on_plate_mm"] = json::array({r2(tx->get_at(i)), r2(ty->get_at(i))});
                    if (full.has("prime_tower_width"))
                        pt["width_mm"] = r2(full.opt_float("prime_tower_width"));
                    if (Print *print = plate->fff_print(); print != nullptr && plate->is_slice_result_valid() && print->has_wipe_tower() &&
                                                           print->is_step_done(psWipeTower)) {
                        // the print's box is around the tower's corner (brim and rotation included)
                        const BoundingBoxf bb = print->get_wipe_tower_bbx();
                        if (bb.defined && tx != nullptr && ty != nullptr && !tx->values.empty() && !ty->values.empty()) {
                            const double cx = tx->get_at(i), cy = ty->get_at(i);
                            pt["box_on_plate_mm_after_slice"] = json::array({r2(cx + bb.min.x()), r2(cy + bb.min.y()), r2(cx + bb.max.x()), r2(cy + bb.max.y())});
                        }
                    }
                    pt["note"] = "printed only when the plate uses 2 or more filaments; plates prime_tower moves it";
                    jp["prime_tower"] = pt;
                }
            }
            // filament changes and other custom G-code at layer heights on this plate
            if (auto it = p->model().plates_custom_gcodes.find(i); it != p->model().plates_custom_gcodes.end() && !it->second.gcodes.empty()) {
                json cg = json::array();
                for (const CustomGCode::Item &item : it->second.gcodes)
                    cg.push_back({{"z_mm", r2(item.print_z)}, {"type", int(item.type)}, {"filament", item.extruder}});
                jp["custom_gcodes_at_heights"] = cg;
            }
            jplates.push_back(jp);
        }
        j["plates"] = jplates;

        json jobjs = json::array();
        for (size_t oi = 0; oi < model.objects.size(); ++oi) {
            const ModelObject *mo = model.objects[oi];
            json               jo;
            jo["index"] = oi;
            jo["name"]  = mo->name;
            json insts  = json::array();
            for (size_t ii = 0; ii < mo->instances.size(); ++ii) {
                const ModelInstance *inst = mo->instances[ii];
                const BoundingBoxf3  bb   = mo->instance_bounding_box(ii);
                const int            pi   = plate_of_instance(int(oi), int(ii));
                const Vec2d          o    = plate_origin(pi);
                json                 ji;
                ji["index"]                = ii;
                ji["plate"]                = pi;
                ji["center_on_plate_mm"]   = xy(Vec2d(bb.center().x() - o.x(), bb.center().y() - o.y()));
                ji["bbox_min_on_plate_mm"] = xyz(Vec3d(bb.min.x() - o.x(), bb.min.y() - o.y(), bb.min.z()));
                ji["bbox_max_on_plate_mm"] = xyz(Vec3d(bb.max.x() - o.x(), bb.max.y() - o.y(), bb.max.z()));
                ji["size_mm"]              = xyz(bb.size());
                const Vec3d rot            = inst->get_rotation() * (180. / M_PI);
                ji["rotation_deg"]         = xyz(rot);
                ji["scale"]                = xyz(inst->get_scaling_factor());
                ji["printable"]            = inst->printable;
                insts.push_back(ji);
            }
            jo["instances"] = insts;
            jo["filament"]  = object_filament(mo);
            size_t tris     = 0;
            bool   enf = false, blk = false, land = false, color = false;
            for (const ModelVolume *mv : mo->volumes) {
                const char *type = mv->is_model_part() ? "part" :
                                   mv->is_negative_volume() ? "negative" :
                                   mv->is_modifier() ? "modifier" :
                                   mv->is_support_enforcer() ? "support_enforcer" :
                                   mv->is_support_blocker() ? "support_blocker" : "other";
                (void) type;
                tris += mv->mesh().its.indices.size();
                if (mv->is_model_part() && !mv->supported_facets.empty()) {
                    enf  = enf || mv->supported_facets.has_facets(*mv, EnforcerBlockerType(1));
                    blk  = blk || mv->supported_facets.has_facets(*mv, EnforcerBlockerType(2));
                    land = land || mv->supported_facets.has_facets(*mv, SUPPORT_LANDING_STATE);
                }
                color = color || !mv->mmu_segmentation_facets.empty();
            }
            jo["parts"]     = parts_json(int(oi), mo, plate_of_instance(int(oi), 0));
            jo["triangles"] = tris;
            if (!mo->layer_config_ranges.empty()) {
                json ranges = json::array();
                for (const auto &[range, cfg] : mo->layer_config_ranges) {
                    json jr = {{"z_mm", json::array({r2(range.first), r2(range.second)})}};
                    for (const std::string &key : cfg.keys())
                        jr[key == "extruder" ? "filament" : key] = cfg.opt_serialize(key);
                    ranges.push_back(jr);
                }
                jo["height_ranges"] = ranges;
            }
            jo["paint"]     = {{"support_enforce", enf}, {"support_block", blk}, {"supports_stand_here", land}, {"color", color}};
            json overrides  = json::object();
            for (const std::string &key : mo->config.keys())
                overrides[key] = mo->config.opt_serialize(key);
            jo["setting_overrides"] = overrides;
            if (!mo->layer_height_profile.empty())
                jo["variable_layer_height"] = "yes - it overrides layer_height and height ranges; variable_layer_height reset clears it";
            jobjs.push_back(jo);
        }
        j["objects"] = jobjs;
        if (const json dup = duplicate_part_ids(); !dup.empty())
            j["integrity_warning"] = {{"objects_with_parts_sharing_an_id", dup},
                                      {"what_to_do", "these objects can crash MiniMe when sliced: ask the user to save the project and open it "
                                                     "again (loading gives every part its own id)"}};
        j["coordinates"] = "mm; x/y on a plate are measured from that plate's origin (its front left corner on most printers; "
                           "printable_area_on_plate_mm says where the printable area is), z is the height above the plate";
        j["how_filaments_work"] = "A part prints with its own filament (or the object's) where it is not painted; painted triangles print "
                                  "with the painted filament through the paint depth; an object's inside_filament (interior_filament setting) "
                                  "overrides both deeper than interior_skin_layers below top / above bottom surfaces. Where solid parts "
                                  "overlap, the later part (higher index) wins; with enable_order_independent_overlap_carving on, the part "
                                  "with the smaller box wins. Negative parts always cut. Use the layers tool after slicing to see which "
                                  "filaments each layer really prints.";
        return j;
    }
}

// the 3D view (or the sliced preview) as a PNG image
json tool_render_view(const json &args)
{
    const std::string view   = lower(str(args, "view", "iso"));
    const std::string screen = lower(str(args, "screen", "keep"));
    const std::string fit    = lower(str(args, "fit", "plate"));
    const int         max_w  = std::clamp(int(num(args, "max_width", 1280)), 256, 2560);
    static const std::vector<std::string> views{"iso", "top", "bottom", "front", "rear", "left", "right", "keep"};
    if (std::find(views.begin(), views.end(), view) == views.end())
        throw ToolError("view must be one of iso, top, bottom, front, rear, left, right, keep");

    on_gui([=]() -> json {
        Plater *p = plater();
        // the 3D tab must be on screen (MiniMe may be showing Home or another tab)
        if (MainFrame *frame = wxGetApp().mainframe)
            frame->select_tab(size_t(screen == "preview" || (screen == "keep" && p->is_preview_shown()) ? MainFrame::tpPreview : MainFrame::tp3DEditor));
        if (screen == "preview")
            p->select_view_3D("Preview");
        else if (screen == "3d")
            p->select_view_3D("3D");
        GLCanvas3D *canvas = p->get_current_canvas3D();
        if (canvas == nullptr)
            throw ToolError("no 3D view");
        if (view != "keep")
            p->select_view(view);
        if (args.contains("zoom_box_on_plate_mm") && args["zoom_box_on_plate_mm"].is_array() && args["zoom_box_on_plate_mm"].size() == 4) {
            // a close look at one area: [x_min, y_min, x_max, y_max] on the current plate, over the objects' height
            const json  &b = args["zoom_box_on_plate_mm"];
            const Vec2d  o = plate_origin(p->get_partplate_list().get_curr_plate_index());
            double       top = 1.;
            for (const ModelObject *mo : p->model().objects)
                top = std::max(top, mo->instance_bounding_box(0).max.z());
            p->get_camera().zoom_to_box(BoundingBoxf3(Vec3d(o.x() + b[0].get<double>(), o.y() + b[1].get<double>(), 0.),
                                                      Vec3d(o.x() + b[2].get<double>(), o.y() + b[3].get<double>(), top)));
        } else if (fit == "plate")
            canvas->zoom_to_plate(-1);
        else if (fit == "objects") {
            if (p->is_preview_shown())
                canvas->zoom_to_gcode();
            else
                canvas->zoom_to_volumes();
        }
        canvas->set_as_dirty();
        return {};
    });
    // let the view settle (the preview loads its toolpaths)
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    struct Frame
    {
        int                  w{0}, h{0};
        std::vector<uint8_t> rgba;
    };
    auto promise = std::make_shared<std::promise<Frame>>();
    auto frame_f = promise->get_future();
    const bool clean = !flag(args, "show_popups", false);
    on_gui([promise, clean]() -> json {
        GLCanvas3D *canvas = plater()->get_current_canvas3D();
        if (canvas == nullptr)
            throw ToolError("no 3D view");
        canvas->grab_next_frame([promise](int w, int h, std::vector<uint8_t> &&rgba) {
            try {
                promise->set_value(Frame{w, h, std::move(rgba)});
            } catch (...) {
            }
        }, clean);
        canvas->set_as_dirty();
        canvas->render();
        return {};
    });
    if (frame_f.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        on_gui([]() -> json {
            if (GLCanvas3D *canvas = plater()->get_current_canvas3D())
                canvas->grab_next_frame(nullptr);
            return {};
        });
        throw ToolError("MiniMe did not draw the view (is its window minimized or hidden?)");
    }
    Frame frame = frame_f.get();

    // shrink to max_width (box filter), flip to top-down, drop alpha
    const int f  = std::max(1, (frame.w + max_w - 1) / max_w);
    const int ow = frame.w / f, oh = frame.h / f;
    std::vector<uint8_t> rgb(size_t(ow) * size_t(oh) * 3);
    for (int y = 0; y < oh; ++y)
        for (int x = 0; x < ow; ++x)
            for (int c = 0; c < 3; ++c) {
                int sum = 0;
                for (int dy = 0; dy < f; ++dy)
                    for (int dx = 0; dx < f; ++dx)
                        sum += frame.rgba[(size_t(y * f + dy) * frame.w + size_t(x * f + dx)) * 4 + c];
                rgb[(size_t(oh - 1 - y) * ow + x) * 3 + c] = uint8_t(sum / (f * f));
            }
    const boost::filesystem::path path = boost::filesystem::path(data_dir()) / "log" / "claude_view.png";
    if (!png::write_rgb_to_file(path.string(), size_t(ow), size_t(oh), rgb))
        throw ToolError("could not write the image");
    boost::nowide::ifstream in(path.string(), std::ios::binary);
    std::string             bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    const json state = on_gui([]() -> json {
        Plater *p = plater();
        return {{"screen", p->is_preview_shown() ? "preview" : "3d"},
                {"sliced", p->get_partplate_list().get_curr_plate()->is_slice_result_valid()}};
    });
    std::string note = "MiniMe " + state["screen"].get<std::string>() + " view, camera '" + view + "', " + std::to_string(ow) + "x" + std::to_string(oh) + " px" +
                       (clean ? ", without MiniMe's notification popups (show_popups=true shows them)." : ".");
    if (state["screen"] == "preview" && !state["sliced"].get<bool>())
        note += " The plate is not sliced, so the preview shows no toolpaths: call slice first.";
    return {{"content", json::array({{{"type", "image"}, {"data", base64(bytes)}, {"mimeType", "image/png"}}, {{"type", "text"}, {"text", note}}})}};
}

json support_report_json()
{
    json report = json::object();
    for (const auto &[name, text] : support_report_get())
        report[name] = text;
    return report;
}

json tool_slice(const json &args)
{
    // a chat tool call is cut off after about a minute: wait at most this long, then report how far it got. Calling slice
    // again for the same plate keeps waiting; it does not start the slice over.
    const int wait_s = std::clamp(int(num(args, "wait_seconds", num(args, "timeout_seconds", 45))), 5, 45);
    const json begin = on_gui([args]() -> json {
        Plater        *p    = plater();
        PartPlateList &pl   = p->get_partplate_list();
        const int      idx  = plate_arg(args);
        const bool     busy = p->is_background_process_slicing();
        if (busy && idx != pl.get_curr_plate_index())
            throw ToolError("MiniMe is slicing plate " + std::to_string(pl.get_curr_plate_index()) +
                            " now: call slice for that plate to wait for it, then slice this one");
        if (idx != pl.get_curr_plate_index())
            p->select_plate(idx);
        if (pl.get_curr_plate()->get_obj_and_inst_set().empty())
            throw ToolError("the plate is empty");
        if (!busy) {
            close_gizmo();
            wxPostEvent(p, SimpleEvent(EVT_GLTOOLBAR_SLICE_PLATE));
        }
        return {{"continuing", busy}, {"plate", idx}};
    });

    const auto start = std::chrono::steady_clock::now();
    bool       seen_busy = begin["continuing"].get<bool>();
    int        retries   = 0;
    double     idle_since = -1.; // MiniMe looks idle for a moment between slicing and making the G-code
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const json st = on_gui([]() -> json {
            Plater *p = plater();
            return {{"slicing", p->is_background_process_slicing()},
                    {"scheduled", p->is_background_process_update_scheduled()},
                    {"valid", p->get_partplate_list().get_curr_plate()->is_slice_result_valid()}};
        });
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const bool   busy    = st["slicing"].get<bool>() || st["scheduled"].get<bool>();
        seen_busy            = seen_busy || busy;
        // a result that is still marked valid just after the request may be the old one: wait until MiniMe has picked the
        // request up (it gets busy), or long enough to be sure there was nothing to do
        if (st["valid"].get<bool>() && !busy && (seen_busy || elapsed > 3.))
            break;
        if (busy || st["valid"].get<bool>())
            idle_since = -1.;
        else if (idle_since < 0.)
            idle_since = elapsed;
        // an update still queued from earlier changes can mark the fresh result outdated right after it is made, and MiniMe
        // does not slice again by itself: ask again
        if (idle_since >= 0. && elapsed - idle_since > 1.5 && retries < 3) {
            ++retries;
            idle_since = -1.;
            on_gui([]() -> json {
                wxPostEvent(plater(), SimpleEvent(EVT_GLTOOLBAR_SLICE_PLATE));
                return {};
            });
            continue;
        }
        if (idle_since >= 0. && elapsed - idle_since > 5. && (seen_busy || elapsed > 8.))
        {
            const std::string why = ClaudeBridge::last_slicing_error();
            throw ToolError(why.empty() ? std::string("slicing stopped without a result - MiniMe shows the reason in its notifications "
                                                      "(render_view can show it)") :
                                          "slicing stopped: " + why);
        }
        if (elapsed > wait_s) {
            // still slicing: say how far it got, the caller asks again
            return on_gui([elapsed]() -> json {
                PartPlateList &pl    = plater()->get_partplate_list();
                PartPlate     *plate = pl.get_curr_plate();
                return {{"state", "still slicing"},
                        {"plate", pl.get_curr_plate_index()},
                        {"percent", int(plate->get_slicing_percent())},
                        {"step", plate->get_slicing_stage()},
                        {"waited_seconds", int(elapsed)},
                        {"note", "MiniMe goes on slicing. Call slice again for this plate to keep waiting (it continues, it does "
                                 "not start over); there is no need for sleep commands. Heavy meshes slice faster after "
                                 "simplify."}};
            });
        }
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    return on_gui([seconds]() -> json {
        Plater    *p     = plater();
        PartPlate *plate = p->get_partplate_list().get_curr_plate();
        json       j;
        j["plate"]          = p->get_partplate_list().get_curr_plate_index();
        j["slice_seconds"]  = r2(seconds);
        if (GCodeProcessorResult *res = plate->get_slice_result()) {
            const auto &mode = res->print_statistics.modes[0];
            j["print_time"]  = format_time(mode.time);
            double support_s = 0.;
            for (const auto &rt : mode.roles_times)
                if (rt.first == erSupportMaterial || rt.first == erSupportMaterialInterface || rt.first == erSupportTransition)
                    support_s += rt.second;
            j["support_print_time"] = format_time(support_s);
            json warnings = json::array();
            for (const auto &w : res->warnings)
                warnings.push_back({{"level", w.level == 2 ? "error" : w.level == 1 ? "warning" : "tip"}, {"message", w.msg}, {"code", w.error_code}});
            j["warnings"] = warnings;
            // grams per kind of use, as the preview's filament table shows them
            const auto &st    = res->print_statistics;
            auto        grams = [res](const std::map<size_t, double> &m) {
                double g = 0.;
                for (const auto &[id, v] : m)
                    g += v * (id < res->filament_densities.size() && res->filament_densities[id] > 0.f ? res->filament_densities[id] : 1.24) / 1000.;
                return r2(g);
            };
            j["filament_breakdown_g"] = {{"model", grams(st.model_volumes_per_extruder)}, {"support", grams(st.support_volumes_per_extruder)},
                                         {"flushed_at_filament_changes", grams(st.flush_per_filament)},
                                         {"prime_tower", grams(st.wipe_tower_volumes_per_extruder)},
                                         {"purge_start_and_other", grams(st.purge_volumes_per_extruder)}};
        }
        if (Print *print = plate->fff_print()) {
            const PrintStatistics &ps = print->print_statistics();
            j["filament_g"]           = r2(ps.total_weight);
            j["filament_m"]           = r2(ps.total_used_filament / 1000.);
            json layers               = json::object();
            for (const PrintObject *po : print->objects())
                layers[po->model_object()->name] = po->layer_count();
            j["layers_per_object"] = layers;
        }
        j["support_report"] = support_report_json();
        return j;
    });
}

json tool_support_report(const json &)
{
    return {{"support_report", support_report_json()},
            {"note", "one line per object from its last organic tree support generation; objects without tree supports are not listed"}};
}

json tool_find_settings(const json &args)
{
    const std::string query = lower(str(args, "query", ""));
    if (query.empty())
        throw ToolError("give a word to look for, e.g. 'support', 'brim', 'infill'");
    const int limit = std::clamp(int(num(args, "limit", 40)), 1, 200);
    return on_gui([query, limit]() -> json {
        PresetBundle            *pb    = wxGetApp().preset_bundle;
        const DynamicPrintConfig &proc  = pb->prints.get_edited_preset().config;
        const DynamicPrintConfig  full  = pb->full_config();
        json                      out   = json::array();
        for (const auto &[key, def] : print_config_def.options) {
            if (!full.has(key))
                continue;
            const std::string text = lower(key + " " + def.label + " " + def.full_label + " " + def.category);
            if (text.find(query) == std::string::npos)
                continue;
            out.push_back({{"key", key}, {"label", def.label}, {"category", def.category}, {"value", full.opt_serialize(key)},
                           {"changeable", proc.has(key) ? "yes (process setting)" : "no (printer or filament setting)"}});
            if (int(out.size()) >= limit)
                break;
        }
        return json{{"settings", out}};
    });
}

json tool_get_settings(const json &args)
{
    if (!args.contains("keys") || !args["keys"].is_array() || args["keys"].empty())
        throw ToolError("give 'keys', a list of setting keys (find_settings finds them)");
    return on_gui([args]() -> json {
        PresetBundle            *pb   = wxGetApp().preset_bundle;
        const DynamicPrintConfig full = pb->full_config();
        const ModelObject       *mo   = nullptr;
        if (args.contains("object") && !args["object"].is_null())
            mo = plater()->model().objects[find_object(args)];
        json out = json::object();
        for (const json &k : args["keys"]) {
            const std::string     key = k.is_string() ? k.get<std::string>() : "";
            const ConfigOptionDef *def = print_config_def.get(key);
            if (def == nullptr || !full.has(key)) {
                out[key] = {{"error", "unknown setting"}};
                continue;
            }
            json e;
            e["label"]   = def->label;
            e["tooltip"] = def->tooltip;
            e["value"]   = full.opt_serialize(key);
            e["source"]  = pb->prints.get_edited_preset().config.has(key) ? "process" : "printer or filament";
            if (mo != nullptr && mo->config.has(key)) {
                e["value"]  = mo->config.opt_serialize(key);
                e["source"] = "object override";
            }
            if (!def->enum_values.empty())
                e["choices"] = def->enum_values;
            if (def->min > -FLT_MAX && def->min < FLT_MAX)
                e["min"] = def->min;
            if (def->max > -FLT_MAX && def->max < FLT_MAX)
                e["max"] = def->max;
            if (!def->sidetext.empty())
                e["unit"] = def->sidetext;
            out[key] = e;
        }
        return json{{"settings", out}};
    });
}

json tool_set_settings(const json &args)
{
    if (!args.contains("values") || !args["values"].is_object() || args["values"].empty())
        throw ToolError("give 'values', e.g. {\"enable_support\": true, \"support_type\": \"tree(auto)\"}");
    return on_gui([args]() -> json {
        Plater                  *p    = plater();
        PresetBundle            *pb   = wxGetApp().preset_bundle;
        const DynamicPrintConfig &proc = pb->prints.get_edited_preset().config;
        const bool               for_object = args.contains("object") && !args["object"].is_null();
        // check every value first: nothing changes when one is wrong
        DynamicPrintConfig       changes;
        ConfigSubstitutionContext ctx(ForwardCompatibilitySubstitutionRule::Disable);
        json                     before = json::object();
        for (const auto &[key, value] : args["values"].items()) {
            if (print_config_def.get(key) == nullptr)
                throw ToolError("unknown setting '" + key + "' (find_settings finds the right key)");
            if (!proc.has(key))
                throw ToolError(key == "extruder" ? std::string("the filament of an object or part is set with the set_filament tool") :
                                                    "'" + key + "' is a printer or filament setting; only process settings can be changed here");
            try {
                changes.set_deserialize(key, value_text(value), ctx);
            } catch (const std::exception &e) {
                std::string choices;
                for (const std::string &c : print_config_def.get(key)->enum_values)
                    choices += (choices.empty() ? "; choices: " : ", ") + c;
                throw ToolError("bad value for '" + key + "': " + e.what() + choices);
            }
        }
        json result;
        if (for_object) {
            const int    obj_idx = find_object(args);
            ModelObject *mo      = p->model().objects[obj_idx];
            close_gizmo();
            Plater::TakeSnapshot snapshot(p, "Claude: settings of " + mo->name);
            for (const std::string &key : changes.keys()) {
                before[key] = mo->config.has(key) ? mo->config.opt_serialize(key) : proc.opt_serialize(key) + " (from the process)";
                mo->config.set_key_value(key, changes.option(key)->clone());
            }
            wxGetApp().obj_list()->object_config_options_changed(ObjectVolumeID{mo, nullptr});
            if (wxDataViewItem item = wxGetApp().obj_list()->GetModel()->GetItemById(obj_idx); item.IsOk())
                wxGetApp().obj_list()->add_settings_item(item, &mo->config.get());
            p->changed_object(obj_idx);
            p->set_plater_dirty(true);
            result["changed"] = "object '" + mo->name + "' (undo with undo)";
        } else {
            DynamicPrintConfig cfg = proc;
            for (const std::string &key : changes.keys()) {
                before[key] = proc.opt_serialize(key);
                cfg.set_key_value(key, changes.option(key)->clone());
            }
            Tab *tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
            if (tab == nullptr)
                throw ToolError("the process settings are not available");
            tab->load_config(cfg);
            result["changed"] = "the process preset '" + pb->prints.get_edited_preset().name + "' (not saved; set the old values back to revert)";
        }
        result["old_values"] = before;
        json now             = json::object();
        const DynamicPrintConfig full = pb->full_config();
        for (const std::string &key : changes.keys())
            now[key] = for_object ? p->model().objects[find_object(args)]->config.opt_serialize(key) : full.opt_serialize(key);
        result["new_values"] = now;
        return result;
    });
}

json tool_transform_object(const json &args)
{
    wait_while_slicing(args);
    return on_gui([args]() -> json {
        Plater      *p       = plater();
        const int    obj_idx = find_object(args);
        ModelObject *mo      = p->model().objects[obj_idx];
        const int    inst_idx = int(num(args, "instance", 0));
        if (inst_idx < 0 || inst_idx >= int(mo->instances.size()))
            throw ToolError("the object has " + std::to_string(mo->instances.size()) + " instance(s)");
        ModelInstance *inst = mo->instances[inst_idx];
        close_gizmo();
        Plater::TakeSnapshot snapshot(p, "Claude: move " + mo->name);

        if (args.contains("rotation_deg") && args["rotation_deg"].is_array() && args["rotation_deg"].size() == 3) {
            const json &r = args["rotation_deg"];
            inst->set_rotation(Vec3d(r[0].get<double>(), r[1].get<double>(), r[2].get<double>()) * (M_PI / 180.));
        }
        if (args.contains("rotate_z_by_deg")) {
            Vec3d rot = inst->get_rotation();
            rot.z() += num(args, "rotate_z_by_deg", 0) * (M_PI / 180.);
            inst->set_rotation(rot);
        }
        if (args.contains("scale")) {
            const json &s = args["scale"];
            if (s.is_number())
                inst->set_scaling_factor(Vec3d::Constant(s.get<double>()));
            else if (s.is_array() && s.size() == 3)
                inst->set_scaling_factor(Vec3d(s[0].get<double>(), s[1].get<double>(), s[2].get<double>()));
            else
                throw ToolError("'scale' is a factor (1 = as it is) or [x, y, z]");
            if (inst->get_scaling_factor().minCoeff() <= 0.)
                throw ToolError("scale must be above 0");
        }
        if (args.contains("name")) {
            mo->name = unique_object_name(str(args, "name", mo->name), mo);
            wxGetApp().obj_list()->sync_name_from_model(obj_idx, -1);
        }
        const bool other_plate = args.contains("plate") && !args["plate"].is_null() &&
                                 (!args["plate"].is_number_integer() || args["plate"].get<int>() != plate_of_instance(obj_idx, inst_idx));
        if (args.contains("center_on_plate_mm") || other_plate) {
            // on this plate (the plate count makes a new one): at [x, y], else its middle or the nearest free spot
            const int pi = args.contains("plate") && !args["plate"].is_null() ? target_plate(args) : plate_of_instance(obj_idx, inst_idx);
            const BoundingBoxf3 bb = mo->instance_bounding_box(inst_idx);
            const Vec2d         at = spot_on_plate(args, pi, Vec2d(bb.size().x(), bb.size().y()));
            Vec3d off = inst->get_offset();
            off.x() += at.x() - bb.center().x();
            off.y() += at.y() - bb.center().y();
            inst->set_offset(off);
        }
        if (args.contains("move_by_mm")) {
            const json &m = args["move_by_mm"];
            if (!m.is_array() || m.size() < 2)
                throw ToolError("'move_by_mm' is [x, y] or [x, y, z]");
            inst->set_offset(inst->get_offset() + Vec3d(m[0].get<double>(), m[1].get<double>(), m.size() > 2 ? m[2].get<double>() : 0.));
        }
        mo->invalidate_bounding_box();
        // standing on the plate (MiniMe's own update lets objects sink into it)
        mo->ensure_on_bed(false);
        if (args.contains("align_to_plate")) {
            // against a corner or an edge of the plate's printable area, margin_mm away from it
            const std::string where  = lower(str(args, "align_to_plate", "center"));
            const double      margin = num(args, "margin_mm", 1.);
            const int         pi     = plate_of_instance(obj_idx, inst_idx);
            const BoundingBoxf  area = printable_area_world(pi);
            const BoundingBoxf3 bb   = mo->instance_bounding_box(inst_idx);
            Vec3d off = inst->get_offset();
            const bool left = where.find("left") != std::string::npos, right = where.find("right") != std::string::npos;
            const bool front = where.find("front") != std::string::npos, back = where.find("back") != std::string::npos;
            if (!left && !right && !front && !back && where != "center")
                throw ToolError("'align_to_plate' is front_left, front_right, back_left, back_right, front, back, left, right or center");
            // x: against the left or right edge, else in the middle; y: against the front or back edge, else in the middle
            if (left)
                off.x() += area.min.x() + margin - bb.min.x();
            else if (right)
                off.x() += area.max.x() - margin - bb.max.x();
            else
                off.x() += area.center().x() - bb.center().x();
            if (front)
                off.y() += area.min.y() + margin - bb.min.y();
            else if (back)
                off.y() += area.max.y() - margin - bb.max.y();
            else
                off.y() += area.center().y() - bb.center().y();
            inst->set_offset(off);
            mo->invalidate_bounding_box();
        }
        p->changed_object(obj_idx);
        p->get_partplate_list().notify_instance_update(obj_idx, inst_idx);
        wxGetApp().obj_list()->update_info_items(size_t(obj_idx));
        p->set_plater_dirty(true);

        const BoundingBoxf3 bb = mo->instance_bounding_box(inst_idx);
        const int           pi = plate_of_instance(obj_idx, inst_idx);
        const Vec2d         o  = plate_origin(pi);
        return {{"object", mo->name}, {"plate", pi}, {"center_on_plate_mm", xy(Vec2d(bb.center().x() - o.x(), bb.center().y() - o.y()))},
                {"size_mm", xyz(bb.size())}, {"rotation_deg", xyz(inst->get_rotation() * (180. / M_PI))}, {"scale", xyz(inst->get_scaling_factor())}};
    });
}

json tool_paint_supports(const json &args)
{
    const std::string paint = lower(str(args, "paint", ""));
    EnforcerBlockerType state;
    if (paint == "enforce")
        state = EnforcerBlockerType(1);
    else if (paint == "block")
        state = EnforcerBlockerType(2);
    else if (paint == "stand_here")
        state = SUPPORT_LANDING_STATE;
    else if (paint == "erase")
        state = EnforcerBlockerType::NONE;
    else
        throw ToolError("'paint' is enforce, block, stand_here or erase");
    const std::string facing = lower(str(args, "facing", "any"));
    if (facing != "up" && facing != "down" && facing != "side" && facing != "any")
        throw ToolError("'facing' is up, down, side or any");
    const double within = num(args, "within_deg", facing == "up" ? 15. : facing == "down" ? 50. : 15.);
    const double z_min  = num(args, "z_min_mm", -1e9), z_max = num(args, "z_max_mm", 1e9);
    std::optional<std::array<double, 4>> box;
    if (args.contains("box_on_plate_mm")) {
        const json &b = args["box_on_plate_mm"];
        if (!b.is_array() || b.size() != 4)
            throw ToolError("'box_on_plate_mm' is [x_min, y_min, x_max, y_max]");
        box = std::array<double, 4>{b[0].get<double>(), b[1].get<double>(), b[2].get<double>(), b[3].get<double>()};
    }
    const std::string clear = lower(str(args, "first_clear", "none"));

    return on_gui([=]() -> json {
        Plater      *p       = plater();
        const int    obj_idx = find_object(args);
        ModelObject *mo      = p->model().objects[obj_idx];
        const int    inst_idx = std::clamp(int(num(args, "instance", 0)), 0, int(mo->instances.size()) - 1);
        const Vec2d  o        = plate_origin(plate_of_instance(obj_idx, inst_idx));
        const double cos_within = std::cos(within * M_PI / 180.), sin_within = std::sin(within * M_PI / 180.);
        close_gizmo();
        Plater::TakeSnapshot snapshot(p, "Claude: paint supports on " + mo->name);

        size_t facets = 0;
        double area   = 0.;
        for (ModelVolume *mv : mo->volumes) {
            if (!mv->is_model_part())
                continue;
            const indexed_triangle_set &its = mv->mesh().its;
            TriangleSelector            selector(mv->mesh());
            selector.deserialize(mv->supported_facets.get_data(), true);
            auto drop = [&](EnforcerBlockerType s) {
                // remove one paint everywhere, keeping the others
                selector.deserialize(selector.serialize(), true, EnforcerBlockerType::ExtruderMax, s, EnforcerBlockerType::NONE);
                selector.shift_states_above(s, 1);
            };
            if (clear == "same" && state != EnforcerBlockerType::NONE)
                drop(state);
            else if (clear == "all")
                selector.reset();
            const Transform3d trafo  = mo->instances[inst_idx]->get_matrix() * mv->get_matrix();
            const Matrix3d    normal = trafo.linear().inverse().transpose();
            for (int f = 0; f < int(its.indices.size()); ++f) {
                const Vec3d a = trafo * its.vertices[its.indices[f](0)].cast<double>();
                const Vec3d b = trafo * its.vertices[its.indices[f](1)].cast<double>();
                const Vec3d c = trafo * its.vertices[its.indices[f](2)].cast<double>();
                Vec3d       n = normal * (its.vertices[its.indices[f](1)] - its.vertices[its.indices[f](0)])
                                       .cross(its.vertices[its.indices[f](2)] - its.vertices[its.indices[f](0)]).cast<double>();
                const double len = n.norm();
                if (len <= 0.)
                    continue;
                n /= len;
                if ((facing == "up" && n.z() < cos_within) || (facing == "down" && -n.z() < cos_within) ||
                    (facing == "side" && std::abs(n.z()) > sin_within))
                    continue;
                const Vec3d center = (a + b + c) / 3.;
                if (center.z() < z_min || center.z() > z_max)
                    continue;
                if (box) {
                    const double x = center.x() - o.x(), y = center.y() - o.y();
                    if (x < (*box)[0] || x > (*box)[2] || y < (*box)[1] || y > (*box)[3])
                        continue;
                }
                selector.set_facet(f, state);
                ++facets;
                area += 0.5 * (b - a).cross(c - a).norm();
            }
            mv->supported_facets.set(selector);
        }
        wxGetApp().obj_list()->update_info_items(size_t(obj_idx));
        p->set_plater_dirty(true);
        p->schedule_background_process();
        return {{"object", mo->name}, {"painted", paint}, {"triangles", facets}, {"area_mm2", r2(area)},
                {"note", facets == 0 ? "nothing matched: loosen facing/within_deg/z/box" : "slice to see the effect; undo reverts it"}};
    });
}

json tool_support_zone(const json &args)
{
    const std::string zone   = lower(str(args, "zone", ""));
    const std::string action = lower(str(args, "action", "add"));
    int               zi     = zone == "no_supports" ? 0 : zone == "supports_only_here" ? 1 : -1;
    if (zi < 0)
        throw ToolError("'zone' is no_supports (red) or supports_only_here (green)");
    if (action != "add" && action != "remove" && action != "clear")
        throw ToolError("'action' is add, remove or clear");
    return on_gui([=]() -> json {
        Plater    *p        = plater();
        const int  pi       = plate_arg(args);
        PartPlate *plate    = p->get_partplate_list().get_plate(pi);
        ExPolygons current  = zone_areas(plate->config()->option<ConfigOptionPointsGroups>(ZONE_KEYS[zi]));
        Polygons   shape;
        if (action != "clear") {
            if (args.contains("rect_mm")) {
                const json &r = args["rect_mm"];
                if (!r.is_array() || r.size() != 4)
                    throw ToolError("'rect_mm' is [x_min, y_min, x_max, y_max] on the plate");
                const BoundingBox bb(Point(coord_t(scale_(r[0].get<double>())), coord_t(scale_(r[1].get<double>()))),
                                     Point(coord_t(scale_(r[2].get<double>())), coord_t(scale_(r[3].get<double>()))));
                shape.emplace_back(bb.polygon());
            } else if (args.contains("circle_mm")) {
                const json &c = args["circle_mm"];
                if (!c.is_array() || c.size() != 3)
                    throw ToolError("'circle_mm' is [x, y, radius] on the plate");
                Polygon      poly;
                const double r = c[2].get<double>();
                for (int i = 0; i < 64; ++i) {
                    const double a = 2. * M_PI * i / 64.;
                    poly.points.emplace_back(coord_t(scale_(c[0].get<double>() + r * std::cos(a))), coord_t(scale_(c[1].get<double>() + r * std::sin(a))));
                }
                shape.emplace_back(std::move(poly));
            } else if (args.contains("under_object")) {
                json a{{"object", args["under_object"]}};
                const int          obj_idx = find_object(a);
                const ModelObject *mo      = p->model().objects[obj_idx];
                const double       margin  = num(args, "margin_mm", 2.);
                const Vec2d        o       = plate_origin(pi);
                for (size_t ii = 0; ii < mo->instances.size(); ++ii) {
                    if (plate_of_instance(obj_idx, int(ii)) != pi)
                        continue;
                    // the outline of the object seen from above
                    Polygons outline;
                    for (const ModelVolume *mv : mo->volumes) {
                        if (!mv->is_model_part())
                            continue;
                        const Transform3d t = mo->instances[ii]->get_matrix() * mv->get_matrix();
                        const indexed_triangle_set &its = mv->mesh().its;
                        for (const auto &f : its.indices) {
                            Polygon tri;
                            for (int k = 0; k < 3; ++k) {
                                const Vec3d v = t * its.vertices[f(k)].cast<double>();
                                tri.points.emplace_back(coord_t(scale_(v.x() - o.x())), coord_t(scale_(v.y() - o.y())));
                            }
                            const double a = tri.area();
                            if (a < 0.)
                                tri.reverse();
                            if (a != 0.)
                                outline.emplace_back(std::move(tri));
                        }
                    }
                    append(shape, offset(union_(outline), scale_(margin)));
                }
                if (shape.empty())
                    throw ToolError("that object is not on plate " + std::to_string(pi));
            } else
                throw ToolError("give the shape: rect_mm, circle_mm or under_object");
        }
        ExPolygons result;
        if (action == "add") {
            Polygons all = to_polygons(current);
            append(all, shape);
            result = union_ex(all);
        } else if (action == "remove")
            result = diff_ex(to_polygons(current), shape);
        close_gizmo();
        {
            Plater::TakeSnapshot snapshot(p, "Claude: support zones on the plate", UndoRedo::SnapshotType::GizmoAction);
            std::vector<Vec2ds> values;
            for (const ExPolygon &ex : result) {
                Vec2ds pts;
                for (const Point &pt : ex.contour.points)
                    pts.emplace_back(unscale<double>(pt.x()), unscale<double>(pt.y()));
                values.emplace_back(std::move(pts));
                for (const Polygon &hole : ex.holes) {
                    Vec2ds hp;
                    for (const Point &pt : hole.points)
                        hp.emplace_back(unscale<double>(pt.x()), unscale<double>(pt.y()));
                    values.emplace_back(std::move(hp));
                }
            }
            if (values.empty())
                plate->config()->erase(ZONE_KEYS[zi]);
            else
                plate->config()->set_key_value(ZONE_KEYS[zi], new ConfigOptionPointsGroups(values));
        }
        p->set_plater_dirty(true);
        p->schedule_background_process();
        return {{"plate", pi}, {"zone", zone}, {"areas", result.size()}, {"total_mm2", r2(area_mm2(result))}};
    });
}

json tool_cut_object(const json &args)
{
    const std::string keep = lower(str(args, "keep", "both"));
    if (keep != "both" && keep != "upper" && keep != "lower")
        throw ToolError("'keep' is both, upper or lower");
    if (!args.contains("height_mm"))
        throw ToolError("give 'height_mm', the height of the cut above the plate");
    const double z    = num(args, "height_mm", 0.);
    const bool   flip = flag(args, "flip_upper", false);
    return on_gui([=]() -> json {
        Plater      *p       = plater();
        const int    obj_idx = find_object(args);
        ModelObject *mo      = p->model().objects[obj_idx];
        const int    inst_idx = std::clamp(int(num(args, "instance", 0)), 0, int(mo->instances.size()) - 1);
        const BoundingBoxf3 bb = mo->instance_bounding_box(inst_idx);
        if (z <= bb.min.z() + 0.05 || z >= bb.max.z() - 0.05)
            throw ToolError("the object goes from " + std::to_string(r2(bb.min.z())) + " to " + std::to_string(r2(bb.max.z())) + " mm high; cut in between");
        if (!mo->cut_connectors.empty())
            throw ToolError("the object has cut connectors set up in the Cut tool; cut it there");
        const Vec3d  c = bb.center();
        const double l = std::max(bb.size().x(), bb.size().y()) + 10.;
        const std::array<Vec3d, 4> plane{Vec3d(c.x() - l, c.y() - l, z), Vec3d(c.x() + l, c.y() - l, z), Vec3d(c.x() + l, c.y() + l, z),
                                         Vec3d(c.x() - l, c.y() + l, z)};
        const bool to_parts = lower(str(args, "result", "objects")) == "parts_in_place";
        if (to_parts && keep != "both")
            throw ToolError("result=parts_in_place keeps both pieces (delete one afterwards with delete)");
        ModelObjectCutAttributes attributes = only_if(keep != "lower", ModelObjectCutAttribute::KeepUpper) |
                                              only_if(keep != "upper", ModelObjectCutAttribute::KeepLower) |
                                              only_if(flip && !to_parts, ModelObjectCutAttribute::FlipUpper) |
                                              only_if(to_parts, ModelObjectCutAttribute::CutToParts) |
                                              only_if(true, ModelObjectCutAttribute::InvalidateCutInfo);
        (void) plane;
        close_gizmo();
        const std::string name = mo->name;
        const std::vector<const ModelObject *> before(p->model().objects.begin(), p->model().objects.end());
        Plater::TakeSnapshot snapshot(p, "Claude: cut " + name);
        // the Cut tool's own code: it keeps color and support paint on the pieces (the older ModelObject::cut drops it)
        const Vec3d       inst_off   = mo->instances[inst_idx]->get_offset();
        const Transform3d cut_matrix = Geometry::translation_transform(Vec3d(c.x(), c.y(), z) - inst_off);
        Cut               cut(mo, inst_idx, cut_matrix, attributes);
        cut.set_offset_for_two_part = !to_parts;
        const ModelObjectPtrs &new_objects = cut.perform_with_plane();
        if (cut.was_canceled() || new_objects.empty())
            throw ToolError("the cut made nothing (nothing changed)");
        p->apply_cut_object_to_model(size_t(obj_idx), new_objects);
        p->set_plater_dirty(true);
        json made = json::array();
        Model &model = p->model();
        for (size_t i = 0; i < model.objects.size(); ++i)
            made.push_back({{"index", i}, {"name", model.objects[i]->name}});
        json pieces = json::array();
        for (size_t i = 0; i < model.objects.size(); ++i)
            if (std::find(before.begin(), before.end(), model.objects[i]) == before.end()) {
                const BoundingBoxf3 pb = model.objects[i]->instance_bounding_box(0);
                pieces.push_back({{"index", i}, {"name", model.objects[i]->name}, {"plate", plate_of_instance(int(i), 0)},
                                  {"size_mm", xyz(pb.size())}, {"parts", model.objects[i]->volumes.size()}});
            }
        json j = {{"cut", name}, {"at_height_mm", r2(z)}, {"pieces", pieces}, {"objects_now", made},
                  {"warning", "object indices changed: address objects by name from now on"}};
        if (to_parts) {
            const int last = int(model.objects.size()) - 1;
            int       idx  = std::min(obj_idx, last);
            for (int i = 0; i <= last; ++i)
                if (model.objects[i]->name == name || model.objects[i]->volumes.size() > model.objects[idx]->volumes.size())
                    idx = i;
            j["object"] = idx;
            j["parts"]  = parts_json(idx, model.objects[idx], plate_of_instance(idx, 0));
            j["note"]   = "the pieces are parts of one object, in place";
        } else
            j["note"] = "the pieces are separate objects, set apart on the plate";
        j["paint"] = "color and support paint stay on the pieces";
        return j;
    }, 300000);
}

json tool_add_model(const json &args)
{
    const std::string path = str(args, "path", "");
    if (path.empty())
        throw ToolError("give 'path', the full path of an .stl or .obj file");
    const boost::filesystem::path fp(path);
    const std::string ext = lower(fp.extension().string());
    if (ext != ".stl" && ext != ".obj")
        throw ToolError("only .stl and .obj files can be added this way (open projects in MiniMe yourself)");
    if (!boost::filesystem::exists(fp))
        throw ToolError("no such file: " + path);
    return on_gui([path]() -> json {
        Plater *p = plater();
        close_gizmo();
        if (MainFrame *frame = wxGetApp().mainframe)
            frame->select_tab(size_t(MainFrame::tp3DEditor));
        const size_t before = p->model().objects.size();
        p->load_files(std::vector<std::string>{path}, LoadStrategy::LoadModel);
        json added = json::array();
        for (size_t i = before; i < p->model().objects.size(); ++i) {
            ModelObject *mo = p->model().objects[i];
            // the same file twice: "part.stl 2", so that each answers to its own name
            if (const std::string n = unique_object_name(mo->name, mo); n != mo->name) {
                mo->name = n;
                wxGetApp().obj_list()->sync_name_from_model(int(i), -1);
            }
            added.push_back({{"index", i}, {"name", mo->name}});
        }
        if (added.empty())
            throw ToolError("MiniMe did not load the file (see its notifications)");
        return {{"added", added}};
    }, 120000);
}

json tool_select_plate(const json &args)
{
    return on_gui([args]() -> json {
        const int idx = plate_arg(args);
        plater()->select_plate(idx);
        return {{"current_plate", idx}};
    });
}

json tool_undo(const json &args)
{
    const int  steps = std::clamp(int(num(args, "steps", 1)), 1, 50);
    const bool redo  = flag(args, "redo", false);
    return on_gui([=]() -> json {
        Plater *p = plater();
        close_gizmo();
        for (int i = 0; i < steps; ++i)
            redo ? p->redo() : p->undo();
        std::string top;
        p->undo_redo_topmost_string_getter(true, top);
        return {{"done", std::string(redo ? "redo " : "undo ") + std::to_string(steps)}, {"next_undo", top}};
    });
}

// ---------------------------------------------------------------------------------------------------------------------
// color paint and cross-sections

// paint (or erase) color by a rule, or swap one painted filament for another
json tool_paint_color(const json &args)
{
    const std::string mode = lower(str(args, "mode", "set"));
    if (mode != "set" && mode != "replace" && mode != "clear")
        throw ToolError("'mode' is set, replace or clear");
    const std::string facing = lower(str(args, "facing", "any"));
    if (facing != "up" && facing != "down" && facing != "side" && facing != "any")
        throw ToolError("'facing' is up, down, side or any");
    const double within = num(args, "within_deg", facing == "down" ? 30. : 15.);
    const double z_min  = num(args, "z_min_mm", -1e9), z_max = num(args, "z_max_mm", 1e9);
    std::optional<std::array<double, 4>> box;
    if (args.contains("box_on_plate_mm")) {
        const json &b = args["box_on_plate_mm"];
        if (!b.is_array() || b.size() != 4)
            throw ToolError("'box_on_plate_mm' is [x_min, y_min, x_max, y_max]");
        box = std::array<double, 4>{b[0].get<double>(), b[1].get<double>(), b[2].get<double>(), b[3].get<double>()};
    }
    return on_gui([=]() -> json {
        Plater      *p        = plater();
        const int    obj_idx  = find_object(args);
        ModelObject *mo       = p->model().objects[obj_idx];
        const int    inst_idx = std::clamp(int(num(args, "instance", 0)), 0, int(mo->instances.size()) - 1);
        const int    only     = args.contains("part") && !args["part"].is_null() ? find_part(mo, args) : -1;
        const Vec2d  o        = plate_origin(plate_of_instance(obj_idx, inst_idx));
        int filament = 0, from = 0;
        if (mode == "set")
            filament = check_filament(int(num(args, "filament", -1)), true);
        if (mode == "replace") {
            from     = check_filament(int(num(args, "from_filament", -1)), false);
            filament = check_filament(int(num(args, "filament", -1)), true);
        }
        const double cos_within = std::cos(within * M_PI / 180.), sin_within = std::sin(within * M_PI / 180.);
        close_gizmo();
        Plater::TakeSnapshot snapshot(p, "Claude: color paint on " + mo->name);
        size_t facets = 0;
        double area   = 0.;
        for (size_t vi = 0; vi < mo->volumes.size(); ++vi) {
            ModelVolume *mv = mo->volumes[vi];
            if (!mv->is_model_part() || (only >= 0 && int(vi) != only))
                continue;
            TriangleSelector selector(mv->mesh());
            selector.deserialize(mv->mmu_segmentation_facets.get_data(), true);
            if (mode == "clear") {
                selector.reset();
            } else if (mode == "replace") {
                // loading with "delete filament 'from'" puts 'to' in its place and lowers the numbers above 'from' by one;
                // shifting them back up restores them (and 'to', given one lower when it is above 'from')
                const int to = filament > from ? filament - 1 : filament;
                selector.deserialize(selector.serialize(), true, EnforcerBlockerType::ExtruderMax, EnforcerBlockerType(from), EnforcerBlockerType(to));
                selector.shift_states_above(EnforcerBlockerType(from), 1);
            } else {
                const indexed_triangle_set &its    = mv->mesh().its;
                const Transform3d           trafo  = mo->instances[inst_idx]->get_matrix() * mv->get_matrix();
                const Matrix3d              normal = trafo.linear().inverse().transpose();
                for (int f = 0; f < int(its.indices.size()); ++f) {
                    const Vec3f fa = its.vertices[its.indices[f](0)], fb = its.vertices[its.indices[f](1)], fc = its.vertices[its.indices[f](2)];
                    const Vec3d a = trafo * fa.cast<double>(), b = trafo * fb.cast<double>(), c = trafo * fc.cast<double>();
                    Vec3d       n = normal * (fb - fa).cross(fc - fa).cast<double>();
                    const double len = n.norm();
                    if (len <= 0.)
                        continue;
                    n /= len;
                    if ((facing == "up" && n.z() < cos_within) || (facing == "down" && -n.z() < cos_within) ||
                        (facing == "side" && std::abs(n.z()) > sin_within))
                        continue;
                    const Vec3d center = (a + b + c) / 3.;
                    if (center.z() < z_min || center.z() > z_max)
                        continue;
                    if (box) {
                        const double x = center.x() - o.x(), y = center.y() - o.y();
                        if (x < (*box)[0] || x > (*box)[2] || y < (*box)[1] || y > (*box)[3])
                            continue;
                    }
                    selector.set_facet(f, EnforcerBlockerType(filament));
                    ++facets;
                    area += 0.5 * (b - a).cross(c - a).norm();
                }
            }
            mv->mmu_segmentation_facets.set(selector);
        }
        p->changed_object(obj_idx);
        wxGetApp().obj_list()->update_info_items(size_t(obj_idx));
        p->set_plater_dirty(true);
        p->schedule_background_process();
        json j = {{"object", mo->name}, {"mode", mode}, {"parts", parts_json(obj_idx, mo, plate_of_instance(obj_idx, 0))}};
        if (mode == "set") {
            j["triangles"] = facets;
            j["area_mm2"]  = r2(area);
            if (facets == 0)
                j["note"] = "nothing matched: loosen facing / within_deg / z / box";
        }
        return j;
    });
}

// where a line crosses the outlines: the stretches of the line inside material
json line_intervals(const ExPolygons &polys, bool along_first, double at)
{
    std::vector<double> hits;
    auto edges = [&](const Polygon &poly) {
        const size_t n = poly.points.size();
        for (size_t i = 0; i < n; ++i) {
            const Vec2d a = unscale(poly.points[i]), b = unscale(poly.points[(i + 1) % n]);
            // the line is "second coordinate = at" (along the first axis) or the other way round
            const double a_fix = along_first ? a.y() : a.x(), b_fix = along_first ? b.y() : b.x();
            const double a_run = along_first ? a.x() : a.y(), b_run = along_first ? b.x() : b.y();
            if ((a_fix <= at && b_fix > at) || (b_fix <= at && a_fix > at))
                hits.push_back(a_run + (at - a_fix) / (b_fix - a_fix) * (b_run - a_run));
        }
    };
    for (const ExPolygon &ex : polys) {
        edges(ex.contour);
        for (const Polygon &h : ex.holes)
            edges(h);
    }
    std::sort(hits.begin(), hits.end());
    json out = json::array();
    for (size_t i = 0; i + 1 < hits.size(); i += 2)
        out.push_back({{"from", r2(hits[i])}, {"to", r2(hits[i + 1])}, {"length", r2(hits[i + 1] - hits[i])}});
    return out;
}

// a cross-section of an object: the outline where a plane cuts it, to measure slots, walls, lips and heights
json tool_section(const json &args)
{
    const std::string plane = lower(str(args, "plane", "z"));
    if (plane != "z" && plane != "x" && plane != "y")
        throw ToolError("'plane' is z (horizontal, at a height), x (vertical, at an x on the plate) or y (vertical, at a y)");
    if (!args.contains("at_mm"))
        throw ToolError("give 'at_mm', where the plane is: a height for z, a plate x for x, a plate y for y");
    const double at        = num(args, "at_mm", 0.);
    double       tolerance = std::max(0.01, num(args, "detail_mm", 0.05));
    return on_gui([=]() mutable -> json {
        Plater      *p        = plater();
        const int    obj_idx  = find_object(args);
        ModelObject *mo       = p->model().objects[obj_idx];
        const int    only     = args.contains("part") && !args["part"].is_null() ? find_part(mo, args) : -1;
        const int    pi       = plate_of_instance(obj_idx, 0);
        const Vec2d  o        = plate_origin(pi);
        // plate coordinates, turned so that the plane is horizontal: x -> (y, z) at x; y -> (z, x) at y (both keep the
        // mesh's orientation)
        ExPolygons all, cutouts;
        const bool with_holes = !flag(args, "ignore_negative_parts", false);
        for (size_t vi = 0; vi < mo->volumes.size(); ++vi) {
            const ModelVolume *mv = mo->volumes[vi];
            const bool         neg = mv->is_negative_volume() && with_holes;
            if (!(mv->is_model_part() || neg) || (only >= 0 && int(vi) != only && !neg))
                continue;
            indexed_triangle_set its = mv->mesh().its;
            const Transform3d    t   = mo->instances.front()->get_matrix() * mv->get_matrix();
            for (Vec3f &v : its.vertices) {
                const Vec3d w = t * v.cast<double>() - Vec3d(o.x(), o.y(), 0.);
                v = plane == "z" ? w.cast<float>() : plane == "x" ? Vec3f(float(w.y()), float(w.z()), float(w.x())) :
                                                                    Vec3f(float(w.z()), float(w.x()), float(w.y()));
            }
            const std::vector<ExPolygons> cut = slice_mesh_ex(its, std::vector<float>{float(at)});
            if (!cut.empty())
                append(neg ? cutouts : all, cut.front());
        }
        // what prints: the solid parts minus the negative parts (holes, pockets, cut-outs), as the slicer does
        all = union_ex(all);
        if (!cutouts.empty())
            all = diff_ex(all, union_ex(cutouts));
        if (all.empty())
            throw ToolError("the plane does not cross the object there (or only its holes)");
        // back to (first axis, second axis) as named below
        if (plane == "y")
            for (ExPolygon &ex : all) {
                auto swap = [](Polygon &poly) {
                    for (Point &pt : poly.points)
                        std::swap(pt.x(), pt.y());
                    poly.reverse();
                };
                swap(ex.contour);
                for (Polygon &h : ex.holes)
                    swap(h);
            }
        const std::array<const char *, 2> axes = plane == "z" ? std::array<const char *, 2>{"x", "y"} :
                                                 plane == "x" ? std::array<const char *, 2>{"y", "z"} : std::array<const char *, 2>{"x", "z"};
        // fewer points until it is a readable size
        ExPolygons simple;
        size_t     points = 0;
        for (int round = 0; round < 6; ++round, tolerance *= 2.) {
            simple.clear();
            for (const ExPolygon &ex : all)
                append(simple, ex.simplify(scaled(tolerance)));
            points = 0;
            for (const ExPolygon &ex : simple) {
                points += ex.contour.points.size();
                for (const Polygon &h : ex.holes)
                    points += h.points.size();
            }
            if (points <= 1500)
                break;
        }
        auto pts = [](const Polygon &poly) {
            json a = json::array();
            for (const Point &pt : poly.points)
                a.push_back(json::array({r2(unscale<double>(pt.x())), r2(unscale<double>(pt.y()))}));
            return a;
        };
        json shapes = json::array();
        for (const ExPolygon &ex : simple) {
            const BoundingBox bb = get_extents(ex);
            json s = {{"area_mm2", r2(ex.area() * SCALING_FACTOR * SCALING_FACTOR)},
                      {"min", json::array({r2(unscale<double>(bb.min.x())), r2(unscale<double>(bb.min.y()))})},
                      {"max", json::array({r2(unscale<double>(bb.max.x())), r2(unscale<double>(bb.max.y()))})},
                      {"outline", pts(ex.contour)}};
            if (!ex.holes.empty()) {
                json holes = json::array();
                for (const Polygon &h : ex.holes)
                    holes.push_back(pts(h));
                s["holes"] = holes;
            }
            shapes.push_back(s);
        }
        json j = {{"object", mo->name}, {"plane", plane}, {"at_mm", r2(at)}, {"axes", json::array({axes[0], axes[1]})},
                  {"detail_mm", r2(tolerance)}, {"shapes", shapes},
                  {"note", std::string("points are [") + axes[0] + ", " + axes[1] + "] in mm, plate coordinates (z = height)"}};
        // optional measuring lines across the section
        if (args.contains("lines") && args["lines"].is_array()) {
            json measured = json::array();
            for (const json &l : args["lines"]) {
                const std::string axis = l.is_object() ? lower(l.value("along", "")) : "";
                if (!l.is_object() || (axis != axes[0] && axis != axes[1]) || !l.contains("at") || !l["at"].is_number())
                    throw ToolError(std::string("each line is {\"along\": \"") + axes[0] + "\" or \"" + axes[1] + "\", \"at\": number}");
                const bool along_first = axis == axes[0];
                measured.push_back({{"along", axis}, {"at", r2(l["at"].get<double>())},
                                    {"inside_material", line_intervals(all, along_first, l["at"].get<double>())}});
            }
            j["lines"] = measured;
        }
        return j;
    });
}

// ---------------------------------------------------------------------------------------------------------------------
// copies and mirrors

Axis axis_arg(const std::string &a)
{
    const std::string s = lower(a);
    if (s == "x")
        return X;
    if (s == "y")
        return Y;
    if (s == "z")
        return Z;
    throw ToolError("'axis' is x, y or z");
}

// mirror across the plane axis = w (world coordinates)
Transform3d mirror_across(Axis axis, double w)
{
    Vec3d at = Vec3d::Zero();
    at[axis] = w;
    Transform3d s = Transform3d::Identity();
    s(int(axis), int(axis)) = -1.;
    return Geometry::translation_transform(at) * s * Geometry::translation_transform(-at);
}

json tool_duplicate_object(const json &args)
{
    wait_while_slicing(args);
    return on_gui([args]() -> json {
        Plater        *p       = plater();
        Model         &model   = p->model();
        const int      obj_idx = find_object(args);
        ModelObject   *mo      = model.objects[obj_idx];
        PartPlateList &plates  = p->get_partplate_list();
        const int      src_pi  = plate_of_instance(obj_idx, 0);
        // where the copies go: a list of spots, a number of copies at free spots, or one copy
        std::vector<Vec2d> spots;
        int                count = 1;
        if (args.contains("centers_on_plate_mm")) {
            const json &cs = args["centers_on_plate_mm"];
            if (!cs.is_array() || cs.empty())
                throw ToolError("'centers_on_plate_mm' is a list of [x, y], one per copy");
            for (const json &c : cs) {
                if (!c.is_array() || c.size() != 2 || !c[0].is_number() || !c[1].is_number())
                    throw ToolError("each of 'centers_on_plate_mm' is [x, y]");
                spots.emplace_back(c[0].get<double>(), c[1].get<double>());
            }
            count = int(spots.size());
        } else
            count = std::clamp(int(num(args, "copies", 1)), 1, 200);
        // the next plate number makes a new, empty plate for the copies
        const bool new_plate = args.contains("plate") && args["plate"].is_number_integer() && args["plate"].get<int>() == plates.get_plate_count();
        if (new_plate && !p->can_add_plate())
            throw ToolError("MiniMe cannot add another plate now (it is slicing, or has the most plates it can)");
        close_gizmo();
        Plater::TakeSnapshot snapshot(p, "Claude: copy " + mo->name);
        if (new_plate) {
            plates.create_plate();
            plates.update_plate_trans(plates.get_plate_count());
        }
        const int           pi = new_plate ? plates.get_plate_count() - 1 : args.contains("plate") && !args["plate"].is_null() ? plate_arg(args) : src_pi;
        const BoundingBoxf3 bb = mo->instance_bounding_box(0);
        const std::string   base_name = str(args, "name", mo->name + " copy");
        std::vector<size_t> new_idxs;
        json                made = json::array();
        for (int k = 0; k < count; ++k) {
            Vec2d target;
            if (!spots.empty())
                target = plate_origin(pi) + spots[k];
            else if (args.contains("center_on_plate_mm") && count == 1) {
                const json &c = args["center_on_plate_mm"];
                if (!c.is_array() || c.size() != 2)
                    throw ToolError("'center_on_plate_mm' is [x, y] on the plate");
                target = plate_origin(pi) + Vec2d(c[0].get<double>(), c[1].get<double>());
            } else if (plates.get_plate(pi)->get_obj_and_inst_set().empty() && k == 0) {
                // an empty plate: its middle
                const Vec3d c = plates.get_plate(pi)->get_build_volume().center();
                target        = Vec2d(c.x(), c.y());
            } else {
                // the nearest free spot on that plate (MiniMe searches the current plate)
                if (pi != plates.get_curr_plate_index())
                    p->select_plate(pi);
                const Vec3d start = pi == src_pi ? bb.center() : plates.get_plate(pi)->get_build_volume().center();
                const Vec2f cell  = p->canvas3D()->get_nearest_empty_cell(Vec2f(float(start.x()), float(start.y())),
                                                                          Vec2f(float(bb.size().x() + 1.), float(bb.size().y() + 1.)));
                target = cell.cast<double>();
            }
            ModelObject *dst = model.add_object(*mo);
            for (ModelVolume *mv : dst->volumes)
                if (mv->is_model_part())
                    mv->ensure_part_guid(true);
            dst->name = unique_object_name(count == 1 ? base_name : base_name + " " + std::to_string(k + 1), dst);
            const Vec3d d(target.x() - bb.center().x(), target.y() - bb.center().y(), 0.);
            for (ModelInstance *inst : dst->instances)
                inst->set_offset(inst->get_offset() + d);
            model.set_assembly_pos(dst);
            const size_t new_idx = model.objects.size() - 1;
            new_idxs.push_back(new_idx);
            // one at a time, so the next free spot sees this copy
            wxGetApp().obj_list()->paste_objects_into_list({new_idx});
        }
        p->set_plater_dirty(true);
        for (size_t idx : new_idxs)
            made.push_back(object_summary(int(idx)));
        json j = {{"copied", mo->name}, {"plate", pi},
                  {"note", "the copies have every part, filament, paint and setting of the original; address objects by name"}};
        if (made.size() == 1) {
            j["new_object"] = {{"index", made[0]["index"]}, {"name", made[0]["name"]}};
            j["center_on_plate_mm"] = made[0]["center_on_plate_mm"];
            j["size_mm"]            = made[0]["size_mm"];
        } else
            j["new_objects"] = made;
        return j;
    }, 300000);
}

json tool_mirror(const json &args)
{
    const Axis axis = axis_arg(str(args, "axis", ""));
    return on_gui([args, axis]() -> json {
        Plater      *p       = plater();
        const int    obj_idx = find_object(args);
        ModelObject *mo      = p->model().objects[obj_idx];
        close_gizmo();
        Plater::TakeSnapshot snapshot(p, "Claude: mirror " + mo->name);
        std::string what;
        if (args.contains("part") && !args["part"].is_null()) {
            // one part, in place: across the plane through its own middle
            const int         vi   = find_part(mo, args);
            ModelVolume      *mv   = mo->volumes[vi];
            const Transform3d inst = mo->instances.front()->get_matrix();
            const Vec3d       c    = part_box(mo, mv).center();
            mv->set_transformation(Geometry::Transformation(Transform3d(inst.inverse() * mirror_across(axis, c[axis]) * inst * mv->get_matrix())));
            what = "part '" + mv->name + "'";
        } else {
            for (size_t i = 0; i < mo->instances.size(); ++i) {
                ModelInstance *inst = mo->instances[i];
                const Vec3d    c    = mo->instance_bounding_box(i).center();
                inst->set_transformation(Geometry::Transformation(Transform3d(mirror_across(axis, c[axis]) * inst->get_matrix())));
            }
            what = "object";
        }
        mo->invalidate_bounding_box();
        mo->ensure_on_bed(false);
        p->changed_object(obj_idx);
        wxGetApp().obj_list()->update_info_items(size_t(obj_idx));
        p->set_plater_dirty(true);
        return {{"mirrored", what}, {"object", mo->name}, {"axis", std::string(1, "xyz"[int(axis)])},
                {"parts", parts_json(obj_idx, mo, plate_of_instance(obj_idx, 0))}};
    });
}

json tool_copy_parts(const json &args)
{
    if (!args.contains("parts") || !args["parts"].is_array() || args["parts"].empty())
        throw ToolError("give 'parts', the parts to copy (index or name)");
    return on_gui([args]() -> json {
        Plater      *p     = plater();
        Model       &model = p->model();
        const int    a     = find_object(args);
        const int    b     = args.contains("to_object") && !args["to_object"].is_null() ? find_object(args, "to_object") : a;
        ModelObject *A = model.objects[a], *B = model.objects[b];
        std::vector<ModelVolume *> src;
        for (const json &e : args["parts"]) {
            ModelVolume *v = A->volumes[find_part(A, json{{"part", e}})];
            if (std::find(src.begin(), src.end(), v) == src.end())
                src.push_back(v);
        }
        // the change, in plate (world) coordinates
        Transform3d t = Transform3d::Identity();
        if (args.contains("mirror") && !args["mirror"].is_null()) {
            const json &m = args["mirror"];
            if (!m.is_object() || !m.contains("at_mm") || !m["at_mm"].is_number())
                throw ToolError("'mirror' is {\"axis\": \"x\" | \"y\" | \"z\", \"at_mm\": the plate coordinate (or height) of the mirror plane}");
            const Axis   axis = axis_arg(m.value("axis", ""));
            const Vec2d  o    = plate_origin(plate_of_instance(a, 0));
            const double at   = m["at_mm"].get<double>();
            t = mirror_across(axis, axis == X ? o.x() + at : axis == Y ? o.y() + at : at);
        }
        if (args.contains("move_by_mm")) {
            const json &mv = args["move_by_mm"];
            if (!mv.is_array() || mv.size() < 2)
                throw ToolError("'move_by_mm' is [x, y] or [x, y, z]");
            t = Geometry::translation_transform(Vec3d(mv[0].get<double>(), mv[1].get<double>(), mv.size() > 2 ? mv[2].get<double>() : 0.)) * t;
        }
        close_gizmo();
        Plater::TakeSnapshot snapshot(p, "Claude: copy parts to " + B->name);
        const Transform3d ia = A->instances.front()->get_matrix();
        const Transform3d ib = B->instances.front()->get_matrix().inverse();
        json made = json::array();
        for (ModelVolume *sv : src) {
            const Transform3d m  = ib * t * ia * sv->get_matrix();
            ModelVolume      *nv = B->add_volume(*sv);
            // a copy keeps the original's id; two parts with one id in an object crash the slicer's model sync
            nv->set_new_unique_id();
            if (nv->is_model_part())
                nv->ensure_part_guid(true);
            nv->set_transformation(Geometry::Transformation(m));
            nv->name = sv->name + (a == b ? " copy" : "");
            made.push_back({{"part_index", int(B->volumes.size()) - 1}, {"name", nv->name}, {"from", sv->name}});
        }
        B->invalidate_bounding_box();
        B->ensure_on_bed(false);
        wxGetApp().obj_list()->add_volumes_to_object_in_list(size_t(b));
        p->changed_object(b);
        p->set_plater_dirty(true);
        return {{"copied", made}, {"to_object", B->name}, {"parts", parts_json(b, B, plate_of_instance(b, 0))},
                {"note", "copies keep type, filament, paint and settings; check them with get_scene or section"}};
    });
}

// ---------------------------------------------------------------------------------------------------------------------
// pricing: the same calculation as the user's pricing artifact, from the sliced plate

json tool_price(const json &args)
{
    const bool all = args.contains("plate") && args["plate"].is_string() && lower(args["plate"].get<std::string>()) == "all";
    if (args.contains("plate") && args["plate"].is_string() && !all)
        throw ToolError("'plate' is a plate index or \"all\"");
    // the plates to price, and those that need slicing first
    const json want = on_gui([args, all]() -> json {
        json plates = json::array(), todo = json::array();
        if (all)
            for (int i : Pricing::used_plates())
                plates.push_back(i);
        else
            plates.push_back(plate_arg(args));
        for (const json &i : plates)
            if (!Pricing::plate_sliced(i.get<int>()))
                todo.push_back(i);
        return {{"plates", plates}, {"todo", todo}, {"current", plater()->get_partplate_list().get_curr_plate_index()}};
    });
    if (want["plates"].empty())
        throw ToolError("no plate has objects on it");
    for (const json &i : want["todo"]) {
        const json r = tool_slice({{"plate", i}});
        if (r.contains("state"))
            throw ToolError("plate " + std::to_string(i.get<int>()) + " is still slicing (" + std::to_string(r["percent"].get<int>()) +
                            "%, " + r["step"].get<std::string>() + "): call slice for it until it is done, then price");
    }
    return on_gui([args, all, want]() -> json {
        Plater *p = plater();
        if (all && !want["todo"].empty() && p->get_partplate_list().get_curr_plate_index() != want["current"].get<int>())
            p->select_plate(want["current"].get<int>());
        json                   data   = Pricing::load();
        const std::vector<int> plates = want["plates"].get<std::vector<int>>();
        const json             usage  = all ? Pricing::plates_usage(data, plates) : Pricing::plate_usage(data, plates.front());
        json                   ov     = args;
        ov.erase("plate");
        ov.erase("timeout_seconds");
        json j = Pricing::compute(data, usage, ov);
        if (all) {
            json per_plate = json::array();
            for (const json &u : usage["plates"])
                per_plate.push_back({{"plate", u["plate"].get<int>() - 1}, {"print_time", format_time(u["seconds"].get<double>())}, {"grams", u["grams"]}});
            j["plate"]  = "all";
            j["plates"] = per_plate;
        } else
            j["plate"] = plates.front();
        j["project"]    = usage["project"];
        j["print_time"] = format_time(usage["seconds"].get<double>());
        if (!want["todo"].empty())
            j["sliced_now"] = want["todo"];
        j["note"] = std::string("money in R$; margins are R$ per print hour; scenario prices already include the channel fee") +
                    (all ? "; all plates are one product: time and filament added up, packaging and shipping counted once" : "");
        return j;
    });
}

// ---------------------------------------------------------------------------------------------------------------------
// simplify: fewer triangles for heavy meshes (MiniMe's Simplify model), checked against the original surface. It can take
// longer than one chat tool call, so it runs in the background and the tool reports its progress.

struct SimplifyJob
{
    std::mutex  mutex;
    bool        running{false};
    std::string key;     // the request (object + settings) the job is for
    int         percent{0};
    json        result;  // when done
    std::string error;
    // the last result handed over: the same request on the mesh it made is not simplified a second time
    std::string done_key;
    json        done_result;
    size_t      done_triangles{0};
};
SimplifyJob s_simplify;

json tool_simplify(const json &args)
{
    const double keep_pct = num(args, "keep_percent", 25.);
    const double max_dev  = num(args, "max_deviation_mm", 0.02);
    if (keep_pct <= 0. || keep_pct >= 100.)
        throw ToolError("keep_percent is the share of triangles to keep, between 0 and 100");
    if (max_dev <= 0.)
        throw ToolError("max_deviation_mm must be above 0");

    // the meshes to simplify (a copy; the object may change while the job runs, then nothing is applied)
    struct Piece { ObjectID volume_id; std::string name; indexed_triangle_set its; double scale; };
    auto pieces = std::make_shared<std::vector<Piece>>();
    const json who = on_gui([&args, pieces]() -> json {
        const int    obj_idx = find_object(args);
        ModelObject *mo      = plater()->model().objects[obj_idx];
        const bool   one     = args.contains("part") && !args["part"].is_null();
        const int    only    = one ? find_part(mo, args) : -1;
        for (int vi = 0; vi < int(mo->volumes.size()); ++vi) {
            ModelVolume *mv = mo->volumes[vi];
            if ((one && vi != only) || (!one && !mv->is_model_part()) || mv->mesh().its.indices.size() < 2000)
                continue;
            const Transform3d m = mo->instances[0]->get_matrix() * mv->get_matrix();
            const double      sc = std::max({m.linear().col(0).norm(), m.linear().col(1).norm(), m.linear().col(2).norm()});
            pieces->push_back({mv->id(), mv->name, mv->mesh().its, sc});
        }
        if (pieces->empty())
            throw ToolError("nothing to simplify: the parts of '" + mo->name + "' have under 2000 triangles");
        size_t tris = 0;
        for (const Piece &pc : *pieces)
            tris += pc.its.indices.size();
        return {{"object", mo->name}, {"object_id", mo->id().id}, {"triangles", tris}};
    });
    json key_j = args;
    key_j.erase("wait_seconds");
    key_j["object"] = who["object"];
    const std::string key = key_j.dump();

    {
        std::lock_guard<std::mutex> lock(s_simplify.mutex);
        if (!s_simplify.running && s_simplify.done_key == key && s_simplify.done_triangles == who["triangles"].get<size_t>()) {
            json again    = s_simplify.done_result;
            again["note"] = "already simplified with these settings: nothing changed. Simplifying again would move the surface "
                            "further; use undo to go back to the original.";
            return again;
        }
        if (s_simplify.running && s_simplify.key != key)
            throw ToolError("another simplify is running (" + std::to_string(s_simplify.percent) + "%); call simplify with its settings to wait for it");
        if (!s_simplify.running && s_simplify.key == key && (!s_simplify.result.is_null() || !s_simplify.error.empty())) {
            // done since the last call: hand over the result once
            s_simplify.key.clear();
            if (!s_simplify.error.empty())
                throw ToolError(s_simplify.error);
            if (s_simplify.result.value("applied", false)) {
                s_simplify.done_key       = key;
                s_simplify.done_result    = s_simplify.result;
                s_simplify.done_triangles = s_simplify.result.value("triangles_after", size_t(0));
            }
            return s_simplify.result;
        }
        if (!s_simplify.running) {
            s_simplify.running = true;
            s_simplify.key     = key;
            s_simplify.percent = 0;
            s_simplify.result  = json();
            s_simplify.error.clear();
            const ObjectID object_id(size_t(who["object_id"].get<size_t>()));
            std::thread([pieces, keep_pct, max_dev, object_id, name = who["object"].get<std::string>()]() {
                json        out;
                std::string err;
                try {
                    std::vector<indexed_triangle_set> results;
                    json        parts   = json::array();
                    double      worst   = 0.;
                    size_t      before  = 0, after = 0;
                    const size_t n      = pieces->size();
                    for (size_t k = 0; k < n; ++k) {
                        const Piece &pc     = (*pieces)[k];
                        indexed_triangle_set its = pc.its;
                        const uint32_t target = uint32_t(std::max<double>(500., its.indices.size() * keep_pct / 100.));
                        its_quadric_edge_collapse(its, target, nullptr, nullptr, [k, n](int pct) {
                            std::lock_guard<std::mutex> lock(s_simplify.mutex);
                            s_simplify.percent = int((k * 100 + pct * 0.8) / n);
                        });
                        // how far the surface moved: original vertices to the new surface, and new vertices to the original
                        const AABBMesh orig_tree(pc.its), new_tree(its);
                        auto farthest = [](const indexed_triangle_set &from, const AABBMesh &to) {
                            double       m    = 0.;
                            const size_t step = std::max<size_t>(1, from.vertices.size() / 60000);
                            for (size_t i = 0; i < from.vertices.size(); i += step)
                                m = std::max(m, to.squared_distance(from.vertices[i].cast<double>()));
                            return std::sqrt(m);
                        };
                        const double dev = std::max(farthest(pc.its, new_tree), farthest(its, orig_tree)) * pc.scale;
                        worst            = std::max(worst, dev);
                        before += pc.its.indices.size();
                        after += its.indices.size();
                        parts.push_back({{"part", pc.name}, {"triangles_before", pc.its.indices.size()}, {"triangles_after", its.indices.size()},
                                         {"max_deviation_mm", r2(dev * 1000.) / 1000.}});
                        results.push_back(std::move(its));
                        std::lock_guard<std::mutex> lock(s_simplify.mutex);
                        s_simplify.percent = int((k + 1) * 100 / n);
                    }
                    out = {{"object", name}, {"parts", parts}, {"triangles_before", before}, {"triangles_after", after},
                           {"max_deviation_mm", r2(worst * 1000.) / 1000.}, {"limit_mm", max_dev}};
                    if (worst > max_dev) {
                        out["applied"] = false;
                        out["note"]    = "not applied: the surface would move more than the limit; keep more triangles (higher "
                                         "keep_percent) or allow more deviation";
                    } else {
                        // apply on MiniMe's thread, as one undo step, if the object is still the same
                        out["applied"] = on_gui([pieces, &results, object_id, name]() -> json {
                            Plater *p   = plater();
                            int     idx = -1;
                            for (size_t i = 0; i < p->model().objects.size(); ++i)
                                if (p->model().objects[i]->id() == object_id)
                                    idx = int(i);
                            if (idx < 0)
                                return false;
                            ModelObject *mo = p->model().objects[idx];
                            std::vector<ModelVolume *> vols;
                            for (const Piece &pc : *pieces) {
                                ModelVolume *found = nullptr;
                                for (ModelVolume *mv : mo->volumes)
                                    if (mv->id() == pc.volume_id && mv->mesh().its.indices.size() == pc.its.indices.size())
                                        found = mv;
                                if (found == nullptr)
                                    return false; // changed meanwhile
                                vols.push_back(found);
                            }
                            close_gizmo();
                            Plater::TakeSnapshot snapshot(p, "Claude: simplify " + name);
                            p->clear_before_change_mesh(idx);
                            for (size_t k = 0; k < vols.size(); ++k) {
                                ModelVolume *mv = vols[k];
                                mv->set_mesh(std::move(results[k]));
                                mv->calculate_convex_hull();
                                mv->invalidate_convex_hull_2d();
                                mv->set_new_unique_id();
                            }
                            mo->invalidate_bounding_box();
                            mo->ensure_on_bed();
                            p->changed_mesh(idx);
                            wxGetApp().obj_list()->update_item_error_icon(idx, -1);
                            return true;
                        });
                        if (!out["applied"].get<bool>())
                            out["note"] = "not applied: the object was changed or deleted while simplifying";
                        else
                            out["note"] = "applied as one undo step; slice to see the time saved";
                    }
                } catch (const std::exception &e) {
                    err = std::string("simplify failed: ") + e.what();
                }
                std::lock_guard<std::mutex> lock(s_simplify.mutex);
                s_simplify.running = false;
                s_simplify.result  = out;
                s_simplify.error   = err;
            }).detach();
        }
    }

    // wait for it, at most one chat call long
    const int  wait_s = std::clamp(int(num(args, "wait_seconds", 40)), 1, 45);
    const auto t0     = std::chrono::steady_clock::now();
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(s_simplify.mutex);
            if (!s_simplify.running && s_simplify.key == key) {
                s_simplify.key.clear();
                if (!s_simplify.error.empty())
                    throw ToolError(s_simplify.error);
                if (s_simplify.result.value("applied", false)) {
                    s_simplify.done_key       = key;
                    s_simplify.done_result    = s_simplify.result;
                    s_simplify.done_triangles = s_simplify.result.value("triangles_after", size_t(0));
                }
                return s_simplify.result;
            }
            if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > wait_s)
                return {{"state", "still simplifying"}, {"percent", s_simplify.percent},
                        {"note", "it goes on in the background: call simplify again with the same settings to wait for the result"}};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// calibration tests (the Calibration menu): a new project with the test object and the test settings

json tool_calibration_test(const json &args)
{
    const std::string test = lower(str(args, "test", ""));
    return on_gui([args, test]() -> json {
        Plater       *p  = plater();
        PresetBundle *pb = wxGetApp().preset_bundle;
        // the test replaces the project and changes the settings: only from a clean start, never over the user's work
        if (!p->model().objects.empty())
            throw ToolError("the project has objects: a calibration test replaces the whole project. Ask the user to save and close it "
                            "(File > New project), or to start the test from the Calibration menu.");
        if (wxGetApp().has_current_preset_changes())
            throw ToolError("the printer, filament or process settings have unsaved changes (an earlier test also leaves some): the "
                            "test would discard them. Ask the user to save or discard them first, or to use the Calibration menu.");
        Preset       &printer = pb->printers.get_edited_preset();
        GCodeFlavor   flavor  = gcfMarlinFirmware;
        if (const auto *fl = printer.config.option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor"))
            flavor = fl->value;

        Calib_Params params;
        params.start = num(args, "start", 0.);
        params.end   = num(args, "end", 0.);
        params.step  = num(args, "step", 0.);
        auto need_range = [&](bool step) {
            if (!args.contains("start") || !args.contains("end") || params.end <= params.start || params.start < 0. ||
                (step && params.step <= 0.))
                throw ToolError(std::string("give start and end (end above start)") + (step ? " and step above 0" : ""));
        };
        json table = json::array();
        std::string how;
        int         flow_pass = 0;
        if (test == "temperature") {
            if (!args.contains("start") || !args.contains("end") || params.start > 350. || params.end < 180. || params.end > params.start - 5.)
                throw ToolError("give start (the hottest, at the bottom, <= 350) and end (the coolest, >= 180, at least 5 below start)");
            params.mode = CalibMode::Calib_Temp_Tower;
            for (double t = params.start, z = 0.; t >= params.end - 1e-6; t -= 5., z += 10.)
                table.push_back({{"z_mm", json::array({z, z + 10.})}, {"temperature", t}});
            how = "one 10 mm block per temperature, 5 degrees apart, hottest at the bottom; pick the block with the best bridges, "
                  "overhangs and least stringing";
        } else if (test == "max_flowrate") {
            need_range(true);
            params.mode = CalibMode::Calib_Vol_speed_Tower;
            how = "the flow rises with the height (start at the bottom, + step per mm of height); find where the wall starts to fail "
                  "(gaps, rough surface) and read the volumetric speed just below it";
        } else if (test == "pressure_advance") {
            need_range(true);
            const std::string method = lower(str(args, "method", "tower"));
            params.mode = method == "line" ? CalibMode::Calib_PA_Line : method == "pattern" ? CalibMode::Calib_PA_Pattern : CalibMode::Calib_PA_Tower;
            params.print_numbers = true;
            how = method == "tower" ? "the value rises by step every 1 mm of height; pick the height with the sharpest corners" :
                                      "each line / pattern has its value printed next to it; pick the most even one";
        } else if (test == "flow_coarse" || test == "flow_fine") {
            flow_pass = test == "flow_coarse" ? 1 : 2;
            how = flow_pass == 1 ? "blocks with flow -20% to +20% of the current flow ratio; pick the smoothest top and run flow_fine after "
                                   "setting the new ratio" :
                                   "blocks with flow -9% to 0%; pick the smoothest top";
        } else if (test == "retraction") {
            need_range(true);
            params.mode = CalibMode::Calib_Retraction_tower;
            how = "the retraction length rises by step per mm of height; pick the lowest height without strings and read the length";
        } else if (test == "vfa") {
            need_range(true);
            params.mode = CalibMode::Calib_VFA_Tower;
            for (double v = params.start, z = 0.; v <= params.end + 1e-6; v += params.step, z += 5.)
                table.push_back({{"z_mm", json::array({z, z + 5.})}, {"outer_wall_speed", v}});
            how = "one 5 mm band per wall speed; avoid the speeds whose bands show fine vertical ripples";
        } else if (test == "cornering" || test == "input_shaping_freq" || test == "input_shaping_damp") {
            params.mode = test == "cornering" ? CalibMode::Calib_Cornering :
                          test == "input_shaping_freq" ? CalibMode::Calib_Input_Shaping_Freq : CalibMode::Calib_Input_Shaping_Damp;
            if (printer.is_bbl_vendor_preset(pb))
                throw ToolError(test == "cornering" ? "Bambu Lab printers set their own cornering limits and MiniMe sends no jerk to them: "
                                                      "this test would print the same at every height" :
                                                      "Bambu Lab printers set their own vibration compensation (input shaping) in their "
                                                      "startup calibration: this test cannot change it");
            if (!motion_calibration_supported(params.mode, flavor))
                throw ToolError("this test needs Klipper, Marlin 2 or RepRapFirmware as the printer's G-code flavor");
            need_range(false);
            params.option  = lower(str(args, "option", ""));
            params.damping = num(args, "damping", 0.);
            params.freq_x  = num(args, "freq_x", 0.);
            params.freq_y  = num(args, "freq_y", 0.);
            if (params.mode == CalibMode::Calib_Input_Shaping_Damp && (params.freq_x <= 0. || params.freq_y <= 0. || params.end >= 1.))
                throw ToolError("the damping test needs freq_x and freq_y (from the frequency test) and damping start < end < 1");
            Calib_Params shown = params;
            shown.z_from = 1.;
            shown.z_to   = 50.; // the tower is 50 mm tall
            for (double z = 1.; z <= 50. + 1e-6; z += 7.)
                table.push_back({{"z_mm", z}, {"value", r2(shown.value_at(z) * 1000.) / 1000.}});
            how = "a 60 x 60 x 50 mm box with one wall; the value goes in a straight line from start at 1 mm to end at 50 mm; find the "
                  "height where the walls look best (least ringing, sharpest corners) and read the value there (value = start + (end - "
                  "start) * (height - 1) / 49)";
        } else
            throw ToolError("'test' is temperature, max_flowrate, pressure_advance, flow_coarse, flow_fine, retraction, vfa, cornering, "
                            "input_shaping_freq or input_shaping_damp");

        // a fresh project without asking (it is empty and nothing is unsaved), so the test does not stop at a question
        p->new_project(true, true);
        switch (params.mode) {
        case CalibMode::Calib_Temp_Tower: p->calib_temp(params); break;
        case CalibMode::Calib_Vol_speed_Tower: p->calib_max_vol_speed(params); break;
        case CalibMode::Calib_PA_Tower:
        case CalibMode::Calib_PA_Line:
        case CalibMode::Calib_PA_Pattern: p->calib_pa(params); break;
        case CalibMode::Calib_Retraction_tower: p->calib_retraction(params); break;
        case CalibMode::Calib_VFA_Tower: p->calib_VFA(params); break;
        case CalibMode::Calib_Cornering:
        case CalibMode::Calib_Input_Shaping_Freq:
        case CalibMode::Calib_Input_Shaping_Damp: p->calib_motion(params); break;
        default: p->calib_flowrate(flow_pass); break;
        }
        json objects = json::array();
        for (const ModelObject *mo : p->model().objects)
            objects.push_back(mo->name);
        json j = {{"started", test}, {"objects", objects}, {"how_to_read", how},
                  {"note", "the test changed the process and filament settings for this project (unsaved). Slice to check it; the "
                           "user prints it and tells you what they see. Their own presets are not saved with the test values."}};
        if (!table.empty())
            j["value_by_height"] = table;
        return j;
    });
}

// ---------------------------------------------------------------------------------------------------------------------
// printers: any brand's printer profile (Bambu Lab, Anycubic, Creality, Prusa, Voron...) or the user's own

// which settings have unsaved changes, for messages ("" when none)
static std::string unsaved_settings_text()
{
    std::string text;
    for (Tab *tab : wxGetApp().tabs_list) {
        if (tab == nullptr || !tab->current_preset_is_dirty())
            continue;
        PresetCollection *presets = tab->get_presets();
        if (presets == nullptr)
            continue;
        std::vector<std::string> keys = presets->current_dirty_options();
        std::string               list;
        for (size_t i = 0; i < keys.size() && i < 8; ++i)
            list += (i ? ", " : "") + keys[i];
        if (keys.size() > 8)
            list += ", ...";
        text += (text.empty() ? "" : "; ") + std::string("'") + presets->get_edited_preset().name + "'" +
                (list.empty() ? std::string() : " (" + list + ")");
    }
    return text;
}

// what MiniMe changed by itself when set_printer last loaded a printer ("" when nothing)
static std::string s_adjusted_on_load;

// every printer profile MiniMe ships, installed or not (MiniMe loads a brand's profiles once the brand is added)
struct ShippedPrinter
{
    std::string vendor, name, model, variant;
    double      nozzle = 0.;
};
static const std::vector<ShippedPrinter> &shipped_printers()
{
    static std::vector<ShippedPrinter> list;
    static bool                        done = false;
    if (done)
        return list;
    done = true;
    namespace fs = boost::filesystem;
    const fs::path dir = fs::path(resources_dir()) / "profiles";
    try {
        for (const auto &entry : fs::directory_iterator(dir)) {
            if (entry.path().extension() != ".json")
                continue;
            const std::string vendor = entry.path().stem().string();
            try {
                boost::nowide::ifstream in(entry.path().string());
                json idx = json::parse(in);
                if (!idx.contains("machine_list"))
                    continue;
                for (const json &it : idx["machine_list"]) {
                    boost::nowide::ifstream mf((dir / vendor / it.value("sub_path", std::string())).string());
                    if (!mf)
                        continue;
                    json m = json::parse(mf, nullptr, false);
                    if (m.is_discarded() || m.value("instantiation", std::string("true")) != "true")
                        continue;
                    ShippedPrinter sp;
                    sp.vendor  = vendor;
                    sp.name    = m.value("name", std::string());
                    sp.model   = m.value("printer_model", std::string());
                    sp.variant = m.value("printer_variant", std::string());
                    if (m.contains("nozzle_diameter") && m["nozzle_diameter"].is_array() && !m["nozzle_diameter"].empty())
                    {
                        const json &nd0 = m["nozzle_diameter"][0];
                        sp.nozzle = nd0.is_string() ? std::atof(nd0.get<std::string>().c_str()) : nd0.is_number() ? nd0.get<double>() : 0.;
                    }
                    if (sp.nozzle <= 0. && !sp.variant.empty())
                        sp.nozzle = std::atof(sp.variant.c_str());
                    if (!sp.name.empty() && !sp.model.empty())
                        list.push_back(sp);
                }
            } catch (const std::exception &e) {
                BOOST_LOG_TRIVIAL(warning) << "MiniMe bridge: printer list of " << vendor << ": " << e.what();
            }
        }
    } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(warning) << "MiniMe bridge: printer list: " << e.what();
    }
    return list;
}

json tool_set_printer(const json &args)
{
    const std::string query  = lower(str(args, "printer", ""));
    const double      nozzle = num(args, "nozzle", 0.);
    const bool        list   = args.value("list", false);
    return on_gui([query, nozzle, list]() -> json {
        PresetBundle *pb = wxGetApp().preset_bundle;
        auto norm = [](std::string s) {
            s = lower(s);
            for (char &c : s)
                if (c == '-' || c == '_')
                    c = ' ';
            return s;
        };
        std::vector<std::string> words;
        {
            std::string q = norm(query), w;
            for (char c : q + " ") {
                if (c == ' ' || c == '\t') {
                    if (!w.empty())
                        words.push_back(w);
                    w.clear();
                } else
                    w += c;
            }
        }
        // the shipped printers of every brand, and the user's own printer presets
        struct Found { std::string vendor, name, model, variant; double nozzle; bool user; };
        std::vector<Found> all;
        for (const ShippedPrinter &sp : shipped_printers())
            all.push_back({sp.vendor, sp.name, sp.model, sp.variant, sp.nozzle, false});
        for (const Preset &pr : pb->printers.get_presets())
            if (pr.is_user() && !pr.is_default && pr.printer_technology() == ptFFF) {
                const auto *nd = pr.config.option<ConfigOptionFloats>("nozzle_diameter");
                all.push_back({"user", pr.name, pr.name, "", nd && !nd->values.empty() ? nd->values.front() : 0., true});
            }
        std::vector<Found> found;
        for (const Found &f : all) {
            const std::string hay = norm(f.vendor + " " + f.name);
            bool ok = true;
            for (const std::string &w : words)
                ok = ok && hay.find(w) != std::string::npos;
            if (ok && nozzle > 0.)
                ok = std::abs(f.nozzle - nozzle) < 0.01;
            if (ok)
                found.push_back(f);
        }
        if (words.empty() && !list)
            throw ToolError("give 'printer' (brand and/or model, e.g. \"Anycubic Kobra 3\"), or list=true with a brand to see its printers");
        if (list) {
            std::map<std::string, std::set<std::string>> by_vendor;
            for (const Found &f : found)
                by_vendor[f.vendor].insert(f.name);
            json   out = json::object();
            size_t n   = 0;
            for (const auto &[v, names] : by_vendor)
                for (const std::string &nm : names)
                    if (n++ < 150)
                        out[v].push_back(nm);
            json j{{"printers", out}, {"count", found.size()}};
            if (found.size() > 150)
                j["note"] = "only the first 150 are listed: add the brand or model to 'printer'";
            return j;
        }
        if (found.empty())
            throw ToolError("no printer profile matches '" + query + "'. Try the brand alone with list=true (e.g. printer=\"Anycubic\", "
                            "list=true). For a printer MiniMe has no profile for, the user can copy a similar printer's profile and change "
                            "its bed size and start G-code in the printer settings.");
        // an exact name wins; else one model, with its 0.4 mm nozzle unless another was asked
        const Found *pick = nullptr;
        for (const Found &f : found)
            if (norm(f.name) == norm(query))
                pick = &f;
        if (pick == nullptr) {
            // "Kobra 3" is the Kobra 3, not also the Kobra 3 Max: a model named exactly as asked (with or without the brand) wins
            {
                auto strip_brand = [&](const std::string &text, const std::string &vendor) {
                    std::string t = norm(text), v = norm(vendor) + " ";
                    return t.rfind(v, 0) == 0 ? t.substr(v.size()) : t;
                };
                std::vector<Found> exact;
                for (const Found &f : found)
                    if (strip_brand(f.model, f.vendor) == strip_brand(query, f.vendor))
                        exact.push_back(f);
                if (!exact.empty())
                    found = exact;
            }
            std::set<std::string> models;
            for (const Found &f : found)
                models.insert(f.vendor + "/" + f.model);
            if (models.size() > 1) {
                json names = json::array();
                for (const Found &f : found)
                    if (names.size() < 40)
                        names.push_back(f.name);
                throw ToolError("'" + query + "' matches " + std::to_string(models.size()) + " printers; give the full name, e.g. one of: " +
                                names.dump());
            }
            for (const Found &f : found)
                if (pick == nullptr || std::abs(f.nozzle - 0.4) < 0.01)
                    pick = &f;
        }
        const std::string name = pick->name;
        if (pb->printers.get_edited_preset().name != name) {
            if (wxGetApp().has_current_preset_changes()) {
                const std::string unsaved = unsaved_settings_text();
                if (!s_adjusted_on_load.empty() && unsaved == s_adjusted_on_load) {
                    // only what MiniMe itself changed when the last set_printer loaded that printer (no edits since): drop it
                    for (Tab *tab : wxGetApp().tabs_list)
                        if (tab != nullptr && tab->current_preset_is_dirty() && tab->get_presets() != nullptr)
                            tab->get_presets()->discard_current_changes();
                } else
                    throw ToolError("these settings have unsaved changes: " + unsaved + ". Switching printers would ask the user what to "
                                    "do with them: ask the user to save or discard them first.");
            }
            if (pb->printers.find_preset(name, false) == nullptr && !pick->user) {
                // a brand not added yet: add it as the setup wizard does
                if (wxGetApp().preset_updater == nullptr || !wxGetApp().preset_updater->install_bundles_rsrc({pick->vendor}, false))
                    throw ToolError("could not add " + pick->vendor + "'s printer profiles");
                wxGetApp().app_config->set_variant(pick->vendor, pick->model, pick->variant, true);
                auto loaded = pb->load_presets(*wxGetApp().app_config, ForwardCompatibilitySubstitutionRule::EnableSilentDisableSystem,
                                               {pick->model, pick->variant, std::string(), std::string()});
                if (!loaded.second.empty())
                    BOOST_LOG_TRIVIAL(warning) << "MiniMe bridge: loading " << pick->vendor << ": " << loaded.second;
                wxGetApp().load_current_presets();
                if (pb->printers.find_preset(name, false) == nullptr)
                    throw ToolError(pick->vendor + "'s profiles were added but '" + name + "' did not load" +
                                    (loaded.second.empty() ? std::string() : ": " + loaded.second));
            }
            if (pb->printers.get_edited_preset().name != name) {
                Tab *tab = wxGetApp().get_tab(Preset::TYPE_PRINTER);
                if (tab == nullptr)
                    throw ToolError("the printer settings are not available");
                tab->select_preset(name);
            }
            if (pb->printers.get_edited_preset().name != name)
                throw ToolError("MiniMe did not switch to '" + name + "'");
            // a profile MiniMe adjusts as it loads it (printers with several nozzles) shows as modified right away
            s_adjusted_on_load = wxGetApp().has_current_preset_changes() ? unsaved_settings_text() : std::string();
        }
        Preset                   &pr  = pb->printers.get_edited_preset();
        const DynamicPrintConfig &cfg = pr.config;
        BoundingBoxf              bed(cfg.option<ConfigOptionPoints>("printable_area")->values);
        json                      filaments = json::array();
        for (const std::string &f : pb->filament_presets)
            filaments.push_back(f);
        const auto *host = cfg.option<ConfigOptionString>("print_host");
        json j{{"printer", pr.name},
               {"brand", pr.vendor ? pr.vendor->name : std::string("user preset")},
               {"nozzle_mm", cfg.option<ConfigOptionFloats>("nozzle_diameter")->values},
               {"bed_mm", json::array({r2(bed.size().x()), r2(bed.size().y())})},
               {"bed_center_on_plate_mm", json::array({r2(bed.center().x()), r2(bed.center().y())})},
               {"max_height_mm", cfg.opt_float("printable_height")},
               {"gcode_flavor", cfg.opt_serialize("gcode_flavor")},
               {"process", pb->prints.get_edited_preset().name},
               {"filaments", filaments}};
        if (!s_adjusted_on_load.empty() && s_adjusted_on_load == unsaved_settings_text())
            j["adjusted_on_load"] = "MiniMe adjusted these settings when it loaded this printer (they show as modified): " + s_adjusted_on_load;
        if (pr.is_bbl_vendor_preset(pb))
            j["how_to_print"] = "the Print button sends the plate through Bambu Connect";
        else if (host && !host->value.empty())
            j["how_to_print"] = "the Print button uploads the G-code to " + host->value;
        else
            j["how_to_print"] = "the Print button saves a G-code file for the printer's USB stick or SD card; to print over the network "
                                "(OctoPrint, Klipper/Moonraker, PrusaLink, Duet) the user enters the printer's address with the connection "
                                "button next to the printer";
        return j;
    });
}

// ---------------------------------------------------------------------------------------------------------------------
// height ranges: other settings (layer height, infill, walls...) for a band of an object's height

json tool_height_range(const json &args)
{
    return on_gui([args]() -> json {
        Plater                   *p       = plater();
        const int                 obj_idx = find_object(args);
        ModelObject              *mo      = p->model().objects[obj_idx];
        PresetBundle             *pb      = wxGetApp().preset_bundle;
        const DynamicPrintConfig &proc    = pb->prints.get_edited_preset().config;
        const DynamicPrintConfig &printer = pb->printers.get_edited_preset().config;
        const std::string         action  = lower(str(args, "action", "set"));
        auto                     &ranges  = mo->layer_config_ranges;
        const BoundingBoxf3       bb      = mo->instance_bounding_box(0);
        const double              height  = bb.max.z() - bb.min.z();
        auto mm = [](double v) {
            std::ostringstream o;
            o << r2(v);
            return o.str();
        };
        auto same = [](const t_layer_height_range &a, double from, double to) {
            return std::abs(a.first - from) < 0.011 && std::abs(a.second - to) < 0.011;
        };
        if (action != "set" && action != "delete" && action != "clear")
            throw ToolError("'action' is set, delete or clear");
        if (action == "clear" && ranges.empty())
            throw ToolError("'" + mo->name + "' has no height ranges");

        double from = 0., to = 0.;
        DynamicPrintConfig changes;
        if (action != "clear") {
            from = num(args, "from_mm", -1.);
            to   = num(args, "to_mm", -1.);
            if (from < 0. || to <= from)
                throw ToolError("give from_mm and to_mm (heights above the plate, from < to); the object is " + mm(height) + " mm tall");
        }
        if (action == "set") {
            if (from >= height)
                throw ToolError("from_mm is above the object (it is " + mm(height) + " mm tall)");
            to = std::min(to, height);
            for (const auto &[r, cfg] : ranges)
                if (!same(r, from, to) && r.first < to - 1e-4 && from < r.second - 1e-4)
                    throw ToolError("it overlaps the height range " + mm(r.first) + "-" + mm(r.second) + " mm; change or delete that one first");
            ConfigSubstitutionContext ctx(ForwardCompatibilitySubstitutionRule::Disable);
            json values = args.contains("values") && args["values"].is_object() ? args["values"] : json::object();
            if (args.contains("layer_height_mm"))
                values["layer_height"] = args["layer_height_mm"];
            if (values.empty())
                throw ToolError("give layer_height_mm and/or 'values' (process settings for this band, e.g. {\"sparse_infill_density\": \"5%\"})");
            for (const auto &[key, value] : values.items()) {
                if (print_config_def.get(key) == nullptr)
                    throw ToolError("unknown setting '" + key + "' (find_settings finds the right key)");
                if (!proc.has(key))
                    throw ToolError("'" + key + "' is not a process setting");
                try {
                    changes.set_deserialize(key, value_text(value), ctx);
                } catch (const std::exception &e) {
                    throw ToolError("bad value for '" + key + "': " + e.what());
                }
            }
            if (changes.has("layer_height")) {
                const double lh   = changes.opt_float("layer_height");
                const double lmin = printer.opt_float_nullable("min_layer_height", 0);
                double       lmax = printer.opt_float_nullable("max_layer_height", 0);
                if (lmax < EPSILON)
                    lmax = 0.75 * printer.opt_float_nullable("nozzle_diameter", 0);
                if (lh < lmin - 1e-6 || lh > lmax + 1e-6)
                    throw ToolError("this printer prints layers from " + mm(lmin) + " to " + mm(lmax) + " mm");
            }
        }
        std::map<t_layer_height_range, ModelConfig>::iterator found = ranges.end();
        if (action != "clear")
            found = std::find_if(ranges.begin(), ranges.end(), [&](const auto &r) { return same(r.first, from, to); });
        if (action == "delete" && found == ranges.end())
            throw ToolError("'" + mo->name + "' has no height range " + mm(from) + "-" + mm(to) + " mm (get_scene lists them)");

        close_gizmo();
        Plater::TakeSnapshot snapshot(p, "Claude: height ranges of " + mo->name);
        json result;
        if (action == "clear") {
            ranges.clear();
            result["done"] = "all height ranges of '" + mo->name + "' removed";
        } else if (action == "delete") {
            ranges.erase(found);
            result["done"] = "height range removed";
        } else {
            const bool           fresh = found == ranges.end();
            t_layer_height_range key   = fresh ? t_layer_height_range{from, to} : found->first;
            ModelConfig         &cfg   = ranges[key];
            if (fresh)
                cfg.assign_config(wxGetApp().obj_list()->get_default_layer_config(obj_idx));
            for (const std::string &k : changes.keys())
                cfg.set_key_value(k, changes.option(k)->clone());
            result["done"] = fresh ? "height range added" : "height range changed";
        }
        // the object list shows the ranges under the object
        ObjectList *ol = wxGetApp().obj_list();
        if (wxDataViewItem obj_item = ol->GetModel()->GetItemById(obj_idx); obj_item.IsOk()) {
            if (wxDataViewItem root = ol->GetModel()->GetLayerRootItem(obj_item); root.IsOk())
                ol->GetModel()->Delete(root);
            if (!ranges.empty())
                ol->add_layer_root_item(obj_item);
        }
        p->changed_object(obj_idx);
        p->set_plater_dirty(true);

        json list = json::array();
        for (const auto &[r, cfg] : ranges) {
            json jr = {{"z_mm", json::array({r2(r.first), r2(r.second)})}};
            for (const std::string &k : cfg.keys())
                if (k != "extruder")
                    jr[k] = cfg.opt_serialize(k);
            list.push_back(jr);
        }
        result["object"]        = mo->name;
        result["height_ranges"] = list;
        result["note"] = "heights are above the plate; slice and use layers to check the layer heights. Objects printed together "
                         "keep their filament changes on the same layers only with the same ranges: give them the same ones.";
        return result;
    });
}

json tool_pricing(const json &args)
{
    return on_gui([args]() -> json {
        json              data   = Pricing::load();
        const std::string action = lower(str(args, "action", "get"));
        json              out    = json::object();
        if (action != "get") {
            out = Pricing::apply_change(data, args);
            Pricing::refresh_window();
        }
        json filaments = json::array();
        for (json f : data["filaments"]) {
            const double kg = f.value("spool_kg", 0.);
            f["price_kg"]   = kg > 0. ? r2(f.value("paid", 0.) / kg) : 0.;
            filaments.push_back(f);
        }
        out["config"]    = data["config"];
        out["filaments"] = filaments;
        // which list filament each MiniMe filament uses
        json slots = json::array();
        PresetBundle *pb = wxGetApp().preset_bundle;
        for (size_t i = 0; i < pb->filament_presets.size(); ++i) {
            const std::string key = Pricing::slot_key(int(i) + 1);
            json s = {{"filament", int(i) + 1}, {"preset", pb->filament_presets[i]}};
            if (data["slots"].contains(key))
                s["assigned"] = data["slots"][key];
            slots.push_back(s);
        }
        out["minime_filaments"] = slots;
        return out;
    });
}

// ---------------------------------------------------------------------------------------------------------------------
// what the user did in MiniMe between Claude's calls (undo steps that are not Claude's)

size_t s_seen_time   = 0;
size_t s_seen_active = 0;
bool   s_seen        = false;

json user_changes()
{
    json out = json::array();
    if (!s_seen)
        return out;
    const UndoRedo::Stack &st = plater()->undo_redo_stack_main();
    for (const UndoRedo::Snapshot &snap : st.snapshots())
        if (snap.timestamp > s_seen_time && !snap.name.empty() && snap.name.rfind("Claude", 0) != 0 && snap.name.rfind("Internal", 0) != 0)
            out.push_back(snap.name);
    if (out.empty() && st.active_snapshot_time() != s_seen_active)
        out.push_back("undo or redo");
    return out;
}

void mark_seen()
{
    const UndoRedo::Stack &st = plater()->undo_redo_stack_main();
    for (const UndoRedo::Snapshot &snap : st.snapshots())
        s_seen_time = std::max(s_seen_time, snap.timestamp);
    s_seen_active = st.active_snapshot_time();
    s_seen        = true;
}

// ---------------------------------------------------------------------------------------------------------------------
// the crash backup

// What an object is made of: its parts, their meshes, types and places. When it changes, MiniMe's crash backup must save the
// object's meshes again; the tools change parts directly, and a backup with old meshes under a new part list mixed parts up
// when MiniMe restored it after a crash.
std::map<size_t, size_t> object_fingerprints()
{
    std::map<size_t, size_t> out;
    for (const ModelObject *mo : plater()->model().objects) {
        size_t h = std::hash<size_t>()(mo->volumes.size());
        auto   mix = [&h](size_t v) { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); };
        for (const ModelVolume *mv : mo->volumes) {
            mix(mv->id().id);
            mix(size_t(&mv->mesh()));
            mix(mv->mesh().its.indices.size());
            mix(size_t(mv->type()));
            const Transform3d &m = mv->get_matrix();
            for (int k = 0; k < 16; ++k)
                mix(std::hash<double>()(std::round(m.data()[k] * 1e6)));
        }
        out[mo->id().id] = h;
    }
    return out;
}

void save_changed_for_backup(const std::map<size_t, size_t> &before)
{
    const std::map<size_t, size_t> after = object_fingerprints();
    bool any = false;
    for (ModelObject *mo : plater()->model().objects) {
        const auto b = before.find(mo->id().id);
        const auto a = after.find(mo->id().id);
        if (a != after.end() && (b == before.end() || b->second != a->second)) {
            Slic3r::save_object_mesh(*mo);
            any = true;
        }
    }
    if (any || before.size() != after.size())
        Slic3r::backup_soon();
}

// parts that share an id inside one object (made by copies in older versions): the slicer cannot tell them apart
json duplicate_part_ids()
{
    json out = json::array();
    for (const ModelObject *mo : plater()->model().objects) {
        std::set<size_t> seen;
        for (const ModelVolume *mv : mo->volumes)
            if (!seen.insert(mv->id().id).second) {
                out.push_back(mo->name);
                break;
            }
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------------------------
// the tool list

const std::vector<Tool> &tools()
{
    static const std::string OBJ = R"J({"type": ["integer", "string"], "description": "the object: its index (0, 1, ...) or its name, as get_scene lists them"})J";
    static const std::vector<Tool> list = [] {
        std::vector<Tool> l;
        auto add = [&l](const char *name, const char *description, std::string schema, std::function<json(const json &)> run) {
            for (size_t pos; (pos = schema.find("$OBJ")) != std::string::npos;)
                schema.replace(pos, 4, OBJ);
            l.push_back(Tool{name, description, json::parse(schema), std::move(run)});
        };
        add("get_scene",
            "What is in MiniMe now: the filaments (number, colour, type), plates (support zones, filament changes at heights), objects "
            "with position, size, rotation, scale, filament, setting overrides and height ranges, and every part of every object with its "
            "type, filament, box and z range on the plate, painted filaments (with their z range) and mesh errors. Call this first, and "
            "again after changes to check them.",
            R"J({"type": "object", "properties": {
                "summary": {"type": "boolean", "description": "one line per object (plate, box, parts by type, holes without a support blocker, warnings) - for big projects"},
                "objects": {"type": "array", "items": {"type": ["integer", "string"]}, "description": "only these objects"},
                "plate": {"type": "integer", "description": "only the objects on this plate"}}})J", tool_get_scene);
        add("render_view", "A picture of MiniMe's 3D view or of the sliced preview (toolpaths, supports) as MiniMe draws it. Use it to check results.",
            R"J({"type": "object", "properties": {
                "view": {"type": "string", "enum": ["iso", "top", "bottom", "front", "rear", "left", "right", "keep"], "description": "camera direction; keep = as the user left it"},
                "screen": {"type": "string", "enum": ["3d", "preview", "keep"], "description": "3d = the models; preview = the sliced result"},
                "fit": {"type": "string", "enum": ["plate", "objects", "keep"]},
                "max_width": {"type": "integer", "description": "image width limit in pixels, default 1280"},
                "zoom_box_on_plate_mm": {"type": "array", "items": {"type": "number"}, "description": "[x_min, y_min, x_max, y_max]: a close look at that area of the current plate"},
                "show_popups": {"type": "boolean", "description": "include MiniMe's notification popups (default false: they are left out so they cover nothing)"}}})J",
            tool_render_view);
        add("slice",
            "Slices the current plate (as the Slice button does), waits for it and returns print time, support print time, filament, "
            "warnings and the support report per object. One call waits at most about 45 s: a heavy plate answers 'still "
            "slicing' with the percent and step; call slice again for the same plate to keep waiting (it does not start over).",
            R"J({"type": "object", "properties": {
                "plate": {"type": "integer", "description": "plate to make current first"},
                "wait_seconds": {"type": "integer", "description": "how long this call waits, at most 45"}}})J",
            tool_slice);
        add("support_report", "The last tree support summary per object: branches on the plate, on painted tops, in no-support zones, thinned trunks.",
            R"J({"type": "object", "properties": {}})J", tool_support_report);
        add("find_settings", "Finds setting keys whose key, label or category contains a word, with their current values.",
            R"J({"type": "object", "properties": {"query": {"type": "string"}, "limit": {"type": "integer"}}, "required": ["query"]})J", tool_find_settings);
        add("get_settings", "Values, meaning, choices and limits of settings; with 'object', that object's override wins.",
            R"J({"type": "object", "properties": {"keys": {"type": "array", "items": {"type": "string"}}, "object": $OBJ}, "required": ["keys"]})J",
            tool_get_settings);
        add("set_settings",
            "Changes process settings: for the whole project (the edited process preset, not saved), or with 'object' as overrides of "
            "that object only (one undo step). Values are checked first; nothing changes if one is wrong. Returns the old values.",
            R"J({"type": "object", "properties": {
                "values": {"type": "object", "description": "setting key -> value, e.g. {\"enable_support\": true, \"support_type\": \"tree(auto)\"}"},
                "object": $OBJ}, "required": ["values"]})J",
            tool_set_settings);
        add("transform_object", "Moves, turns, scales or renames an object instance, also onto another plate or a new one (one undo step). It is "
            "then dropped onto the plate.",
            R"J({"type": "object", "properties": {
                "object": $OBJ,
                "instance": {"type": "integer"},
                "center_on_plate_mm": {"type": "array", "items": {"type": "number"}, "description": "[x, y]: put the middle of the object here"},
                "plate": {"type": "integer", "description": "move it to this plate (the plate count = a new plate): at center_on_plate_mm, else the plate's middle or the nearest free spot"},
                "name": {"type": "string", "description": "rename the object (made unique)"},
                "align_to_plate": {"type": "string", "enum": ["front_left", "front_right", "back_left", "back_right", "front", "back", "left", "right", "center"], "description": "put it against that corner / edge of the printable area (after turning), margin_mm away"},
                "margin_mm": {"type": "number", "description": "with align_to_plate, default 1"},
                "move_by_mm": {"type": "array", "items": {"type": "number"}, "description": "[x, y] or [x, y, z]"},
                "rotation_deg": {"type": "array", "items": {"type": "number"}, "description": "absolute [x, y, z] rotation"},
                "rotate_z_by_deg": {"type": "number"},
                "scale": {"type": ["number", "array"], "description": "factor (1 = as it is) or [x, y, z]"}}, "required": ["object"]})J",
            tool_transform_object);
        add("paint_supports",
            "Paints support paint on an object's surface by a rule (one undo step): enforce = supports here, block = no supports here, "
            "stand_here = other objects' tree supports may stand on this surface (yellow), erase = remove support paint. "
            "The rule picks the triangles: which way they face, their height and an area of the plate.",
            R"J({"type": "object", "properties": {
                "object": $OBJ,
                "paint": {"type": "string", "enum": ["enforce", "block", "stand_here", "erase"]},
                "facing": {"type": "string", "enum": ["up", "down", "side", "any"], "description": "up = top surfaces, down = overhangs and bottoms"},
                "within_deg": {"type": "number", "description": "how far from straight up/down a surface may tilt (default 15 up, 50 down)"},
                "z_min_mm": {"type": "number"},
                "z_max_mm": {"type": "number"},
                "box_on_plate_mm": {"type": "array", "items": {"type": "number"}, "description": "[x_min, y_min, x_max, y_max]"},
                "first_clear": {"type": "string", "enum": ["none", "same", "all"], "description": "same = remove this paint everywhere on the object first; all = remove all support paint first"},
                "instance": {"type": "integer", "description": "instance whose position the heights and box refer to"}}, "required": ["object", "paint"]})J",
            tool_paint_supports);
        add("support_zone",
            "Paints the plate (one undo step): no_supports = tree supports may not stand there (red); supports_only_here = they may stand "
            "only there (green). Add or remove a rectangle, a circle or the outline under an object, or clear the zone.",
            R"J({"type": "object", "properties": {
                "zone": {"type": "string", "enum": ["no_supports", "supports_only_here"]},
                "action": {"type": "string", "enum": ["add", "remove", "clear"]},
                "rect_mm": {"type": "array", "items": {"type": "number"}, "description": "[x_min, y_min, x_max, y_max] on the plate"},
                "circle_mm": {"type": "array", "items": {"type": "number"}, "description": "[x, y, radius] on the plate"},
                "under_object": $OBJ,
                "margin_mm": {"type": "number", "description": "with under_object: grow the outline by this much (default 2)"},
                "plate": {"type": "integer"}}, "required": ["zone"]})J",
            tool_support_zone);
        add("cut_object",
            "Cuts an object with a flat horizontal cut at a height (one undo step). Color and support paint stay on the pieces. With "
            "result=parts_in_place the pieces stay in place as parts of the same object (to give a layer band its own filament). Only "
            "flat horizontal cuts: for angled, curved or shaped cuts and connectors the user uses the Cut tool.",
            R"J({"type": "object", "properties": {
                "object": $OBJ,
                "height_mm": {"type": "number", "description": "height above the plate"},
                "keep": {"type": "string", "enum": ["both", "upper", "lower"]},
                "flip_upper": {"type": "boolean", "description": "turn the upper part over so it stands on the cut face"},
                "result": {"type": "string", "enum": ["objects", "parts_in_place"], "description": "objects (default) = separate objects set on the plate; parts_in_place = both pieces stay where they are, as parts of one object"},
                "instance": {"type": "integer"}}, "required": ["object", "height_mm"]})J",
            tool_cut_object);
        add("add_model", "Adds the objects of an .stl or .obj file to the current plate (one undo step). It never replaces the project.",
            R"J({"type": "object", "properties": {"path": {"type": "string", "description": "full path of the file on this computer"}}, "required": ["path"]})J",
            tool_add_model);
        add("select_plate", "Makes a plate the current one.", R"J({"type": "object", "properties": {"plate": {"type": "integer"}}, "required": ["plate"]})J",
            tool_select_plate);
        add("undo", "Undoes (or with redo=true, redoes) the last steps in MiniMe, including the user's own.",
            R"J({"type": "object", "properties": {"steps": {"type": "integer"}, "redo": {"type": "boolean"}}})J", tool_undo);
        add("layers",
            "After slice: what the current plate prints layer by layer - the filaments of each layer in print order (runs of equal layers "
            "grouped), the number of filament changes, layers per filament and filament changes at heights. Use it instead of pictures to "
            "check colors per layer and to count filament changes.",
            R"J({"type": "object", "properties": {"max_rows": {"type": "integer", "description": "most rows to return, default 80"}}})J", tool_layers);
        add("set_filament",
            "Sets the filament of an object or of one part (one undo step). Setting the object's filament also sets its parts to it; set "
            "parts after that. A part with filament 0 follows the object. Painted areas keep their paint.",
            R"J({"type": "object", "properties": {"object": $OBJ, "part": {"type": ["integer", "string"], "description": "part index or name (get_scene lists them); leave out for the whole object"},
                "filament": {"type": "integer", "description": "filament number, 1-based as in MiniMe"}}, "required": ["object", "filament"]})J", tool_set_filament);
        add("set_filament_colour",
            "Sets the colour of a filament slot, as the user's Filament look window does: one colour (solid; #RRGGBBAA for a translucent "
            "one), 2 to 4 for a gradient (changes along the spool) or a multi-color (dual / tri-color) filament, and an optional glow "
            "colour. It changes what the plate shows and the filament list, not the filament profile. Use it to match the colours the "
            "user wants (e.g. from a picture), then set_filament / paint_color to put them on the model.",
            R"J({"type": "object", "properties": {
                "filament": {"type": "integer", "description": "filament number, 1-based as in MiniMe"},
                "colours": {"type": "array", "items": {"type": "string"}, "description": "#RRGGBB or #RRGGBBAA, 1 to 4"},
                "style": {"type": "string", "enum": ["solid", "gradient", "multi"], "description": "default solid for one colour, gradient for more"},
                "glow": {"type": "string", "description": "glow-in-the-dark colour #RRGGBB, \"\" for none; leave out to keep"}},
                "required": ["filament", "colours"]})J",
            tool_set_filament_colour);
        add("mix_filaments",
            "Adds a mixed filament (as the sidebar's add mixed filament): a new filament number whose colour comes from printing two or "
            "more real filaments in alternating layers, e.g. 50 % red + 50 % yellow for an orange look. Then set_filament or paint_color "
            "it like any filament.",
            R"J({"type": "object", "properties": {
                "filaments": {"type": "array", "items": {"type": "integer"}, "description": "real filament numbers to mix, 2 or more"},
                "percent": {"type": "array", "items": {"type": "number"}, "description": "share of each, adding up to 100; default even"}},
                "required": ["filaments"]})J",
            tool_mix_filaments);
        if (std::getenv("MINIME_BRIDGE_TEST") != nullptr)
            add("test_filament_look", "Test only: opens the Filament look window and clicks through it.",
                R"J({"type": "object", "properties": {"filament": {"type": "integer"}}})J", tool_test_filament_look);
        add("layer_gcode",
            "Pauses and custom G-code at a layer of the current plate, as the preview's layer slider adds them (one undo step): "
            "add_pause stops the printer before that layer (to insert magnets, nuts, a label...), add_gcode runs G-code there, remove "
            "takes one away, list shows them. Give 'layer' (1-based, from the slice; the action runs before that layer prints) or "
            "'height_mm'. Slice again afterwards so the G-code has it.",
            R"J({"type": "object", "properties": {
                "action": {"type": "string", "enum": ["list", "add_pause", "add_gcode", "remove"]},
                "layer": {"type": "integer", "description": "layer number, 1 = first layer"},
                "height_mm": {"type": "number"},
                "gcode": {"type": "string", "description": "add_gcode: the G-code text"}}, "required": ["action"]})J",
            tool_layer_gcode);
        add("assemble_objects",
            "Joins several objects into one object with several parts, keeping every part where it is (one undo step). Put the pieces in "
            "place first (transform_object), then assemble; inside one object, parts can sit at any height (move_part).",
            R"J({"type": "object", "properties": {"objects": {"type": "array", "items": {"type": ["integer", "string"]}, "description": "objects to join (index or name), at least two"}}, "required": ["objects"]})J",
            tool_assemble);
        add("move_part",
            "Moves (or resizes) one part inside an object (one undo step): put its bottom at a height, its middle at a place on the plate, "
            "or move it by an amount. The object as a whole stays on the plate.",
            R"J({"type": "object", "properties": {"object": $OBJ, "part": {"type": ["integer", "string"]},
                "bottom_z_mm": {"type": "number", "description": "height of the part's bottom above the plate"},
                "center_on_plate_mm": {"type": "array", "items": {"type": "number"}, "description": "[x, y]"},
                "move_by_mm": {"type": "array", "items": {"type": "number"}, "description": "[x, y] or [x, y, z]"},
                "size_mm": {"type": "array", "items": {"type": "number"}, "description": "[x, y, z] new size; 0 keeps that size"}}, "required": ["object", "part"]})J",
            tool_move_part);
        add("delete", "Deletes an object, or with 'part' one part of it, or with 'parts' several parts at once, or with 'objects' several "
            "whole objects at once (one undo step). Object indices change after an object is deleted: address objects by name.",
            R"J({"type": "object", "properties": {"object": $OBJ, "part": {"type": ["integer", "string"]},
                "parts": {"type": "array", "items": {"type": ["integer", "string"]}, "description": "several parts (index or name)"},
                "objects": {"type": "array", "items": {"type": ["integer", "string"]}, "description": "several whole objects (index or name), instead of 'object'"}}})J", tool_delete);
        add("duplicate_object",
            "Copies an object with all its parts, filaments, paint and settings (one undo step), onto the same plate or another one "
            "(plate index), at a place or the nearest free spot. Use it to try a new version without losing the current one, or to "
            "fill a plate with many copies in one step (centers_on_plate_mm: one copy per [x, y]; or copies: a number at free spots).",
            R"J({"type": "object", "properties": {"object": $OBJ,
                "plate": {"type": "integer", "description": "plate index for the copy; the next number (the plate count) adds a new plate; default the original's plate"},
                "center_on_plate_mm": {"type": "array", "items": {"type": "number"}, "description": "[x, y] on that plate; default the nearest free spot"},
                "centers_on_plate_mm": {"type": "array", "items": {"type": "array", "items": {"type": "number"}}, "description": "many copies: one per [x, y] on that plate"},
                "copies": {"type": "integer", "description": "many copies, each at the nearest free spot"},
                "name": {"type": "string"}}, "required": ["object"]})J",
            tool_duplicate_object);
        add("mirror",
            "Mirrors an object, or one part of it in place (e.g. reversed text), along a plate axis (one undo step). x flips left-right, "
            "y front-back, z upside down.",
            R"J({"type": "object", "properties": {"object": $OBJ, "part": {"type": ["integer", "string"], "description": "only this part; leave out for the whole object"},
                "axis": {"type": "string", "enum": ["x", "y", "z"]}}, "required": ["object", "axis"]})J",
            tool_mirror);
        add("copy_parts",
            "Copies parts (solid, negative or modifier, with filament, paint and settings) within an object or into another object "
            "(one undo step), optionally mirrored across a plane and/or moved. Use it to make one side match the other: e.g. "
            "mirror across z at the middle height, or across y at a plate y, then move_by_mm.",
            R"J({"type": "object", "properties": {"object": $OBJ,
                "parts": {"type": "array", "items": {"type": ["integer", "string"]}, "description": "parts of 'object' to copy (index or name)"},
                "to_object": {"type": ["integer", "string"], "description": "the object to put the copies in; default the same object"},
                "mirror": {"type": "object", "description": "{'axis': 'x'|'y'|'z', 'at_mm': plate x / plate y / height of the mirror plane}"},
                "move_by_mm": {"type": "array", "items": {"type": "number"}, "description": "[x, y] or [x, y, z], after the mirror"}}, "required": ["object", "parts"]})J",
            tool_copy_parts);
        add("add_part",
            "Adds a part (or a modifier or a negative part) to an object at an exact place (one undo step): a box, a rounded box, a "
            "cylinder, a tube (ring), a cone, a sphere, a polygon (any flat outline), text in a font (raised, or engraved as a negative "
            "part), a hull (the convex 3D solid around points: wedges, ramps, angled cutters) or a mesh (any closed solid from "
            "points and triangles), a slab with the outline of an object or part at a height (optionally inset), or an .stl/.obj "
            "file; tilt_deg turns it. Types: part, negative (cuts), modifier, support_blocker, support_enforcer. Give parts a "
            "filament. Use this to make a core, a plate or a backing in another color instead of writing files. With 'parts', adds "
            "several in one undo step (e.g. boxes, pins and their holes).",
            R"J({"type": "object", "properties": {"object": $OBJ,
                "shape": {"type": "string", "enum": ["box", "rounded_box", "cylinder", "tube", "cone", "sphere", "polygon", "text", "hull", "mesh", "outline", "file"]},
                "triangles": {"type": "array", "items": {"type": "array", "items": {"type": "integer"}}, "description": "mesh: [[a, b, c], ...] indexes into points_mm, a closed solid"},
                "tilt_deg": {"type": "array", "items": {"type": "number"}, "description": "turn the shape about its middle: [around x, around y] degrees (angled cuts, chamfers)"},
                "keep_position": {"type": "boolean", "description": "with tilt_deg: do not set the bottom back to bottom_z_mm"},
                "type": {"type": "string", "enum": ["part", "modifier", "negative", "support_blocker", "support_enforcer"], "description": "support_blocker / support_enforcer: no supports / supports inside this shape (e.g. a cylinder in a sealed magnet pocket)"},
                "size_mm": {"type": "array", "items": {"type": "number"}, "description": "box/rounded_box: [x, y, z]; cylinder: [diameter, height]; tube (a ring, e.g. a keyring loop): [outer d, inner d, height]; cone: [bottom d, top d (0 = point), height]; sphere: [d]"},
                "points_mm": {"type": "array", "items": {"type": "array", "items": {"type": "number"}}, "description": "polygon: [[x, y], ...] corners around (0, 0), then height_mm thick; hull / mesh: [[x, y, z], ...] around (0, 0) at bottom_z_mm - hull makes the convex solid around them (wedges, ramps, angled cutters)"},
                "text": {"type": "string", "description": "text: the letters (a line break for more lines)"},
                "font": {"type": "string", "description": "text: font name (list_fonts) or a .ttf/.otf file; default a bold sans font"},
                "text_height_mm": {"type": "number", "description": "text: height of the whole text block (default 8)"},
                "rotate_deg": {"type": "number", "description": "turn the shape about its middle, around z"},
                "mirror": {"type": "boolean", "description": "flip left-right (text or a logo on a face printed face down)"},
                "corner_radius_mm": {"type": "number", "description": "rounded_box corners"},
                "outline_of": {"type": ["integer", "string"], "description": "outline: the object to take the outline from (default: this object)"},
                "outline_part": {"type": ["integer", "string"], "description": "outline: only this part of it"},
                "outline_at_z_mm": {"type": "number", "description": "outline: the height to take it at (default: the middle of the part, or of the object)"},
                "inset_mm": {"type": "number", "description": "outline: shrink it by this much (negative grows it)"},
                "height_mm": {"type": "number", "description": "outline, polygon, text: thickness"},
                "path": {"type": "string", "description": "file: an .stl or .obj"},
                "center_on_plate_mm": {"type": "array", "items": {"type": "number"}, "description": "[x, y]; default the object's middle (outline: where it is)"},
                "bottom_z_mm": {"type": "number", "description": "height of its bottom, default 0"},
                "filament": {"type": "integer"},
                "name": {"type": "string"},
                "parts": {"type": "array", "items": {"type": "object"}, "description": "several parts in one undo step: each item has the fields of one part; fields given outside 'parts' apply to all"}}, "required": ["object"]})J",
            tool_add_part);
        add("create_object",
            "Makes a new object from a shape (one undo step): the same shapes as add_part (box, rounded box, cylinder, tube, cone, "
            "sphere, polygon, text, file...) on a plate (the plate count = a new plate), at center_on_plate_mm or the plate's middle / "
            "nearest free spot. Then add_part adds more shapes, holes and text to it.",
            R"J({"type": "object", "properties": {
                "shape": {"type": "string", "enum": ["box", "rounded_box", "cylinder", "tube", "cone", "sphere", "polygon", "text", "hull", "mesh", "outline", "file"]},
                "size_mm": {"type": "array", "items": {"type": "number"}, "description": "as add_part"},
                "triangles": {"type": "array", "items": {"type": "array", "items": {"type": "integer"}}},
                "tilt_deg": {"type": "array", "items": {"type": "number"}},
                "points_mm": {"type": "array", "items": {"type": "array", "items": {"type": "number"}}, "description": "polygon: [[x, y], ...] around (0, 0)"},
                "height_mm": {"type": "number", "description": "polygon, text, outline: thickness"},
                "corner_radius_mm": {"type": "number"},
                "text": {"type": "string"}, "font": {"type": "string"}, "text_height_mm": {"type": "number"},
                "outline_of": {"type": ["integer", "string"]}, "outline_part": {"type": ["integer", "string"]}, "outline_at_z_mm": {"type": "number"}, "inset_mm": {"type": "number"},
                "path": {"type": "string", "description": "file: an .stl or .obj"},
                "rotate_deg": {"type": "number"}, "mirror": {"type": "boolean"},
                "plate": {"type": "integer"},
                "center_on_plate_mm": {"type": "array", "items": {"type": "number"}},
                "filament": {"type": "integer"},
                "name": {"type": "string"}}, "required": ["shape"]})J",
            tool_create_object);
        add("image_to_model",
            "Turns a picture (.png .jpg .bmp .webp .tif) or an .svg into a flat multi-color object, one part per filament (one undo "
            "step): a photo or drawing is reduced to 'colours' colours, each matched to the nearest project filament colour (or "
            "'filaments' in order, biggest area first). Styles: inlay = the colours fill the face's top (or bottom, face=bottom, "
            "printed face down and mirrored) colour_mm over a body in the base filament; raised = the colours stand colour_mm on top "
            "of a flat body (fewest filament changes); flat = every colour the full thickness. Use drop_background or drop_colours "
            "to leave out a background. Badges, logos, signs, coasters, keychains.",
            R"J({"type": "object", "properties": {
                "path": {"type": "string", "description": "full path of the picture or SVG"},
                "width_mm": {"type": "number"}, "height_mm": {"type": "number", "description": "give one of the two; the other keeps the proportions"},
                "style": {"type": "string", "enum": ["inlay", "raised", "flat"]},
                "face": {"type": "string", "enum": ["top", "bottom"], "description": "where the picture shows; bottom prints face down (smooth, mirrored)"},
                "thickness_mm": {"type": "number", "description": "the body, default 2"},
                "colour_mm": {"type": "number", "description": "thickness of the colour layer, default 0.6"},
                "colours": {"type": "integer", "description": "pictures: reduce to this many colours (default 4; SVG keeps its own)"},
                "filaments": {"type": "array", "items": {"type": "integer"}, "description": "filament per colour, biggest area first (default: nearest colour)"},
                "base_filament": {"type": "integer", "description": "inlay/raised body; default the biggest colour's"},
                "drop_colours": {"type": "array", "items": {"type": "string"}, "description": "#RRGGBB colours that become empty space"},
                "drop_background": {"type": "boolean", "description": "leave out the colour along the picture's border"},
                "min_detail_mm": {"type": "number", "description": "leave out specks, thin lines and holes thinner than this (default 0.3)"},
                "plate": {"type": "integer"}, "center_on_plate_mm": {"type": "array", "items": {"type": "number"}}, "name": {"type": "string"}},
                "required": ["path"]})J",
            tool_image_to_model);
        add("split_object",
            "Splits an object whose mesh has separate pieces (one undo step): to=objects makes each piece its own object where it was "
            "(then transform_object puts them on plates); to=parts keeps one object with each piece as its own part (to give them "
            "filaments).",
            R"J({"type": "object", "properties": {"object": $OBJ,
                "to": {"type": "string", "enum": ["objects", "parts"]},
                "part": {"type": ["integer", "string"], "description": "to=parts: the part to split, if the object has several"}}, "required": ["object"]})J",
            tool_split_object);
        add("boolean",
            "Combines parts of one object into a real mesh (one undo step): union joins 'with_part' into 'part', subtract cuts it out "
            "of 'part', intersect keeps only where they overlap ('with_part' is removed unless keep_with_part); bake_holes cuts every "
            "negative part out of the solid parts and removes the negative parts (so an exported STL has the holes).",
            R"J({"type": "object", "properties": {"object": $OBJ,
                "operation": {"type": "string", "enum": ["union", "subtract", "intersect", "bake_holes"]},
                "part": {"type": ["integer", "string"], "description": "the part that changes"},
                "with_part": {"type": ["integer", "string"], "description": "the part it is combined with"},
                "keep_with_part": {"type": "boolean"}}, "required": ["object", "operation"]})J",
            tool_boolean);
        add("plates", "Lists the plates and their objects, adds a plate, deletes one, or moves a plate's prime tower (one undo step). "
            "Deleting a plate with objects needs delete_objects=true; the plates after it move down one number. get_scene shows each "
            "plate's prime tower (its corner, and after slicing the box it takes).",
            R"J({"type": "object", "properties": {"action": {"type": "string", "enum": ["list", "add", "delete", "prime_tower"]},
                "plate": {"type": "integer"}, "delete_objects": {"type": "boolean"},
                "corner_on_plate_mm": {"type": "array", "items": {"type": "number"}, "description": "prime_tower: its front left corner [x, y] on the plate"}}, "required": ["action"]})J",
            tool_plates);
        add("add_filament",
            "Adds a filament slot to the project (as the sidebar's + does), with a colour and optionally a filament preset (default: "
            "like the last one). Use it when a design needs more colours than the project has.",
            R"J({"type": "object", "properties": {"colour": {"type": "string", "description": "#RRGGBB"},
                "preset": {"type": "string", "description": "filament preset name, e.g. 'Bambu PLA Basic @BBL A1'"}}})J",
            tool_add_filament);
        add("filament_profile",
            "Filament profiles: get shows a slot's profile values (temperatures per plate type, flow ratio, max volumetric speed, "
            "density, price, retraction, z hop, fans, pressure advance...); save makes a profile of the user's own from a base one "
            "('from', default the slot's) with new 'values', its brand ('vendor') and 'type', and puts it in the slot - a new "
            "filament brand or type for the lists, or a calibration result kept for good.",
            R"J({"type": "object", "properties": {
                "action": {"type": "string", "enum": ["get", "save"]},
                "filament": {"type": "integer", "description": "the slot, 1-based"},
                "preset": {"type": "string", "description": "get: another profile than the slot's"},
                "keys": {"type": "array", "items": {"type": "string"}, "description": "get: these settings instead of the usual ones"},
                "name": {"type": "string", "description": "save: the new profile's name, e.g. 'Multifila PLA @BBL A1'"},
                "from": {"type": "string", "description": "save: the profile to start from"},
                "values": {"type": "object", "description": "save: setting -> value, e.g. {\"nozzle_temperature\": 210, \"filament_flow_ratio\": 0.98}"},
                "vendor": {"type": "string", "description": "save: the brand it is listed under, e.g. 'Multifila'"},
                "type": {"type": "string", "description": "save: the filament type, e.g. PLA, PETG, TPU"},
                "all_printers": {"type": "boolean", "description": "save: usable with every printer, not only those of the base profile"}},
                "required": ["action"]})J",
            tool_filament_profile);
        add("variable_layer_height",
            "Variable layer height (made with the toolbar's Variable layer height tool, or saved in a project) per object: get shows "
            "which objects have one and its range of layer heights; reset clears it so the object prints with the normal layer "
            "height (and height ranges) again; adaptive makes one as the tool's Adaptive button does (thin layers on slopes and "
            "curved tops, thick ones on straight walls: finer surfaces in less time; quality 0 = fastest, 1 = finest). It wins "
            "over layer_height and height_range, so reset it when an object's layers do not follow them.",
            R"J({"type": "object", "properties": {"action": {"type": "string", "enum": ["get", "reset", "adaptive"]},
                "quality": {"type": "number", "description": "adaptive: 0 (fastest) to 1 (finest), default 0.5"},
                "object": $OBJ, "objects": {"type": "array", "items": {"type": ["integer", "string"]}, "description": "several objects; leave out object(s) for all"}},
                "required": ["action"]})J",
            tool_variable_layer_height);
        add("rename_chat",
            "Names this chat (as it shows in the chat's list of earlier chats), e.g. after the project or what it is about. A new "
            "chat is named after the project; rename it when the project has a new name or the user asks.",
            R"J({"type": "object", "properties": {"title": {"type": "string"}}, "required": ["title"]})J", tool_rename_chat);
        add("batch",
            "Runs many tool calls in one request, in order (e.g. a hole in 30 pieces, 30 parts moved, filaments of 20 objects, "
            "pauses on 6 plates): {calls: [{tool, args}, ...]}. Stops at the first error unless stop_on_error is false. Each "
            "call is its own undo step; results are shortened unless full_results.",
            R"J({"type": "object", "properties": {
                "calls": {"type": "array", "items": {"type": "object", "properties": {"tool": {"type": "string"}, "args": {"type": "object"}}, "required": ["tool"]}},
                "stop_on_error": {"type": "boolean"}, "full_results": {"type": "boolean"}}, "required": ["calls"]})J",
            tool_batch);
        add("overhangs",
            "Finds where an object overhangs: steps up through it (negative parts subtracted) and lists every area that sticks out "
            "more than angle_deg past the layer below, with its height, area, narrowest width and box - over nothing, or a ceiling "
            "over a pocket or slot. Use it to decide where supports, support blockers or enforcers go, instead of scripts.",
            R"J({"type": "object", "properties": {"object": $OBJ,
                "step_mm": {"type": "number", "description": "layer step, default 0.2"},
                "angle_deg": {"type": "number", "description": "allowed overhang angle, default 45"},
                "min_area_mm2": {"type": "number", "description": "ignore smaller areas, default 1"},
                "z_min_mm": {"type": "number"}, "z_max_mm": {"type": "number"}}, "required": ["object"]})J",
            tool_overhangs);
        add("pocket_blockers",
            "Puts a support blocker over every sealed hole (negative part closed above and below: magnet pockets, pin tunnels) of "
            "an object, several objects or a whole plate that has none yet - a cylinder for round holes, a box for the others, "
            "margin_mm bigger. One step instead of placing blockers one by one.",
            R"J({"type": "object", "properties": {"object": $OBJ, "objects": {"type": "array", "items": {"type": ["integer", "string"]}},
                "plate": {"type": "integer"}, "margin_mm": {"type": "number", "description": "default 0.3"},
                "only_sealed": {"type": "boolean", "description": "default true: skip holes open to the plate or the top"}}})J",
            tool_pocket_blockers);
        add("slice_plates",
            "Slices several plates (or all) one after another and returns one table: time, grams by kind (model, support, purge, "
            "tower) and warnings per plate. Use it instead of slicing plates one by one.",
            R"J({"type": "object", "properties": {"plates": {"type": "array", "items": {"type": "integer"}, "description": "default all"},
                "max_seconds": {"type": "integer", "description": "time budget, default 240; plates not reached are listed"}}})J",
            tool_slice_plates);
        add("check_plate",
            "Checks a plate before printing: objects outside the printable area, objects that overlap, and neighbours closer than "
            "min_gap_mm, using what really prints at many heights (holes subtracted), so nested L-shaped pieces are judged right.",
            R"J({"type": "object", "properties": {"plate": {"type": "integer"}, "min_gap_mm": {"type": "number", "description": "default 2"}}})J",
            tool_check_plate);
        add("profile",
            "The printed area of an object at several heights (negative parts subtracted, as the slicer cuts them): use it to "
            "check that a piece is hollow where it should be, or that a cut or a bake worked, without scripts.",
            R"J({"type": "object", "properties": {"object": $OBJ,
                "heights_mm": {"type": "array", "items": {"type": "number"}}, "count": {"type": "integer", "description": "evenly spaced heights, default 12"}},
                "required": ["object"]})J",
            tool_profile);
        add("list_fonts", "Fonts on this computer for text (add_part / create_object shape=text).",
            R"J({"type": "object", "properties": {"query": {"type": "string", "description": "part of the name, e.g. 'bold' or 'impact'"}, "limit": {"type": "integer"}}})J",
            tool_list_fonts);
        add("paint_color",
            "Color paint on an object's surface (one undo step). mode=set paints whole triangles chosen by a rule (which way they face, "
            "height range, box on the plate, one part) with a filament, or erases paint with filament 0 (the part then prints in its own "
            "filament there). mode=replace swaps every triangle painted with from_filament for filament (0 erases it), keeping the "
            "painted shapes exactly. mode=clear removes all color paint. get_scene shows painted filaments per part and their heights.",
            R"J({"type": "object", "properties": {"object": $OBJ,
                "mode": {"type": "string", "enum": ["set", "replace", "clear"]},
                "filament": {"type": "integer", "description": "filament to paint with; 0 erases"},
                "from_filament": {"type": "integer", "description": "replace: the painted filament to swap"},
                "part": {"type": ["integer", "string"], "description": "only this part"},
                "facing": {"type": "string", "enum": ["up", "down", "side", "any"], "description": "set: up = top faces, down = bottoms, side = walls"},
                "within_deg": {"type": "number", "description": "set: how far from straight up/down (or from vertical for side) a face may tilt"},
                "z_min_mm": {"type": "number"},
                "z_max_mm": {"type": "number"},
                "box_on_plate_mm": {"type": "array", "items": {"type": "number"}, "description": "[x_min, y_min, x_max, y_max]"}}, "required": ["object", "mode"]})J",
            tool_paint_color);
        add("section",
            "Measures an object: the outline where a plane cuts it, with exact coordinates. plane=z cuts at a height (a layer seen from "
            "above); plane=x or y cuts vertically at that plate coordinate (a side profile: slot widths, lip heights, wall thickness, "
            "angles). 'lines' measures across the section: where a straight line runs through material (gaps between them are slots "
            "or holes).",
            R"J({"type": "object", "properties": {"object": $OBJ,
                "plane": {"type": "string", "enum": ["z", "x", "y"]},
                "at_mm": {"type": "number", "description": "height for z; plate x for x; plate y for y"},
                "part": {"type": ["integer", "string"], "description": "only this part"},
                "detail_mm": {"type": "number", "description": "how much the outline may be simplified, default 0.05"},
                "lines": {"type": "array", "items": {"type": "object"}, "description": "e.g. [{'along': 'y', 'at': 12}] = the line z=12 running along y"}}, "required": ["object", "plane", "at_mm"]})J",
            tool_section);
        add("price",
            "What to charge for the sliced plate, with the user's own pricing (the same calculation as their pricing artifact): "
            "machine cost per hour x print hours + filament cost (grams of every filament from the slice, including purge and prime "
            "tower, x the price per kg from the user's filament list) + losses %, + packaging + shipping; then for the low / medium / "
            "high (and custom) profit margins in R$ per print hour the price, profit and total cost, with the channel fee (% of the "
            "price or a fixed R$) included. Also the break-even price (no profit) and, with sell_price, whether that price is worth it "
            "(net profit, profit per hour, verdict). Plates that are not sliced (or changed) are sliced first. plate=\"all\" prices "
            "every plate with objects as one product (time and filament added up, packaging once) and lists each plate. Any setting "
            "given here changes only this calculation; the user's saved settings change with the pricing tool. The user also has a "
            "Price window (the Price button at the top).",
            R"J({"type": "object", "properties": {
                "plate": {"type": ["integer", "string"], "description": "plate index as get_scene lists it, or \"all\"; default the current one"},
                "sell_price": {"type": "number", "description": "a price to judge, in R$"},
                "scenario": {"type": "string", "enum": ["baixa", "media", "alta", "personalizada"]},
                "custom_margin": {"type": "number", "description": "R$ per print hour for scenario personalizada; 0 = no profit"},
                "machine_per_hour": {"type": "number"}, "packaging": {"type": "number"}, "shipping": {"type": "number"},
                "fee_type": {"type": "string", "enum": ["pct", "brl"]}, "fee_value": {"type": "number"},
                "waste_pct": {"type": "number", "description": "losses and failed prints, % of the production cost"},
                "hours": {"type": "number", "description": "use these hours instead of the sliced print time"},
                "prices": {"type": "object", "description": "price per kg for this calculation, by MiniMe filament number, e.g. {'1': 95}"}}})J",
            tool_price);
        add("pricing",
            "The user's saved pricing data (shared with the Price window): settings, their filament list (brand, type, colour, spool "
            "kg, price paid -> price per kg) and which list filament each MiniMe filament uses. action=get reads it; set_config saves "
            "settings (machine_per_hour, margin_low, margin_mid, margin_high in R$ per print hour, packaging, shipping, fee_type, "
            "fee_value, scenario, custom_margin, waste_pct, artifact_url); save_filament adds or (with id) changes one filament; "
            "import_filaments adds many (same brand+type+colour updates); delete_filament; assign ties a MiniMe filament number (slot) "
            "to a list filament (filament=id) or a price per kg (price_kg), or back to automatic (neither). Change saved data only when "
            "the user asks.",
            R"J({"type": "object", "properties": {
                "action": {"type": "string", "enum": ["get", "set_config", "save_filament", "import_filaments", "delete_filament", "assign"]},
                "values": {"type": "object", "description": "set_config: the settings to save"},
                "filament": {"type": ["object", "string"], "description": "save_filament: {id?, brand, type, color, spool_kg, paid}; assign: a list filament id"},
                "filaments": {"type": "array", "items": {"type": "object"}, "description": "import_filaments: [{brand, type, color, spool_kg, paid}]"},
                "id": {"type": "string", "description": "delete_filament: its id"},
                "slot": {"type": "integer", "description": "assign: the MiniMe filament number"},
                "price_kg": {"type": "number", "description": "assign: a price per kg instead of a list filament"}}, "required": ["action"]})J",
            tool_pricing);
        add("simplify",
            "Reduces the triangles of an object's parts (or one part), as MiniMe's Simplify model does, to make heavy meshes "
            "(hundreds of thousands to millions of triangles) slice much faster. It measures how far the surface moves and "
            "applies the result (one undo step) only within max_deviation_mm, so details stay. Takes a while on big meshes: "
            "if it says still simplifying, call it again with the same settings.",
            R"J({"type": "object", "properties": {"object": $OBJ,
                "part": {"type": ["integer", "string"], "description": "only this part; default every solid part"},
                "keep_percent": {"type": "number", "description": "share of the triangles to keep, default 25"},
                "max_deviation_mm": {"type": "number", "description": "the most the surface may move, default 0.02"}}, "required": ["object"]})J",
            tool_simplify);
        add("calibration_test",
            "Starts a calibration test from MiniMe's Calibration menu as a new project (test object + test settings): temperature "
            "tower, max_flowrate, pressure_advance (method tower / line / pattern), flow_coarse and flow_fine (flow ratio), "
            "retraction, vfa, and for Klipper / Marlin / RepRapFirmware printers cornering (jerk, or option=jd for Marlin junction "
            "deviation), input_shaping_freq and input_shaping_damp (option = shaper type). Only when the project is empty and no "
            "settings are unsaved; it says how to read the result and, for towers, the value at each height.",
            R"J({"type": "object", "properties": {
                "test": {"type": "string", "enum": ["temperature", "max_flowrate", "pressure_advance", "flow_coarse", "flow_fine", "retraction", "vfa", "cornering", "input_shaping_freq", "input_shaping_damp"]},
                "start": {"type": "number", "description": "value at the bottom (temperature: the hottest)"},
                "end": {"type": "number", "description": "value at the top (temperature: the coolest)"},
                "step": {"type": "number", "description": "max_flowrate, pressure_advance, retraction, vfa"},
                "method": {"type": "string", "enum": ["tower", "line", "pattern"], "description": "pressure_advance"},
                "option": {"type": "string", "description": "cornering: jd = Marlin junction deviation; input shaping: shaper type (e.g. mzv)"},
                "damping": {"type": "number", "description": "input_shaping_freq: damping to use, 0 = firmware's"},
                "freq_x": {"type": "number", "description": "input_shaping_damp: X frequency from the frequency test"},
                "freq_y": {"type": "number", "description": "input_shaping_damp: Y frequency"}}, "required": ["test"]})J",
            tool_calibration_test);
        add("set_printer",
            "Switches to a printer profile: Bambu Lab's or another brand's (Anycubic, Creality, Elegoo, Prusa, Voron, Qidi, Sovol, "
            "Flashforge, Artillery, Snapmaker... and generic Klipper / Marlin / RepRapFirmware printers), or the user's own. Matches "
            "the words given (e.g. \"Kobra 3\") and takes the 0.4 mm nozzle unless 'nozzle' is given; list=true lists the printers "
            "that match instead (e.g. printer=\"Anycubic\", list=true). Picks compatible filament and process presets. Not while "
            "settings have unsaved changes.",
            R"J({"type": "object", "properties": {
                "printer": {"type": "string", "description": "brand and/or model words, or the full profile name"},
                "nozzle": {"type": "number", "description": "nozzle diameter in mm, default 0.4"},
                "list": {"type": "boolean", "description": "only list the matching printers"}}})J",
            tool_set_printer);
        add("height_range",
            "Different process settings for a band of an object's height (MiniMe's height range modifier, one undo step): e.g. "
            "thicker layers (layer_height_mm) in a hidden body and thin ones where the details and color changes are, or less "
            "infill low down. action=set adds or changes the range from_mm-to_mm, delete removes it, clear removes all. Heights are "
            "above the plate. Ranges may not overlap. get_scene lists them.",
            R"J({"type": "object", "properties": {"object": $OBJ,
                "action": {"type": "string", "enum": ["set", "delete", "clear"]},
                "from_mm": {"type": "number"}, "to_mm": {"type": "number"},
                "layer_height_mm": {"type": "number", "description": "layer height in this band"},
                "values": {"type": "object", "description": "other process settings for this band, e.g. {'sparse_infill_density': '5%', 'wall_loops': 2}"}}, "required": ["object"]})J",
            tool_height_range);
        add("repair_object", "Repairs an object's mesh errors (open edges, flipped faces), as Fix model does. get_scene shows mesh errors per part.",
            R"J({"type": "object", "properties": {"object": $OBJ}, "required": ["object"]})J", tool_repair);
        // the same step on many objects in one call: 'objects' instead of 'object' (e.g. a setting or a height band on 40 pieces)
        static const std::set<std::string> per_object = {"set_settings", "height_range", "set_filament", "transform_object", "paint_color",
                                                         "paint_supports", "mirror", "repair_object", "move_part", "add_part", "cut_object"};
        for (Tool &t : l) {
            if (per_object.count(t.name) == 0 || !t.schema.contains("properties") || !t.schema["properties"].contains("object"))
                continue;
            t.schema["properties"]["objects"] = {{"type", "array"}, {"items", {{"type", json::array({"integer", "string"})}}},
                                                 {"description", "the same step on each of these objects (index or name), instead of 'object'"}};
            if (t.schema.contains("required") && t.schema["required"].is_array()) {
                json req = json::array();
                for (const json &r : t.schema["required"])
                    if (r != "object")
                        req.push_back(r);
                t.schema["required"] = req;
            }
            t.run = [run = t.run, name = t.name](const json &args) -> json {
                if (!args.contains("objects"))
                    return run(args);
                if (!args["objects"].is_array() || args["objects"].empty())
                    throw ToolError("'objects' is a list of objects (index or name)");
                // names first: indexes can change while objects are changed
                std::vector<std::string> names;
                on_gui([&args, &names]() -> json {
                    for (const json &o : args["objects"])
                        names.push_back(plater()->model().objects[find_object(json{{"object", o}})]->name);
                    return {};
                });
                json results = json::array();
                int  done    = 0;
                for (const std::string &n : names) {
                    json one = args;
                    one.erase("objects");
                    one["object"] = n;
                    try {
                        run(one);
                        ++done;
                        results.push_back({{"object", n}, {"ok", true}});
                    } catch (const std::exception &e) {
                        results.push_back({{"object", n}, {"ok", false}, {"error", e.what()}});
                    }
                }
                return {{"tool", name}, {"done", done}, {"of", names.size()}, {"results", results},
                        {"note", "each object is its own undo step; get_scene shows the result"}};
            };
        }
        return l;
    }();
    return list;
}

const char *INSTRUCTIONS =
    "MiniMe Slicer (a Bambu Studio fork for FDM 3D printing) is open on the user's computer. These tools work on it. Lengths are "
    "millimetres; x/y on a plate are measured from its front left corner, z is the height above the plate. Each change is one undo "
    "step (undo tool, or Ctrl+Z for the user). You cannot print or send to a printer.\n"
    "\n"
    "WORK FROM DATA. get_scene first. After every change read the result back (get_scene, section, or slice + layers) and check the "
    "numbers before you say it worked; never say something is done that a tool did not confirm. render_view is for showing the user, "
    "or for what no number tells.\n"
    "\n"
    "BE THOROUGH. Before you propose a change to the model itself (scaling, thicker parts, a redesign), check the settings that "
    "solve the problem without it (find_settings / get_settings): e.g. thin text and fine details print with wall_generator = "
    "arachne and a smaller min_feature_size / min_bead_width; weak or stringy prints have filament and speed settings. Use every "
    "tool that fits before saying you cannot do something (pauses: layer_gcode; colours: set_filament_colour, mix_filaments). "
    "When there are several good ways, say which you chose and why, and the others in one line each.\n"
    "\n"
    "WHAT YOU CAN DO\n"
    "- Look: get_scene (filaments; plates; objects; every part with type, filament, box and z range, painted filaments with their "
    "heights, mesh errors, setting overrides; height ranges). section measures the model itself: the outline where a horizontal "
    "(z) or vertical (x / y) plane cuts it, with 'lines' giving the material along a line - use it for slot widths, lip heights, wall "
    "thickness, angles, how flat a face is. render_view shows the 3D view or the sliced preview.\n"
    "- Slice and check: slice (time, grams, warnings, supports); layers (filaments of every layer in print order, filament changes).\n"
    "- Settings: find_settings, get_settings, set_settings (whole project, or one object's overrides). Inside filament: set the "
    "object's interior_filament and interior_skin_layers - everything deeper than that many layers below top / above bottom "
    "surfaces prints in one filament, over paint and parts, so colors stay on the outer layers (fewer filament changes).\n"
    "- Objects: transform_object (move, turn, scale, rename, move to another plate or a new one; objects always stand on the "
    "plate), duplicate_object (a full copy, on any plate: keep the current version and try a new one on the copy), mirror (an "
    "object or one part), add_model (.stl/.obj), create_object (a new object from a shape or text), split_object (a mesh with "
    "separate pieces into objects or parts), delete, assemble_objects (join objects into one, keeping places), select_plate, "
    "plates (list, add, delete plates), repair_object. Object names are unique: use the name the tool answers with.\n"
    "- Many of the same step (holes in 30 pieces, filaments of 20 objects, pauses on every plate): batch runs them in one "
    "request; duplicate_object copies many at once; delete takes a list of objects. Big projects: get_scene summary=true (or "
    "plate / objects) instead of the whole scene; slice_plates for several plates; pocket_blockers for support blockers in "
    "every sealed pocket; overhangs for overhangs and pocket ceilings. Use these instead of writing scripts: they are "
    "faster and cost less. Checking: profile (printed area by height, holes subtracted) proves hollows and cuts; "
    "check_plate finds overlaps, too-small gaps and parts off the plate; section also subtracts negative parts.\n"
    "- Layer heights: an object with a variable layer height (get_scene says so) ignores layer_height and height ranges; "
    "variable_layer_height reset clears it.\n"
    "- This chat: rename_chat names it (a new chat is named after the project).\n"
    "- Modeling: add_part / create_object shapes: box, rounded box, cylinder, tube (ring: keyring loops, spacers), cone, sphere, "
    "polygon (any flat outline from corners), text in any installed font (list_fonts; raised, or engraved as a negative part; "
    "mirror=true on a face printed face down), hull (convex 3D solid around points: wedges, ramps, angled cutters, "
    "chamfers) and mesh (any closed solid); tilt_deg tilts any shape for angled cuts. Support blockers / enforcers are part "
    "types too: a support_blocker cylinder inside a sealed pocket keeps supports out of it. boolean makes parts into real meshes: union, subtract, intersect, bake_holes. "
    "image_to_model turns a picture or SVG into a flat multi-color object, one part per filament (inlay, raised or flat; face "
    "top or bottom) - use it for badges, logos and signs instead of writing scripts.\n"
    "- Parts inside an object: move_part (any height; resize), set_filament, delete, add_part: a shape (above), a slab with the "
    "outline of an object or part at a height (inset or grown), or a file, as a part (adds material, with its own filament), "
    "a negative part (SUBTRACTS its shape: holes, slots, cable cuts, flattening a face) or a modifier (other settings inside it). "
    "add_part with 'parts' adds many in one undo step; delete with 'parts' removes many. copy_parts copies parts within an object "
    "or into another one, mirrored and/or moved: use it to make two sides match exactly. Glue-together pieces: negative cylinders "
    "as holes in both faces and loose pins as a separate small object (pins stand up on the plate, no supports).\n"
    "- Cut: cut_object, a flat horizontal cut at a height; paint stays on the pieces; result=parts_in_place keeps the pieces in place "
    "as parts of one object (e.g. a top band in another filament).\n"
    "- Color paint: paint_color - mode=set paints whole triangles chosen by facing (up / down / side), height, box, part with a "
    "filament (0 erases); mode=replace swaps one painted filament for another everywhere, keeping the painted shapes exactly; "
    "mode=clear. Typical: erase or recolor paint on side walls (facing=side) so colors stay on the faces.\n"
    "- Supports: overhangs lists every overhang and pocket ceiling of an object by height; support settings, paint_supports (enforce / block / stand_here on surfaces by rule), support_zone (no-support and "
    "supports-only-here areas on the plate), support_report after slicing.\n"
    "- Height ranges: height_range gives a band of an object's height its own layer height or other settings (thick layers in a "
    "hidden body, thin ones at the details). Objects printed side by side need the same ranges to change filament on the same layers.\n"
    "- Filament colours: set_filament_colour gives a filament slot its colour (solid, translucent #RRGGBBAA, gradient, multi-color, "
    "glow), e.g. to match a picture; add_filament adds a filament slot; filament_profile reads a slot's filament settings "
    "and saves a profile of the user's own (temperatures, flow, speed, price) into a slot; mix_filaments adds a mixed filament (alternating layers of two or more filaments).\n"
    "- Pauses: layer_gcode adds a pause (to insert magnets, nuts...) or custom G-code before a layer, lists and removes them.\n"
    "- Printer: set_printer switches to any brand's printer (or lists them); get_scene says which printer is used. Printers "
    "that are not Bambu Lab print from a G-code file (USB stick / SD card), or over the network once the user set its address.\n"
    "- Calibration: calibration_test starts a test of the Calibration menu (temperature, max flowrate, pressure advance, flow "
    "ratio, retraction, VFA, cornering, input shaping) as a new project, only from an empty project with no unsaved settings. "
    "Read the user's result with its value_by_height.\n"
    "- Calibrating accurately: one filament at a time, in this order - temperature, max_flowrate, flow_coarse then flow_fine, "
    "pressure_advance, retraction. For each test: tell the user what to look for, ask for a close, well-lit photo (or the "
    "block / height they like best), judge it from the photo, and turn it into a number with value_by_height. Keep each "
    "result in the filament's own profile with filament_profile save (e.g. 'Multifila PLA @BBL A1', vendor and type set) "
    "before the next test, so the next test starts from it; a second, narrower run of a test (around the best value) makes "
    "it more exact. Printer limits (max_flowrate) go into filament_max_volumetric_speed of that filament.\n"
    "- Price: price gives what to charge for a plate (it slices first when needed), or with plate=\"all\" for a product made of "
    "every plate, with the user's own costs and profit margins (R$), the break-even price and whether a given price is worth "
    "it; pricing reads or (when the user asks) changes their saved costs and filament "
    "list. When you compare versions, give the price difference too.\n"
    "\n"
    "HOW TO WORK\n"
    "- Indices of objects change after cut, delete and duplicate: address objects by name, and read the names a tool returns.\n"
    "- Before a change meant to save time, filament or money, slice the current state first so you can compare before and after.\n"
    "- If a tool result says the user changed things since your last call, call get_scene before going on.\n"
    "- Before telling the user to do something by hand or that MiniMe cannot do it, check this list: most edits have a tool.\n"
    "- render_view leaves MiniMe's popups out; zoom_box_on_plate_mm looks closely at one area.\n"
    "- Heavy meshes (get_scene shows triangles; above about 300 000) slice slowly: offer simplify first, it keeps the surface "
    "within 0.02 mm. A slice that is not done in one call says 'still slicing': call slice again, never use sleep commands.\n"
    "- Prefer settings for one object (set_settings with object, or height_range for a band of its height) over changing the "
    "whole process preset, and say which one you changed. Ask before changing the process preset for every object.\n"
    "\n"
    "WHAT YOU CANNOT DO (say so plainly; suggest the user's tool or the modeling program)\n"
    "- Angled, curved or shaped cuts and cut connectors (the user's Cut tool does them).\n"
    "- Brush-painting by hand, or making painted lines thicker, thinner or even: paint_color works on whole triangles by rule.\n"
    "- Turning painted areas or raised details into separate parts by their shape (only flat cuts and outline slabs).\n"
    "- Editing the mesh itself beyond adding / subtracting / copying / mirroring parts (no smoothing, sculpting, writing text). "
    "Reversed text is fixed with mirror on its part; changing the words needs the user's text tool.\n"
    "- Printing, sending to a printer, or opening and saving project files.";

// ---------------------------------------------------------------------------------------------------------------------
// MCP (JSON-RPC 2.0 over HTTP POST, plain JSON answers)

json rpc_error(const json &id, int code, const std::string &message) { return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}}; }

json handle_rpc(const json &msg)
{
    if (!msg.is_object() || !msg.contains("method"))
        return rpc_error(nullptr, -32600, "invalid request");
    const std::string method = msg["method"].get<std::string>();
    const bool        is_notification = !msg.contains("id");
    const json        id     = is_notification ? json() : msg["id"];
    const json        params = msg.contains("params") ? msg["params"] : json::object();
    if (is_notification)
        return json(); // notifications/initialized, cancelled... nothing to answer

    if (method == "initialize") {
        const std::string version = params.contains("protocolVersion") && params["protocolVersion"].is_string() ? params["protocolVersion"].get<std::string>() : "2025-06-18";
        return {{"jsonrpc", "2.0"},
                {"id", id},
                {"result",
                 {{"protocolVersion", version},
                  {"capabilities", {{"tools", {{"listChanged", false}}}}},
                  {"serverInfo", {{"name", "minime-slicer"}, {"version", SLIC3R_VERSION}}},
                  {"instructions", INSTRUCTIONS}}}};
    }
    if (method == "ping")
        return {{"jsonrpc", "2.0"}, {"id", id}, {"result", json::object()}};
    if (method == "tools/list") {
        json list = json::array();
        for (const Tool &t : tools())
            list.push_back({{"name", t.name}, {"description", t.description}, {"inputSchema", t.schema}});
        return {{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"tools", list}}}};
    }
    if (method == "tools/call") {
        const std::string name = params.value("name", "");
        const json        args = params.contains("arguments") && params["arguments"].is_object() ? params["arguments"] : json::object();
        for (const Tool &t : tools()) {
            if (name != t.name)
                continue;
            json result;
            try {
                std::lock_guard<std::mutex> lock(s_tool_mutex);
                BOOST_LOG_TRIVIAL(info) << "Claude bridge: " << name << " " << args.dump();
                json changed = json::array();
                try {
                    changed = on_gui([]() -> json { return user_changes(); });
                } catch (...) {
                }
                struct Seen
                {
                    ~Seen()
                    {
                        try {
                            on_gui([]() -> json { mark_seen(); return {}; });
                        } catch (...) {
                        }
                    }
                } seen;
                std::map<size_t, size_t> before;
                try {
                    before = on_gui([]() -> json { return json(object_fingerprints()); }).get<std::map<size_t, size_t>>();
                } catch (...) {
                }
                struct BackupSync
                {
                    const std::map<size_t, size_t> &before;
                    ~BackupSync()
                    {
                        try {
                            on_gui([this]() -> json { save_changed_for_backup(before); return {}; });
                        } catch (...) {
                        }
                    }
                } backup_sync{before};
                try {
                    json out = t.run(args);
                    if (out.is_object() && out.contains("content"))
                        result = out;
                    else
                        result = {{"content", json::array({{{"type", "text"}, {"text", out.dump(1)}}})}};
                    result["isError"] = false;
                } catch (const std::exception &e) {
                    BOOST_LOG_TRIVIAL(info) << "Claude bridge: " << name << " failed: " << e.what();
                    result = {{"content", json::array({{{"type", "text"}, {"text", e.what()}}})}, {"isError", true}};
                }
                if (!changed.empty()) {
                    std::string list;
                    for (const json &c : changed)
                        list += (list.empty() ? "" : ", ") + c.get<std::string>();
                    result["content"].push_back({{"type", "text"},
                                                 {"text", "Note: the user changed things in MiniMe since your last call (" + list +
                                                              "). Earlier numbers and indices may be out of date: look again (get_scene) before relying on them."}});
                }
            } catch (const std::exception &e) {
                result = {{"content", json::array({{{"type", "text"}, {"text", e.what()}}})}, {"isError", true}};
            }
            return {{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};
        }
        return rpc_error(id, -32602, "unknown tool '" + name + "'");
    }
    return rpc_error(id, -32601, "method not found: " + method);
}

bool local_name(const std::string &host_port)
{
    std::string host = host_port;
    if (!host.empty() && host.front() == '[')
        host = host.substr(0, host.find(']') + 1);
    else
        host = host.substr(0, host.find(':'));
    host = lower(host);
    return host == "127.0.0.1" || host == "localhost" || host == "[::1]";
}

void serve(tcp::socket &socket)
{
#ifdef _WIN32
    DWORD timeout_ms = 10000;
    ::setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout_ms), sizeof(timeout_ms));
#endif
    boost::beast::flat_buffer                buffer;
    http::request_parser<http::string_body>  parser;
    parser.body_limit(16 * 1024 * 1024);
    boost::beast::error_code ec;
    http::read(socket, buffer, parser, ec);
    if (ec)
        return;
    const http::request<http::string_body> &req = parser.get();
    http::response<http::string_body>        res{http::status::ok, req.version()};
    res.set(http::field::server, "minime-slicer");
    res.keep_alive(false);

    const std::string origin(req[http::field::origin]);
    const std::string host(req[http::field::host]);
    std::string       target(req.target());
    target = target.substr(0, target.find('?'));
    if (!local_name(host) || (!origin.empty() && !local_name(origin.substr(origin.find("://") == std::string::npos ? 0 : origin.find("://") + 3)))) {
        // only this computer: also refuses web pages trying to reach it (DNS rebinding)
        res.result(http::status::forbidden);
        res.body() = "forbidden";
    } else if (target != "/mcp" && target != "/") {
        res.result(http::status::not_found);
        res.body() = "MiniMe's Claude bridge is at /mcp";
    } else if (req.method() != http::verb::post) {
        res.result(http::status::method_not_allowed);
        res.set(http::field::allow, "POST");
    } else {
        json answer;
        try {
            const json msg = json::parse(req.body());
            if (msg.is_array()) {
                answer = json::array();
                for (const json &m : msg)
                    if (json a = handle_rpc(m); !a.is_null())
                        answer.push_back(a);
                if (answer.empty())
                    answer = json();
            } else
                answer = handle_rpc(msg);
        } catch (const std::exception &e) {
            answer = rpc_error(nullptr, -32700, std::string("parse error: ") + e.what());
        }
        if (answer.is_null())
            res.result(http::status::accepted);
        else {
            res.set(http::field::content_type, "application/json");
            res.body() = answer.dump();
        }
    }
    res.prepare_payload();
    http::write(socket, res, ec);
    socket.shutdown(tcp::socket::shutdown_both, ec);
}

void run_server(int first_port, int tries)
{
    boost::asio::io_context io;
    tcp::acceptor           acceptor(io);
    boost::system::error_code ec;
    int port = first_port;
    for (int i = 0; i < std::max(1, tries); ++i) {
        port = first_port + i;
        ec.clear();
        if (acceptor.is_open())
            acceptor.close(ec);
        const tcp::endpoint ep(boost::asio::ip::make_address("127.0.0.1"), (unsigned short) port);
        acceptor.open(ep.protocol(), ec);
#ifdef _WIN32
        if (!ec) {
            BOOL exclusive = TRUE;
            ::setsockopt(acceptor.native_handle(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&exclusive), sizeof(exclusive));
        }
#endif
        if (!ec)
            acceptor.bind(ep, ec);
        if (!ec)
            acceptor.listen(8, ec);
        if (!ec)
            acceptor.non_blocking(true, ec);
        if (!ec)
            break;
    }
    if (ec) {
        BOOST_LOG_TRIVIAL(warning) << "Claude bridge: cannot listen on 127.0.0.1:" << port << ": " << ec.message();
        set_status("cannot use port " + std::to_string(port) + " (" + ec.message() + "); another MiniMe may have it");
        s_running = false;
        return;
    }
    s_port = port;
    BOOST_LOG_TRIVIAL(info) << "Claude bridge: listening on http://127.0.0.1:" << port << "/mcp";
    set_status("on: http://127.0.0.1:" + std::to_string(port) + "/mcp");
    while (!s_stop) {
        tcp::socket socket(io);
        acceptor.accept(socket, ec);
        if (ec) {
            std::this_thread::sleep_for(std::chrono::milliseconds(ec == boost::asio::error::would_block || ec == boost::asio::error::try_again ? 50 : 500));
            continue;
        }
        socket.non_blocking(false, ec);
        try {
            serve(socket);
        } catch (const std::exception &e) {
            BOOST_LOG_TRIVIAL(warning) << "Claude bridge: " << e.what();
        }
    }
    acceptor.close(ec);
    s_port = 0;
    set_status("off");
    s_running = false;
}

} // namespace

void ClaudeBridge::start(int port, int tries)
{
    if (s_running)
        return;
    if (s_thread.joinable())
        s_thread.join();
    s_stop    = false;
    s_running = true;
    set_status("starting");
    s_thread = std::thread([port, tries] { run_server(port, tries); });
}

void ClaudeBridge::stop()
{
    s_stop = true;
    if (s_thread.joinable())
        s_thread.join();
    s_running = false;
    set_status("off");
}

bool ClaudeBridge::running() { return s_running; }

static std::mutex  s_slice_error_mutex;
static std::string s_slice_error;
void ClaudeBridge::note_slicing_error(const std::string &message)
{
    std::lock_guard<std::mutex> lock(s_slice_error_mutex);
    s_slice_error = message;
}
std::string ClaudeBridge::last_slicing_error()
{
    std::lock_guard<std::mutex> lock(s_slice_error_mutex);
    return s_slice_error;
}

int ClaudeBridge::port() { return s_port; }

void ClaudeBridge::set_needed_by_chat(bool needed)
{
    s_chat_needs = needed;
    apply_preference();
}

std::string ClaudeBridge::status()
{
    std::lock_guard<std::mutex> lock(s_status_mutex);
    return s_status;
}

void ClaudeBridge::apply_preference()
{
    AppConfig *config = wxGetApp().app_config;
    // a second MiniMe (e.g. a test copy next to the user's) takes another port: MINIME_BRIDGE_PORT=13710
    if (const char *env = std::getenv("MINIME_BRIDGE_PORT"); env != nullptr && std::atoi(env) > 0) {
        // a test copy (MINIME_BRIDGE_TEST) always answers, whatever its data folder says
        if (s_chat_needs || std::getenv("MINIME_BRIDGE_TEST") != nullptr || (config != nullptr && config->get_bool(CONFIG_KEY)))
            start(std::atoi(env));
        else
            stop();
        return;
    }
    if (s_chat_needs)
        // the chat finds a free port itself; an external Claude uses the default one
        start(DEFAULT_PORT, 10);
    else if (config != nullptr && config->get_bool(CONFIG_KEY))
        start();
    else
        stop();
}

} // namespace Slic3r::GUI
