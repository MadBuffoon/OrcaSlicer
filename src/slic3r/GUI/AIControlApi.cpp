#include "AIControlApi.hpp"

#include "GUI_App.hpp"
#include "GUI.hpp"
#include "Plater.hpp"
#include "PartPlate.hpp"
#include "Tab.hpp"
#include "DeviceManager.hpp"
#include "PresetComboBoxes.hpp"
#include "I18N.hpp"
#include "MsgDialog.hpp"
#include "WebPreprintDialog.hpp"
#include "SSWCP.hpp"
#include "MainFrame.hpp"
#include "PrinterWebView.hpp"
#include "Widgets/WebView.hpp"
#include "GLCanvas3D.hpp"
#include "GCodeViewer.hpp"
#include "IMSlider.hpp"
#include "GUI_Utils.hpp"
#include "UnsavedChangesDialog.hpp"
#include "GUI_ObjectList.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/CheckBox.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Format/STL.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/Http.hpp"
#include "slic3r/Utils/GatewayDevice.hpp"
#include "slic3r/Utils/GatewayService.hpp"
#include "slic3r/Utils/AIControlTrafficLog.hpp"
#include "slic3r/Utils/AIControlGatewayProxy.hpp"
#include "slic3r/Utils/GatewayProtocol.hpp"
#include "slic3r/Utils/PrintHost.hpp"
#include "slic3r/Utils/FileDecrypt.hpp"
#include "common_func/common_func.hpp"

#include <openssl/evp.h>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/core/detail/base64.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <boost/algorithm/string.hpp>

#include <ctime>
#include <fstream>
#include <initializer_list>

#include <nlohmann/json.hpp>

#include <wx/app.h>
#include <wx/thread.h>
#include <wx/image.h>
#include <wx/bitmap.h>
#include <wx/mstream.h>
#include <wx/glcanvas.h>
#include <wx/dialog.h>
#include <wx/button.h>
#include <wx/event.h>
#include <wx/checkbox.h>
#include <wx/stattext.h>
#include <wx/timer.h>
#include <wx/toplevel.h>
#include <cstdint>
#include <map>

#include <GL/glew.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_set>
#include <deque>
#include <vector>

namespace Slic3r {
namespace GUI {

namespace beast = boost::beast;
namespace http  = beast::http;
namespace net   = boost::asio;
using tcp       = net::ip::tcp;
using json      = nlohmann::json;

namespace {

constexpr std::size_t kMaxBodyBytes     = 1024 * 1024;
constexpr int         kMainThreadWaitMs = 600000;
constexpr double      kPi               = 3.14159265358979323846;

const std::unordered_set<std::string> kSupportKeys = {
    "enable_support",
    "support_type",
    "support_style",
    "support_threshold_angle",
    "support_on_build_plate_only",
    "support_object_xy_distance",
    "support_top_z_distance",
    "support_bottom_z_distance",
    "support_interface_top_layers",
    "support_interface_bottom_layers",
    "support_base_pattern",
    "support_interface_pattern",
    "support_critical_regions_only",
    "tree_support_branch_angle",
    "tree_support_wall_count",
    "raft_layers",
};

const std::unordered_set<std::string> kAllowlistKeys = {
    "layer_height",
    "initial_layer_print_height",
    "sparse_infill_density",
    "sparse_infill_pattern",
    "wall_loops",
    "top_shell_layers",
    "bottom_shell_layers",
    "brim_type",
    "brim_width",
    "brim_object_gap",
    "skirt_loops",
    "skirt_distance",
    "enable_prime_tower",
    "print_sequence",
    "seam_position",
    "ironing_type",
    "detect_thin_wall",
};

struct ApiError : public std::runtime_error
{
    int status;
    json extra;
    explicit ApiError(int status_, const std::string &msg) : std::runtime_error(msg), status(status_) {}
    ApiError(int status_, const std::string &msg, json extra_) : std::runtime_error(msg), status(status_), extra(std::move(extra_)) {}
};

json error_json(const std::string &msg)
{
    return json{{"ok", false}, {"error", msg}};
}

json error_json(const ApiError &error)
{
    json body = error_json(error.what());
    if (error.extra.is_object()) {
        for (auto it = error.extra.begin(); it != error.extra.end(); ++it)
            body[it.key()] = it.value();
    }
    return body;
}

json ok_json(json extra = json::object())
{
    extra["ok"] = true;
    return extra;
}

bool tokens_equal(const std::string &a, const std::string &b)
{
    if (a.size() != b.size())
        return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}

std::string generate_token()
{
    return boost::uuids::to_string(boost::uuids::random_generator()());
}

std::string header_value(const http::request<http::string_body> &req, beast::string_view name)
{
    auto it = req.find(name);
    if (it == req.end())
        return {};
    return std::string(it->value());
}

std::string extract_token(const http::request<http::string_body> &req)
{
    std::string token = header_value(req, "X-AI-Control-Token");
    if (!token.empty())
        return token;
    const std::string auth = header_value(req, "Authorization");
    const std::string prefix = "Bearer ";
    if (auth.size() > prefix.size() && boost::istarts_with(auth, prefix))
        return auth.substr(prefix.size());
    return {};
}

std::string path_only(const std::string &target)
{
    const auto q = target.find('?');
    return q == std::string::npos ? target : target.substr(0, q);
}

std::string decode_url_component(const std::string &text)
{
    std::string plus_as_space = text;
    std::replace(plus_as_space.begin(), plus_as_space.end(), '+', ' ');
    return Http::url_decode(plus_as_space);
}

std::string query_value(const std::string &target, const std::string &key)
{
    const auto q = target.find('?');
    if (q == std::string::npos)
        return {};
    std::stringstream ss(target.substr(q + 1));
    std::string pair;
    while (std::getline(ss, pair, '&')) {
        const auto eq = pair.find('=');
        const std::string k = eq == std::string::npos ? pair : pair.substr(0, eq);
        if (k == key)
            return eq == std::string::npos ? std::string{} : decode_url_component(pair.substr(eq + 1));
    }
    return {};
}

std::vector<std::string> split_path(const std::string &path)
{
    std::vector<std::string> parts;
    std::stringstream ss(path);
    std::string item;
    while (std::getline(ss, item, '/')) {
        if (!item.empty())
            parts.push_back(decode_url_component(item));
    }
    return parts;
}

json parse_body(const std::string &body)
{
    if (body.empty())
        return json::object();
    try {
        return json::parse(body);
    } catch (const std::exception &e) {
        throw ApiError(400, std::string("Request body is not valid JSON: ") + e.what());
    }
}

std::string json_to_config_string(const json &value)
{
    if (value.is_boolean())
        return value.get<bool>() ? "1" : "0";
    if (value.is_number_integer())
        return std::to_string(value.get<long long>());
    if (value.is_number_float()) {
        std::ostringstream oss;
        oss << value.get<double>();
        return oss.str();
    }
    if (value.is_string())
        return value.get<std::string>();
    if (value.is_array() || value.is_object())
        return value.dump();
    if (value.is_null())
        throw ApiError(400, "Config values cannot be null");
    throw ApiError(400, "Unsupported JSON type for a config value");
}

Plater *require_plater()
{
    if (wxGetApp().is_recreating_gui() || wxGetApp().plater() == nullptr)
        throw ApiError(503, "The slicer GUI is not ready");
    return wxGetApp().plater();
}

PresetBundle *require_bundle()
{
    if (wxGetApp().preset_bundle == nullptr)
        throw ApiError(503, "Presets are not loaded yet");
    return wxGetApp().preset_bundle;
}

int parse_int_part(const std::string &text, const char *what)
{
    try {
        size_t idx = 0;
        const int value = std::stoi(text, &idx);
        if (idx != text.size())
            throw std::invalid_argument("trailing");
        return value;
    } catch (...) {
        throw ApiError(400, std::string("Invalid ") + what + ": " + text);
    }
}

json vec3_json(const Vec3d &v)
{
    return json{{"x", v.x()}, {"y", v.y()}, {"z", v.z()}};
}

int object_extruder_1based(const ModelObject *object)
{
    if (object->config.has("extruder"))
        return object->config.extruder();
    if (!object->volumes.empty())
        return object->volumes.front()->extruder_id();
    return 1;
}

int find_object_plate(Plater *plater, int obj_idx)
{
    auto &plates = plater->get_partplate_list();
    ModelObject *object = plater->model().objects[obj_idx];
    if (object->instances.empty())
        return -1;
    return plates.find_instance_belongs(obj_idx, 0);
}

json serialize_object(Plater *plater, int obj_idx)
{
    ModelObject *object = plater->model().objects[obj_idx];
    const BoundingBoxf3 bb = object->bounding_box_exact();
    const Vec3d size = bb.size();
    json instances = json::array();
    for (size_t i = 0; i < object->instances.size(); ++i) {
        ModelInstance *inst = object->instances[i];
        const Vec3d rot = inst->get_rotation();
        instances.push_back({
            {"index", static_cast<int>(i)},
            {"position", vec3_json(inst->get_offset())},
            {"rotation_deg", json{{"x", rot.x() * 180.0 / kPi}, {"y", rot.y() * 180.0 / kPi}, {"z", rot.z() * 180.0 / kPi}}},
            {"scale", vec3_json(inst->get_scaling_factor())},
            {"printable", inst->printable},
        });
    }
    json parts = json::array();
    for (size_t i = 0; i < object->volumes.size(); ++i) {
        ModelVolume *volume = object->volumes[i];
        parts.push_back({
            {"index", static_cast<int>(i)},
            {"name", volume->name},
            {"type", ModelVolume::type_to_string(volume->type())},
            {"extruder", volume->extruder_id()},
        });
    }
    return {
        {"id", obj_idx},
        {"name", object->name},
        {"plate", find_object_plate(plater, obj_idx)},
        {"extruder", object_extruder_1based(object)},
        {"size_mm", vec3_json(size)},
        {"position", object->instances.empty() ? json(nullptr) : vec3_json(object->instances.front()->get_offset())},
        {"instances", instances},
        {"parts", parts},
    };
}

double filament_diameter_mm(const Print *print, const GCodeProcessorResult *gcode, size_t extruder_id)
{
    if (gcode != nullptr && extruder_id < gcode->filament_diameters.size() && gcode->filament_diameters[extruder_id] > 0.f)
        return gcode->filament_diameters[extruder_id];
    if (print != nullptr && !print->config().filament_diameter.values.empty())
        return print->config().filament_diameter.get_at(extruder_id);
    return 1.75;
}

double filament_length_mm(double volume_mm3, double diameter_mm)
{
    if (diameter_mm <= 0.0)
        return 0.0;
    const double area = kPi * diameter_mm * diameter_mm * 0.25;
    return area > 0.0 ? volume_mm3 / area : 0.0;
}

json collect_slice_result(Plater *plater, int plate_idx)
{
    auto &plates = plater->get_partplate_list();
    if (plate_idx < 0 || plate_idx >= plates.get_plate_count())
        throw ApiError(400, "Plate index is out of range");
    PartPlate *plate = plates.get_plate(plate_idx);
    json result = {
        {"plate", plate_idx},
        {"sliced", plate->is_slice_result_valid()},
        {"ready_for_print", plate->is_slice_result_ready_for_print()},
        {"gcode_path", plate->get_gcode_filename()},
        {"tmp_gcode_path", plate->get_tmp_gcode_path()},
    };

    GCodeProcessorResult *gcode_for_stats = plate->get_slice_result();
    if (Print *print = plate->fff_print()) {
        const PrintStatistics &stats = print->print_statistics();
        result["estimated_time"] = stats.estimated_normal_print_time;
        result["estimated_time_silent"] = stats.estimated_silent_print_time;
        result["filament_used_mm"] = stats.total_used_filament;
        result["filament_used_g"] = stats.total_weight;
        json per = json::array();
        // filament_stats stores extruded volume in mm^3, not filament length.
        for (const auto &kv : stats.filament_stats) {
            const double diameter = filament_diameter_mm(print, gcode_for_stats, kv.first);
            per.push_back({
                {"extruder", static_cast<int>(kv.first) + 1},
                {"used_mm", filament_length_mm(kv.second, diameter)},
            });
        }
        result["filament_per_extruder"] = per;
    }

    json warnings = json::array();
    json errors   = json::array();
    if (GCodeProcessorResult *gcode = plate->get_slice_result()) {
        if (result["estimated_time"].get<std::string>().empty()) {
            const float t = gcode->print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)].time;
            if (t > 0.f)
                result["estimated_time_seconds"] = t;
        }
        for (auto &warning : gcode->warnings) {
            json item = {
                {"level", warning.level},
                {"message", warning.msg},
                {"error_code", warning.error_code},
                {"params", warning.params},
            };
            if (warning.level >= 2)
                errors.push_back(item);
            else
                warnings.push_back(item);
        }
        if (gcode->toolpath_outside)
            warnings.push_back({{"level", 1}, {"message", "Toolpath is outside the print bed"}});
    }
    result["warnings"] = warnings;
    result["errors"]   = errors;
    return result;
}

bool preset_is_ai(const Preset &preset)
{
    return preset.is_ai_preset || boost::algorithm::starts_with(preset.name, "[AI] ");
}

std::string preset_group_name(const Preset &preset)
{
    if (preset.is_system || preset.is_default)
        return "system";
    if (preset_is_ai(preset))
        return "ai";
    return "user";
}

Preset::Type preset_type_from_api(const std::string &type)
{
    if (type == "process" || type == "print")
        return Preset::TYPE_PRINT;
    if (type == "filament")
        return Preset::TYPE_FILAMENT;
    if (type == "printer" || type == "machine")
        return Preset::TYPE_PRINTER;
    throw ApiError(400, "type must be process, filament, or printer");
}

PresetCollection &preset_collection_for(PresetBundle *bundle, Preset::Type type)
{
    if (type == Preset::TYPE_PRINT)
        return bundle->prints;
    if (type == Preset::TYPE_FILAMENT)
        return bundle->filaments;
    if (type == Preset::TYPE_PRINTER)
        return bundle->printers;
    throw ApiError(400, "Unsupported preset type");
}

void refresh_preset_ui(Preset::Type type)
{
    if (Tab *tab = wxGetApp().get_tab(type)) {
        tab->update_tab_ui(true);
        tab->update_dirty();
    }
    if (Plater *plater = wxGetApp().plater())
        plater->sidebar().update_all_preset_comboboxes();
}

std::string ineffective_setting_warning(const std::string &key, const DynamicPrintConfig &config)
{
    const bool have_raft = config.has("raft_layers") && config.opt_int("raft_layers") > 0;
    const bool have_support = (config.has("enable_support") && config.opt_bool("enable_support")) || have_raft;
    const SupportType support_type = config.has("support_type") ? config.opt_enum<SupportType>("support_type") : stNormalAuto;
    const bool support_is_tree = config.has("enable_support") && config.opt_bool("enable_support") && is_tree(support_type);

    if (key == "support_critical_regions_only") {
        if (!have_support || !is_auto(support_type))
            return "support_critical_regions_only only applies to normal(auto) and tree(auto) supports";
        return {};
    }
    if (key == "support_threshold_angle" || key == "support_threshold_overlap") {
        if (!have_support || !is_auto(support_type))
            return key + " only applies when supports are enabled and support_type is auto";
        return {};
    }
    if (key == "tree_support_branch_angle" || key == "tree_support_wall_count") {
        if (!support_is_tree)
            return key + " only applies to tree supports";
        return {};
    }
    if (key != "enable_support" && key != "support_type" && boost::algorithm::starts_with(key, "support_") && !have_support)
        return key + " has no effect while supports are disabled";
    if (key != "support_style" && key != "support_type" && boost::algorithm::starts_with(key, "tree_support_") && !support_is_tree)
        return key + " only applies to tree supports";

    if ((key == "brim_width" || key == "brim_object_gap") && config.has("brim_type") &&
        config.opt_enum<BrimType>("brim_type") == btNoBrim)
        return key + " has no effect while brim_type is no_brim";
    if ((key == "skirt_distance" || key == "skirt_loops") && key == "skirt_distance" &&
        config.has("skirt_loops") && config.opt_int("skirt_loops") <= 0)
        return "skirt_distance has no effect while skirt_loops is 0";
    if (key == "brim_width" && config.has("brim_type")) {
        const BrimType brim = config.opt_enum<BrimType>("brim_type");
        if (brim == btAutoBrim || brim == btPainted)
            return "brim_width has no effect for this brim_type";
    }
    if (boost::algorithm::starts_with(key, "ironing_") && key != "ironing_type" && config.has("ironing_type") &&
        config.opt_enum<IroningType>("ironing_type") == IroningType::NoIroning)
        return key + " has no effect while ironing is off";
    return {};
}

json warnings_for_changed_keys(const json &changes)
{
    json warnings = json::array();
    if (!changes.is_object())
        return warnings;
    const DynamicPrintConfig &config = require_bundle()->prints.get_edited_preset().config;
    for (auto it = changes.begin(); it != changes.end(); ++it) {
        if (it.key() == "ok")
            continue;
        const std::string warning = ineffective_setting_warning(it.key(), config);
        if (!warning.empty())
            warnings.push_back(warning);
    }
    return warnings;
}

json apply_print_config_changes(const json &changes, bool allow_any_known_key, bool supports_only)
{
    if (!changes.is_object())
        throw ApiError(400, "Settings body must be a JSON object of key/value pairs");

    PresetBundle *bundle = require_bundle();
    Tab *tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
    DynamicPrintConfig cfg = bundle->prints.get_edited_preset().config;

    for (auto it = changes.begin(); it != changes.end(); ++it) {
        const std::string key = it.key();
        if (key == "ok")
            continue;
        const ConfigOptionDef *def = print_config_def.get(key);
        if (def == nullptr)
            throw ApiError(400, "Unknown config key: " + key);
        if (supports_only && kSupportKeys.count(key) == 0)
            throw ApiError(400, "Key is not a support setting: " + key);
        if (!allow_any_known_key && !supports_only && kAllowlistKeys.count(key) == 0 && kSupportKeys.count(key) == 0)
            throw ApiError(400, "Key is not on the process-settings allowlist: " + key + ". Use POST /v1/config for generic keys.");

        const std::string serialized = json_to_config_string(it.value());
        if (def->type == coEnum && !def->enum_values.empty() && !def->has_enum_value(serialized))
            throw ApiError(400, "Invalid value for " + key + ": " + serialized);
        try {
            cfg.set_deserialize_strict(key, serialized);
        } catch (const std::exception &e) {
            throw ApiError(400, std::string("Could not set ") + key + ": " + e.what());
        }

        if (def->type == coInt || def->type == coFloat) {
            const double v = (def->type == coInt) ? static_cast<double>(cfg.opt_int(key)) : cfg.opt_float(key);
            if (def->min != INT_MIN && v < def->min)
                throw ApiError(400, key + " is below the minimum of " + std::to_string(def->min));
            if (def->max != INT_MAX && v > def->max)
                throw ApiError(400, key + " is above the maximum of " + std::to_string(def->max));
        }
    }

    DynamicPrintConfig full = bundle->full_config();
    full.apply(cfg, true);
    const auto problems = full.validate();
    if (!problems.empty()) {
        std::string msg = "Config validation failed:";
        for (const auto &kv : problems)
            msg += " " + kv.first + ": " + kv.second + ";";
        throw ApiError(400, msg);
    }

    if (tab != nullptr) {
        // Same path as editing the Process tab: write the edited preset, mark it
        // modified, and reload the Process widgets so the on-screen controls change.
        tab->load_config(cfg);
        tab->reload_config();
        tab->update_dirty();
        tab->update();
    } else {
        bundle->prints.get_edited_preset().config.apply(cfg);
        bundle->prints.update_dirty();
    }

    Plater *plater = require_plater();
    plater->on_config_change(bundle->full_config());
    plater->update(false, true);
    return warnings_for_changed_keys(changes);
}

json read_keys_from_full_config(const std::vector<std::string> &keys)
{
    DynamicPrintConfig full = require_bundle()->full_config();
    json values = json::object();
    for (const std::string &key : keys) {
        if (!full.has(key) && print_config_def.get(key) == nullptr)
            throw ApiError(404, "Unknown config key: " + key);
        if (!full.has(key)) {
            values[key] = nullptr;
            continue;
        }
        values[key] = full.opt_serialize(key);
    }
    return values;
}

json handle_status()
{
    Plater *plater = wxGetApp().plater();
    PresetBundle *bundle = wxGetApp().preset_bundle;
    json filaments = json::array();
    if (bundle != nullptr) {
        for (size_t i = 0; i < bundle->filament_presets.size(); ++i)
            filaments.push_back(bundle->filament_presets[i]);
    }
    const bool slicing = plater != nullptr && plater->is_background_process_slicing();
    bool slice_done = false;
    if (plater != nullptr) {
        PartPlate *plate = plater->get_partplate_list().get_curr_plate();
        slice_done = plate != nullptr && plate->is_slice_result_valid();
    }
    return ok_json({
        {"app", "Snapmaker Orca"},
        {"version", std::string(Snapmaker_VERSION)},
        {"project_loaded", plater != nullptr && !plater->model().objects.empty()},
        {"project_name", plater != nullptr ? into_u8(plater->get_project_name()) : ""},
        {"printer_preset", bundle != nullptr ? bundle->printers.get_selected_preset_name() : ""},
        {"process_preset", bundle != nullptr ? bundle->prints.get_selected_preset_name() : ""},
        {"filament_presets", filaments},
        {"slicing", slicing},
        {"slice_done", slice_done},
        {"current_plate", plater != nullptr ? plater->get_partplate_list().get_curr_plate_index() : -1},
        {"plate_count", plater != nullptr ? plater->get_partplate_list().get_plate_count() : 0},
    });
}

json predicted_open_dialog(Plater *plater);
void discard_unsaved_for_open(Plater *plater);
void save_unsaved_for_open(Plater *plater);
void throw_if_blocked_by_dialog();

json handle_open(const json &body)
{
    if (!body.contains("path") || !body["path"].is_string())
        throw ApiError(400, "Missing string field 'path'");
    const std::string path = body["path"].get<std::string>();
    if (path.empty())
        throw ApiError(400, "Path is empty");
    if (!boost::filesystem::exists(path))
        throw ApiError(404, "File not found: " + path);

    Plater *plater = require_plater();
    throw_if_blocked_by_dialog();
    const std::string on_unsaved = body.value("on_unsaved", std::string("ask"));
    if (on_unsaved != "ask" && on_unsaved != "discard" && on_unsaved != "save")
        throw ApiError(400, "on_unsaved must be ask, discard, or save");
    if (on_unsaved == "ask") {
        json pending = predicted_open_dialog(plater);
        if (!pending.is_null() && pending.is_object())
            throw ApiError(409, "Opening this project would ask about unsaved changes.", json{{"blocked_by_dialog", true}, {"dialog", pending}});
    } else if (on_unsaved == "discard") {
        discard_unsaved_for_open(plater);
    } else {
        save_unsaved_for_open(plater);
    }
    const std::string ext = boost::algorithm::to_lower_copy(boost::filesystem::path(path).extension().string());
    const bool replace = body.value("replace", true);
    if (replace)
        plater->new_project(true, true);

    if (ext == ".3mf") {
        plater->load_project(wxString::FromUTF8(path));
    } else if (ext == ".stl" || ext == ".step" || ext == ".stp" || ext == ".obj") {
        const auto loaded = plater->load_files(std::vector<std::string>{path}, LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence, false);
        if (loaded.empty() && plater->model().objects.empty())
            throw ApiError(400, "The file was not loaded: " + path);
    } else {
        throw ApiError(400, "Unsupported file type. Use .3mf, .stl, .step, .stp, or .obj");
    }
    return handle_status();
}

json handle_save(const json &body, bool export_copy)
{
    Plater *plater = require_plater();
    std::string path = body.value("path", std::string{});
    if (path.empty()) {
        path = into_u8(plater->get_project_filename(".3mf"));
        if (path.empty())
            throw ApiError(400, "No path given and the project has no filename yet");
    }
    if (!boost::algorithm::iends_with(path, ".3mf"))
        path += ".3mf";

    const auto parent = boost::filesystem::path(path).parent_path();
    if (!parent.empty() && !boost::filesystem::exists(parent))
        throw ApiError(400, "Output folder does not exist: " + parent.string());

    // Same strategy as File > Save / Save As. Silence alone writes a project
    // without the model meshes.
    const SaveStrategy strategy = SaveStrategy::SplitModel | SaveStrategy::ShareMesh | SaveStrategy::FullPathSources;
    const int rc = plater->export_3mf(boost::filesystem::path(path), strategy);
    if (rc != 0)
        throw ApiError(500, "Failed to save the project as 3MF");
    if (!export_copy) {
        Slic3r::remove_backup(plater->model(), false);
        plater->set_project_filename(wxString::FromUTF8(path));
        plater->up_to_date(true, false);
        plater->up_to_date(true, true);
        wxGetApp().update_saved_preset_from_current_preset();
        plater->reset_project_dirty_after_save();
        plater->update_title_dirty_status();
    }
    boost::system::error_code ec;
    const auto size = boost::filesystem::file_size(path, ec);
    return ok_json({{"path", path}, {"bytes", ec ? 0 : static_cast<std::uint64_t>(size)}});
}

json handle_list_objects()
{
    Plater *plater = require_plater();
    json objects = json::array();
    for (size_t i = 0; i < plater->model().objects.size(); ++i)
        objects.push_back(serialize_object(plater, static_cast<int>(i)));

    json plates = json::array();
    auto &plate_list = plater->get_partplate_list();
    for (int i = 0; i < plate_list.get_plate_count(); ++i) {
        PartPlate *plate = plate_list.get_plate(i);
        json ids = json::array();
        for (ModelObject *object : plate->get_objects_on_this_plate()) {
            for (size_t oi = 0; oi < plater->model().objects.size(); ++oi) {
                if (plater->model().objects[oi] == object)
                    ids.push_back(static_cast<int>(oi));
            }
        }
        plates.push_back({
            {"index", i},
            {"name", plate->get_plate_name()},
            {"object_ids", ids},
            {"sliced", plate->is_slice_result_valid()},
        });
    }
    return ok_json({{"objects", objects}, {"plates", plates}});
}

ModelObject *require_object(Plater *plater, int obj_id)
{
    if (obj_id < 0 || obj_id >= static_cast<int>(plater->model().objects.size()))
        throw ApiError(404, "Object id is out of range");
    return plater->model().objects[obj_id];
}

json handle_set_extruder(int obj_id, const json &body, int part_index)
{
    const int extruder = body.value("extruder", 0);
    if (extruder < 1 || extruder > 4)
        throw ApiError(400, "extruder must be an integer from 1 to 4");

    Plater *plater = require_plater();
    ModelObject *object = require_object(plater, obj_id);
    plater->take_snapshot("AI control: set extruder");

    if (part_index >= 0) {
        if (part_index >= static_cast<int>(object->volumes.size()))
            throw ApiError(404, "Part index is out of range");
        object->volumes[part_index]->config.set_key_value("extruder", new ConfigOptionInt(extruder));
    } else {
        object->config.set_key_value("extruder", new ConfigOptionInt(extruder));
        for (ModelVolume *volume : object->volumes) {
            if (volume->is_model_part())
                volume->config.set_key_value("extruder", new ConfigOptionInt(extruder));
        }
    }
    plater->changed_object(obj_id);
    plater->object_list_changed();
    return ok_json({{"object", serialize_object(plater, obj_id)}});
}

Vec3d read_vec3(const json &value, const char *what)
{
    if (!value.is_object())
        throw ApiError(400, std::string(what) + " must be an object with x, y, and z");
    return Vec3d(value.value("x", 0.0), value.value("y", 0.0), value.value("z", 0.0));
}

ModelVolumeType volume_type_from_api(const std::string &type)
{
    if (type == "support_blocker")
        return ModelVolumeType::SUPPORT_BLOCKER;
    if (type == "support_enforcer")
        return ModelVolumeType::SUPPORT_ENFORCER;
    if (type == "negative")
        return ModelVolumeType::NEGATIVE_VOLUME;
    if (type == "modifier")
        return ModelVolumeType::PARAMETER_MODIFIER;
    throw ApiError(400, "type must be support_blocker, support_enforcer, negative, or modifier");
}

void refresh_volumes_ui(Plater *plater, int obj_id)
{
    if (ObjectList *list = wxGetApp().obj_list()) {
        list->reload_all_plates();
        list->notify_instance_updated(obj_id);
    }
    plater->changed_object(obj_id);
    plater->object_list_changed();
}

json volume_bbox_json(const ModelObject *object, const ModelVolume *volume)
{
    const Transform3d world = (object->instances.empty() ? Transform3d::Identity() : object->instances.front()->get_matrix())
        * volume->get_matrix();
    const BoundingBoxf3 box = volume->mesh().bounding_box().transformed(world);
    return json{{"min", vec3_json(box.min)}, {"max", vec3_json(box.max)}};
}

json serialize_volume(const ModelObject *object, int index)
{
    const ModelVolume *volume = object->volumes[static_cast<size_t>(index)];
    return {
        {"index", index},
        {"name", volume->name},
        {"type", ModelVolume::type_to_string(volume->type())},
        {"bbox", volume_bbox_json(object, volume)},
    };
}

json handle_list_volumes(int obj_id)
{
    Plater *plater = require_plater();
    ModelObject *object = require_object(plater, obj_id);
    json volumes = json::array();
    for (size_t i = 0; i < object->volumes.size(); ++i)
        volumes.push_back(serialize_volume(object, static_cast<int>(i)));
    return ok_json({{"object_id", obj_id}, {"volumes", volumes}});
}

void place_volume_center(ModelObject *object, ModelVolume *volume, const Vec3d &center_mm, const Vec3d &rotate_deg)
{
    if (object->instances.empty())
        throw ApiError(409, "The object has no instance to place the volume against");
    volume->set_rotation(Vec3d(rotate_deg.x() * kPi / 180.0, rotate_deg.y() * kPi / 180.0, rotate_deg.z() * kPi / 180.0));
    const Vec3d local = object->instances.front()->get_matrix().inverse() * center_mm;
    volume->set_offset(local);
}

json handle_add_volume(int obj_id, const json &body)
{
    if (!body.contains("type") || !body["type"].is_string())
        throw ApiError(400, "Need string field 'type'");
    const ModelVolumeType type = volume_type_from_api(body["type"].get<std::string>());

    Plater *plater = require_plater();
    ModelObject *object = require_object(plater, obj_id);
    if (object->instances.empty())
        throw ApiError(409, "The object has no instance");

    TriangleMesh mesh;
    std::string default_name;
    const bool from_stl = body.contains("stl_path");
    if (from_stl) {
        if (!body["stl_path"].is_string() || body["stl_path"].get<std::string>().empty())
            throw ApiError(400, "stl_path must be a non-empty string");
        const std::string path = body["stl_path"].get<std::string>();
        if (!boost::filesystem::exists(path))
            throw ApiError(404, "STL file not found: " + path);
        Model loaded;
        if (!load_stl(path.c_str(), &loaded) || loaded.objects.empty() || loaded.objects.front()->volumes.empty())
            throw ApiError(400, "Could not load STL: " + path);
        mesh = loaded.objects.front()->volumes.front()->mesh();
        default_name = boost::filesystem::path(path).filename().string();
    } else {
        if (!body.contains("shape") || !body["shape"].is_string())
            throw ApiError(400, "Need shape box, cylinder, or sphere, or stl_path");
        if (!body.contains("center_mm") || !body.contains("size_mm"))
            throw ApiError(400, "Primitive volumes need center_mm and size_mm");
        const std::string shape = body["shape"].get<std::string>();
        const Vec3d size = read_vec3(body["size_mm"], "size_mm");
        if (size.x() <= 0.0 || size.y() <= 0.0 || size.z() <= 0.0)
            throw ApiError(400, "size_mm values must be greater than 0");
        if (shape == "box")
            mesh = make_cube(size.x(), size.y(), size.z());
        else if (shape == "cylinder")
            mesh = make_cylinder(0.5 * size.x(), size.z());
        else if (shape == "sphere")
            mesh = make_sphere(0.5 * size.x(), kPi / 90.0);
        else
            throw ApiError(400, "shape must be box, cylinder, or sphere");
        default_name = std::string("Generic-") + shape;
    }

    Vec3d rotate_deg = Vec3d::Zero();
    if (body.contains("rotate_deg"))
        rotate_deg = read_vec3(body["rotate_deg"], "rotate_deg");

    plater->take_snapshot("AI control: add volume");
    ModelVolume *volume = object->add_volume(std::move(mesh), type);
    volume->name = body.value("name", default_name);
    volume->config.set_key_value("extruder", new ConfigOptionInt(0));
    if (!from_stl)
        volume->source.is_from_builtin_objects = true;
    else
        volume->source.input_file = body["stl_path"].get<std::string>();

    if (body.contains("center_mm")) {
        place_volume_center(object, volume, read_vec3(body["center_mm"], "center_mm"), rotate_deg);
    } else {
        if (!from_stl)
            throw ApiError(400, "Primitive volumes need center_mm");
        volume->set_rotation(Vec3d(rotate_deg.x() * kPi / 180.0, rotate_deg.y() * kPi / 180.0, rotate_deg.z() * kPi / 180.0));
        if (!object->volumes.empty())
            volume->set_offset(volume->source.mesh_offset - object->volumes.front()->source.mesh_offset);
    }

    const int index = static_cast<int>(object->volumes.size()) - 1;
    refresh_volumes_ui(plater, obj_id);
    return ok_json({{"object_id", obj_id}, {"volume", serialize_volume(object, index)}});
}

json handle_delete_volume(int obj_id, int index)
{
    Plater *plater = require_plater();
    ModelObject *object = require_object(plater, obj_id);
    if (index < 0 || index >= static_cast<int>(object->volumes.size()))
        throw ApiError(404, "Volume index is out of range");
    if (object->volumes[static_cast<size_t>(index)]->is_model_part())
        throw ApiError(400, "Only non-model volumes can be deleted");

    plater->take_snapshot("AI control: delete volume");
    object->delete_volume(static_cast<size_t>(index));
    refresh_volumes_ui(plater, obj_id);
    return handle_list_volumes(obj_id);
}

json handle_support_paint(int obj_id, const json &body)
{
    if (!body.contains("mode") || !body["mode"].is_string())
        throw ApiError(400, "Need mode block or enforce");
    const std::string mode = body["mode"].get<std::string>();
    EnforcerBlockerType state = EnforcerBlockerType::NONE;
    if (mode == "block")
        state = EnforcerBlockerType::BLOCKER;
    else if (mode == "enforce")
        state = EnforcerBlockerType::ENFORCER;
    else
        throw ApiError(400, "mode must be block or enforce");
    if (!body.contains("box_mm") || !body["box_mm"].is_object() ||
        !body["box_mm"].contains("min") || !body["box_mm"].contains("max"))
        throw ApiError(400, "Need box_mm with min and max");
    const Vec3d box_min = read_vec3(body["box_mm"]["min"], "box_mm.min");
    const Vec3d box_max = read_vec3(body["box_mm"]["max"], "box_mm.max");
    if (box_min.x() > box_max.x() || box_min.y() > box_max.y() || box_min.z() > box_max.z())
        throw ApiError(400, "box_mm min must not be greater than max");

    Plater *plater = require_plater();
    ModelObject *object = require_object(plater, obj_id);
    if (object->instances.empty())
        throw ApiError(409, "The object has no instance");

    plater->take_snapshot("AI control: support paint");
    int painted = 0;
    const Transform3d instance = object->instances.front()->get_matrix();
    for (ModelVolume *volume : object->volumes) {
        if (!volume->is_model_part())
            continue;
        TriangleSelector selector(volume->mesh());
        selector.deserialize(volume->supported_facets.get_data(), false);
        const Transform3d world = instance * volume->get_matrix();
        const indexed_triangle_set &its = volume->mesh().its;
        for (int facet = 0; facet < static_cast<int>(its.indices.size()); ++facet) {
            const auto &tri = its.indices[static_cast<size_t>(facet)];
            const Vec3d centroid = (its.vertices[tri[0]].cast<double>() + its.vertices[tri[1]].cast<double>() + its.vertices[tri[2]].cast<double>()) / 3.0;
            const Vec3d point = world * centroid;
            if (point.x() < box_min.x() || point.x() > box_max.x() ||
                point.y() < box_min.y() || point.y() > box_max.y() ||
                point.z() < box_min.z() || point.z() > box_max.z())
                continue;
            selector.set_facet(facet, state);
            ++painted;
        }
        volume->supported_facets.set(selector);
    }

    refresh_volumes_ui(plater, obj_id);
    return ok_json({{"object_id", obj_id}, {"painted_facets", painted}, {"mode", mode}});
}

json handle_transform(int obj_id, const json &body)
{
    Plater *plater = require_plater();
    ModelObject *object = require_object(plater, obj_id);
    if (object->instances.empty())
        throw ApiError(400, "Object has no instances");

    plater->take_snapshot("AI control: transform");
    const BoundingBoxf3 before = object->bounding_box_exact();
    const Vec3d before_size = before.size();

    Vec3d scale_mul(1.0, 1.0, 1.0);
    bool have_scale = false;
    if (body.contains("scale")) {
        have_scale = true;
        if (body["scale"].is_number()) {
            const double s = body["scale"].get<double>();
            if (s <= 0.0)
                throw ApiError(400, "scale must be greater than 0");
            scale_mul = Vec3d(s, s, s);
        } else if (body["scale"].is_object()) {
            scale_mul.x() = body["scale"].value("x", 1.0);
            scale_mul.y() = body["scale"].value("y", 1.0);
            scale_mul.z() = body["scale"].value("z", 1.0);
            if (scale_mul.x() <= 0 || scale_mul.y() <= 0 || scale_mul.z() <= 0)
                throw ApiError(400, "scale x/y/z must be greater than 0");
        } else {
            throw ApiError(400, "scale must be a number or an object with x/y/z");
        }
    }
    if (body.contains("size_mm")) {
        if (!body["size_mm"].is_object())
            throw ApiError(400, "size_mm must be an object with x/y/z in millimetres");
        have_scale = true;
        const double tx = body["size_mm"].value("x", before_size.x());
        const double ty = body["size_mm"].value("y", before_size.y());
        const double tz = body["size_mm"].value("z", before_size.z());
        if (tx <= 0 || ty <= 0 || tz <= 0)
            throw ApiError(400, "size_mm values must be greater than 0");
        if (before_size.x() <= 1e-6 || before_size.y() <= 1e-6 || before_size.z() <= 1e-6)
            throw ApiError(400, "Object size is too small to resize to an exact millimetre size");
        scale_mul.x() *= tx / before_size.x();
        scale_mul.y() *= ty / before_size.y();
        scale_mul.z() *= tz / before_size.z();
    }

    const bool have_rotate = body.contains("rotate_deg");
    Vec3d rotate_delta(0, 0, 0);
    bool rotate_absolute = body.value("absolute_rotation", false);
    if (have_rotate) {
        if (!body["rotate_deg"].is_object())
            throw ApiError(400, "rotate_deg must be an object with x/y/z in degrees");
        rotate_delta.x() = body["rotate_deg"].value("x", 0.0) * kPi / 180.0;
        rotate_delta.y() = body["rotate_deg"].value("y", 0.0) * kPi / 180.0;
        rotate_delta.z() = body["rotate_deg"].value("z", 0.0) * kPi / 180.0;
    }

    if (!have_scale && !have_rotate)
        throw ApiError(400, "Provide scale, size_mm, and/or rotate_deg");

    for (ModelInstance *inst : object->instances) {
        if (have_scale) {
            Vec3d s = inst->get_scaling_factor();
            s.x() *= scale_mul.x();
            s.y() *= scale_mul.y();
            s.z() *= scale_mul.z();
            inst->set_scaling_factor(s);
        }
        if (have_rotate) {
            if (rotate_absolute)
                inst->set_rotation(rotate_delta);
            else
                inst->set_rotation(inst->get_rotation() + rotate_delta);
        }
    }
    object->invalidate_bounding_box();
    object->ensure_on_bed();
    plater->changed_object(obj_id);
    return ok_json({{"object", serialize_object(plater, obj_id)}});
}

json handle_filaments_get()
{
    PresetBundle *bundle = require_bundle();
    json slots = json::array();
    const auto *colors = bundle->project_config.option<ConfigOptionStrings>("filament_colour");
    const auto *types  = bundle->project_config.option<ConfigOptionStrings>("filament_type");
    for (size_t i = 0; i < bundle->filament_presets.size(); ++i) {
        std::string type;
        if (types != nullptr && i < types->values.size())
            type = types->values[i];
        if (type.empty()) {
            if (const Preset *preset = bundle->filaments.find_preset(bundle->filament_presets[i]))
                type = preset->config.opt_string("filament_type", 0u);
        }
        std::string color;
        if (colors != nullptr && i < colors->values.size())
            color = colors->values[i];
        slots.push_back({
            {"slot", static_cast<int>(i) + 1},
            {"preset", bundle->filament_presets[i]},
            {"type", type},
            {"color", color},
        });
    }
    return ok_json({{"filaments", slots}});
}

json handle_filament_set(int slot_1based, const json &body)
{
    if (slot_1based < 1 || slot_1based > 4)
        throw ApiError(400, "Filament slot must be from 1 to 4");
    PresetBundle *bundle = require_bundle();
    const size_t idx = static_cast<size_t>(slot_1based - 1);
    if (idx >= bundle->filament_presets.size())
        throw ApiError(400, "This printer does not have that filament slot");

    if (body.contains("preset")) {
        if (!body["preset"].is_string())
            throw ApiError(400, "preset must be a string");
        const std::string name = body["preset"].get<std::string>();
        if (bundle->filaments.find_preset(name) == nullptr)
            throw ApiError(404, "Unknown filament preset: " + name);
        bundle->set_filament_preset(idx, name);
        if (Tab *tab = wxGetApp().get_tab(Preset::TYPE_FILAMENT))
            tab->select_preset(name);
    }
    if (body.contains("color")) {
        if (!body["color"].is_string())
            throw ApiError(400, "color must be a string such as #FF0000");
        auto *colors = bundle->project_config.option<ConfigOptionStrings>("filament_colour", true);
        if (colors->values.size() <= idx)
            colors->values.resize(idx + 1, "#FFFFFF");
        colors->values[idx] = body["color"].get<std::string>();
        require_plater()->update_filament_colors_in_full_config();
    }
    if (body.contains("type")) {
        if (!body["type"].is_string())
            throw ApiError(400, "type must be a string such as PLA");
        auto *types = bundle->project_config.option<ConfigOptionStrings>("filament_type", true);
        if (types->values.size() <= idx)
            types->values.resize(idx + 1, "PLA");
        types->values[idx] = body["type"].get<std::string>();
    }

    Plater *plater = require_plater();
    plater->on_filaments_change(bundle->filament_presets.size());
    plater->sidebar().update_all_preset_comboboxes();
    plater->update(true, true);
    return handle_filaments_get();
}

std::string json_text(const json &object, std::initializer_list<const char *> keys)
{
    if (!object.is_object())
        return {};
    for (const char *key : keys) {
        const auto it = object.find(key);
        if (it != object.end() && it->is_string() && !it->get<std::string>().empty())
            return it->get<std::string>();
    }
    return {};
}

bool json_flag(const json &object, std::initializer_list<const char *> keys)
{
    if (!object.is_object())
        return false;
    for (const char *key : keys) {
        const auto it = object.find(key);
        if (it != object.end() && it->is_boolean())
            return it->get<bool>();
    }
    return false;
}

json gateway_raw_devices()
{
    auto service = wxGetApp().gateway_service();
    if (!service)
        return json::array();
    const auto listed = service->request_sync("query.device.list", json::object(), std::chrono::milliseconds(4000));
    json source = listed.error ? json::object() : listed.value;
    if (!source.contains("devices")) {
        const auto current = service->request_sync("query.device.current", json::object(), std::chrono::milliseconds(3000));
        if (!current.error)
            source = current.value;
    }
    if (source.contains("devices") && source["devices"].is_array())
        return source["devices"];
    if (source.contains("result") && source["result"].is_object() && source["result"].contains("devices") &&
        source["result"]["devices"].is_array())
        return source["result"]["devices"];
    return json::array();
}

json gateway_device_list()
{
    json devices = json::array();
    const json raw_devices = gateway_raw_devices();
    const json *items = &raw_devices;
    if (!items->is_array())
        return devices;
    json source = json::object();
    if (auto service = wxGetApp().gateway_service()) {
        const auto current = service->request_sync("query.device.current", json::object(), std::chrono::milliseconds(3000));
        if (!current.error)
            source = current.value;
    }
    const std::string current_sn = json_text(source, {"currentDeviceSn", "sn"});
    for (const auto &item : *items) {
        if (!item.is_object())
            continue;
        const std::string id = json_text(item, {"sn", "deviceSn", "device_sn", "id", "deviceId"});
        if (id.empty())
            continue;
        devices.push_back({
            {"id", id},
            {"sn", id},
            {"name", json_text(item, {"name", "device_name", "deviceName", "nickname"})},
            {"online", json_flag(item, {"online", "isOnline", "connected"})},
            {"connected", !current_sn.empty() && current_sn == id && wxGetApp().gateway_device_connected()},
            {"ip", json_text(item, {"ip", "lanIp", "deviceIp"})},
            {"source", "snapmaker"},
        });
    }
    return devices;
}

json list_devices_json()
{
    json devices = gateway_device_list();
    if (DeviceManager *mgr = wxGetApp().getDeviceManager()) {
        auto add_machine = [&](MachineObject *obj, const std::string &source) {
            if (obj == nullptr)
                return;
            for (const auto &existing : devices) {
                if (existing.value("id", std::string{}) == obj->dev_id)
                    return;
            }
            devices.push_back({
                {"id", obj->dev_id},
                {"sn", obj->dev_id},
                {"name", obj->dev_name},
                {"ip", obj->dev_ip},
                {"online", obj->is_online()},
                {"connection", obj->connection_type()},
                {"source", source},
                {"print_status", obj->print_status},
                {"print_percent", obj->mc_print_percent},
                {"remaining_seconds", obj->mc_left_time},
            });
        };
        for (auto &kv : mgr->get_local_machine_list())
            add_machine(kv.second, "lan");
        for (auto &kv : mgr->get_my_machine_list())
            add_machine(kv.second, "account");
    }

    json gateway = json::object();
    gateway["connected"] = wxGetApp().gateway_device_connected();
    if (auto service = wxGetApp().gateway_service()) {
        const auto current = service->request_sync("query.device.current", json::object(), std::chrono::milliseconds(3000));
        if (!current.error) {
            gateway["current"] = current.value;
            gateway["id"] = json_text(current.value, {"sn", "deviceSn", "serial_number"});
            gateway["name"] = json_text(current.value, {"name", "device_name"});
        }
        std::string model, name;
        std::vector<std::string> nozzles, flows;
        if (Gateway::GatewayDevice::query_machine_info(service, model, nozzles, flows, name)) {
            gateway["name"] = name;
            gateway["model"] = model;
            gateway["nozzle_diameters"] = nozzles;
        }
        const auto snapshot = service->get_device();
        if (!snapshot.error)
            gateway["snapshot"] = snapshot.value;
    }
    return ok_json({{"devices", devices}, {"snapmaker_gateway", gateway}});
}

json gateway_snapshot_data()
{
    auto service = wxGetApp().gateway_service();
    if (!service)
        return json::object();
    const auto snapshot = service->get_device();
    if (snapshot.error || !snapshot.value.is_object())
        return json::object();
    if (snapshot.value.contains("data") && snapshot.value["data"].is_object())
        return snapshot.value["data"];
    return snapshot.value;
}

const json *object_child(const json &object, const char *key)
{
    if (!object.is_object() || !object.contains(key) || !object[key].is_object())
        return nullptr;
    return &object[key];
}

double json_number(const json &value)
{
    if (value.is_number())
        return value.get<double>();
    if (value.is_string()) {
        try {
            return std::stod(value.get<std::string>());
        } catch (...) {
            return 0.0;
        }
    }
    return 0.0;
}

double parse_duration_seconds(const std::string &text)
{
    if (text.empty())
        return 0.0;
    double total = 0.0;
    double number = 0.0;
    bool have_number = false;
    bool any_unit = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (std::isdigit(c) || c == '.') {
            number = number * 10.0 + (c == '.' ? 0.0 : (c - '0'));
            if (c != '.')
                have_number = true;
            continue;
        }
        if (!have_number)
            continue;
        if (c == 'd')
            total += number * 86400.0;
        else if (c == 'h')
            total += number * 3600.0;
        else if (c == 'm')
            total += number * 60.0;
        else if (c == 's')
            total += number;
        else
            continue;
        any_unit = true;
        number = 0.0;
        have_number = false;
    }
    if (!any_unit && have_number)
        return number;
    return total;
}

double sliced_estimated_seconds()
{
    try {
        Plater *plater = wxGetApp().plater();
        if (plater == nullptr)
            return 0.0;
        PartPlate *plate = plater->get_partplate_list().get_curr_plate();
        if (plate == nullptr)
            return 0.0;
        if (Print *print = plate->fff_print()) {
            const double parsed = parse_duration_seconds(print->print_statistics().estimated_normal_print_time);
            if (parsed > 0.0)
                return parsed;
        }
        if (GCodeProcessorResult *gcode = plate->get_slice_result()) {
            const float t = gcode->print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)].time;
            if (t > 0.f)
                return t;
        }
    } catch (...) {
    }
    return 0.0;
}

std::string connected_device_ip()
{
    const json data = gateway_snapshot_data();
    const json *connection = object_child(data, "connection");
    std::string ip = connection == nullptr ? std::string{} : json_text(*connection, {"ip", "lan_ip", "lanIp", "device_ip"});
    if (!ip.empty())
        return ip;

    std::string sn;
    if (connection != nullptr)
        sn = json_text(*connection, {"sn", "deviceSn"});
    if (sn.empty()) {
        const json *identity = object_child(data, "identity");
        if (identity != nullptr)
            sn = json_text(*identity, {"sn", "deviceSn", "serial_number"});
    }
    if (auto service = wxGetApp().gateway_service()) {
        try {
            const auto current = service->request_sync("query.device.current", json::object(), std::chrono::milliseconds(2000));
            if (!current.error) {
                if (sn.empty())
                    sn = json_text(current.value, {"sn", "deviceSn", "serial_number"});
                ip = json_text(current.value, {"ip", "lanIp", "lan_ip"});
                if (!ip.empty())
                    return ip;
            }
        } catch (...) {
        }
    }

    const json raw_devices = gateway_raw_devices();
    if (raw_devices.is_array()) {
        for (const auto &item : raw_devices) {
            if (!item.is_object())
                continue;
            const std::string id = json_text(item, {"sn", "deviceSn", "device_sn", "id"});
            if (!sn.empty() && id != sn)
                continue;
            ip = json_text(item, {"ip", "lanIp", "lan_ip", "deviceIp"});
            if (!ip.empty())
                return ip;
        }
    }

    if (DeviceManager *mgr = wxGetApp().getDeviceManager()) {
        MachineObject *obj = sn.empty() ? nullptr : mgr->get_my_machine(sn);
        if (obj == nullptr)
            obj = mgr->get_selected_machine();
        if (obj != nullptr && !obj->dev_ip.empty())
            return obj->dev_ip;
    }
    return {};
}

std::string connected_device_sn()
{
    const json data = gateway_snapshot_data();
    const json *identity = object_child(data, "identity");
    std::string sn = identity == nullptr ? std::string{} : json_text(*identity, {"sn", "deviceSn", "serial_number"});
    if (!sn.empty())
        return sn;
    if (auto service = wxGetApp().gateway_service()) {
        try {
            const auto current = service->request_sync("query.device.current", json::object(), std::chrono::milliseconds(2000));
            if (!current.error)
                return json_text(current.value, {"sn", "deviceSn", "serial_number"});
        } catch (...) {
        }
    }
    return {};
}

json print_summary_json()
{
    json summary = json::object();
    const json data = gateway_snapshot_data();
    const json *objects = object_child(data, "objects");
    const json *connection = object_child(data, "connection");
    const json *identity = object_child(data, "identity");
    if (identity != nullptr)
        summary["device_name"] = json_text(*identity, {"name", "device_name"});
    if (connection != nullptr) {
        summary["connected"] = json_flag(*connection, {"connected"});
        summary["ip"] = json_text(*connection, {"ip"});
        summary["channel"] = json_text(*connection, {"channel", "primary_channel"});
    } else {
        summary["connected"] = wxGetApp().gateway_device_connected();
    }
    if (!summary.contains("ip") || !summary["ip"].is_string() || summary["ip"].get<std::string>().empty())
        summary["ip"] = connected_device_ip();
    if (objects == nullptr)
        return summary;

    const json *stats = object_child(*objects, "print_stats");
    const json *sd = object_child(*objects, "virtual_sdcard");
    if (stats != nullptr) {
        summary["filename"] = json_text(*stats, {"filename"});
        summary["state"] = json_text(*stats, {"state"});
        if (stats->contains("print_duration"))
            summary["print_duration"] = (*stats)["print_duration"];
        if (stats->contains("total_duration"))
            summary["total_duration"] = (*stats)["total_duration"];
        if (stats->contains("info") && (*stats)["info"].is_object()) {
            const json &info = (*stats)["info"];
            if (info.contains("current_layer"))
                summary["current_layer"] = info["current_layer"];
            if (info.contains("total_layer"))
                summary["total_layer"] = info["total_layer"];
        }
        if (!summary.contains("current_layer") && stats->contains("current_layer"))
            summary["current_layer"] = (*stats)["current_layer"];
        if (!summary.contains("total_layer") && stats->contains("total_layer"))
            summary["total_layer"] = (*stats)["total_layer"];
    }
    if (sd != nullptr) {
        if (!summary.contains("filename") || summary["filename"].get<std::string>().empty())
            summary["filename"] = json_text(*sd, {"file_path", "filename"});
        if (sd->contains("progress"))
            summary["progress"] = (*sd)["progress"];
    }
    if (stats != nullptr && stats->contains("remaining_time"))
        summary["remaining_time"] = (*stats)["remaining_time"];
    else if (objects->contains("print_stats") && (*objects)["print_stats"].is_object() &&
             (*objects)["print_stats"].contains("info") && (*objects)["print_stats"]["info"].is_object() &&
             (*objects)["print_stats"]["info"].contains("remaining_time"))
        summary["remaining_time"] = (*objects)["print_stats"]["info"]["remaining_time"];

    double estimated = sliced_estimated_seconds();
    if (estimated <= 0.0 && stats != nullptr && stats->contains("estimated_time")) {
        if ((*stats)["estimated_time"].is_string())
            estimated = parse_duration_seconds((*stats)["estimated_time"].get<std::string>());
        else
            estimated = json_number((*stats)["estimated_time"]);
    }
    if (estimated <= 0.0 && summary.contains("filename") && summary["filename"].is_string()) {
        const std::string filename = summary["filename"].get<std::string>();
        if (!filename.empty()) {
            if (auto service = wxGetApp().gateway_service()) {
                try {
                    const auto meta = service->request_sync("server.files.metadata", json{{"filename", filename}}, std::chrono::milliseconds(2000));
                    if (!meta.error) {
                        const json *payload = &meta.value;
                        if (meta.value.contains("result") && meta.value["result"].is_object())
                            payload = &meta.value["result"];
                        if (payload->contains("estimated_time")) {
                            if ((*payload)["estimated_time"].is_string())
                                estimated = parse_duration_seconds((*payload)["estimated_time"].get<std::string>());
                            else
                                estimated = json_number((*payload)["estimated_time"]);
                        }
                    }
                } catch (...) {
                }
            }
        }
    }
    if (estimated > 0.0)
        summary["estimated_total"] = estimated;

    double progress = summary.contains("progress") ? json_number(summary["progress"]) : 0.0;
    if (progress > 1.0 && progress <= 100.0)
        progress /= 100.0;
    const double elapsed = summary.contains("print_duration") ? json_number(summary["print_duration"]) : 0.0;
    const double current_layer = summary.contains("current_layer") ? json_number(summary["current_layer"]) : 0.0;
    const double total_layer = summary.contains("total_layer") ? json_number(summary["total_layer"]) : 0.0;

    // Prefer a computed remaining time. The printer's own remaining_time is often far off,
    // especially when this launch has no sliced project loaded.
    if (estimated > 0.0 && elapsed >= 0.0 && elapsed < estimated)
        summary["remaining_time"] = estimated - elapsed;
    else if (current_layer > 0.0 && total_layer > current_layer && elapsed > 0.0)
        summary["remaining_time"] = elapsed * (total_layer - current_layer) / current_layer;
    else if (progress > 0.0 && progress < 1.0 && elapsed > 0.0)
        summary["remaining_time"] = elapsed * (1.0 - progress) / progress;

    json temps = json::object();
    auto add_temp = [&](const char *object_name, const char *label) {
        const json *obj = object_child(*objects, object_name);
        if (obj == nullptr)
            return;
        json one = json::object();
        if (obj->contains("temperature"))
            one["temperature"] = (*obj)["temperature"];
        if (obj->contains("target"))
            one["target"] = (*obj)["target"];
        if (!one.empty())
            temps[label] = one;
    };
    add_temp("extruder", "extruder");
    add_temp("extruder1", "extruder1");
    add_temp("extruder2", "extruder2");
    add_temp("extruder3", "extruder3");
    add_temp("heater_bed", "bed");
    if (!temps.empty())
        summary["temps"] = temps;
    return summary;
}

struct GatewayDeviceRef
{
    std::string id;
    std::string name;
    std::string ip;
};

GatewayDeviceRef find_gateway_device(const std::string &wanted)
{
    GatewayDeviceRef found;
    found.id = wanted;
    if (wanted.empty())
        return found;
    const json devices = gateway_device_list();
    for (const auto &item : devices) {
        if (item.value("id", std::string{}) == wanted || item.value("name", std::string{}) == wanted) {
            found.id = item.value("id", wanted);
            found.name = item.value("name", std::string{});
            found.ip = item.value("ip", std::string{});
            break;
        }
    }
    if (found.ip.empty()) {
        if (DeviceManager *mgr = wxGetApp().getDeviceManager()) {
            MachineObject *obj = mgr->get_my_machine(found.id);
            if (obj == nullptr) {
                for (auto &kv : mgr->get_my_machine_list()) {
                    if (kv.second != nullptr && (kv.second->dev_id == found.id || kv.second->dev_name == wanted)) {
                        obj = kv.second;
                        break;
                    }
                }
            }
            if (obj != nullptr) {
                if (found.name.empty())
                    found.name = obj->dev_name;
                found.ip = obj->dev_ip;
            }
        }
    }
    return found;
}

std::string resolve_gateway_device(const std::string &wanted)
{
    return find_gateway_device(wanted).id;
}

std::string normalize_connect_type(const std::string &type)
{
    if (type.empty())
        return {};
    if (boost::iequals(type, "LAN"))
        return "LAN";
    if (boost::iequals(type, "WAN"))
        return "WAN";
    throw ApiError(400, "type must be LAN or WAN");
}

json raw_gateway_device(const std::string &wanted)
{
    const json devices = gateway_raw_devices();
    if (!devices.is_array())
        return json::object();
    for (const auto &item : devices) {
        if (!item.is_object())
            continue;
        const std::string id = json_text(item, {"sn", "deviceSn", "device_sn", "id", "deviceId"});
        const std::string name = json_text(item, {"name", "device_name", "deviceName", "nickname", "devName"});
        if (id == wanted || name == wanted)
            return item;
    }
    return json::object();
}

void copy_connect_field(json &params, const json &raw, const char *from, const char *to)
{
    if (!raw.is_object() || !raw.contains(from) || raw[from].is_null())
        return;
    if (raw[from].is_string() && raw[from].get<std::string>().empty())
        return;
    params[to] = raw[from];
}

json device_tab_connect_params(const std::string &wanted, const std::string &type_override)
{
    const GatewayDeviceRef device = find_gateway_device(wanted);
    const json raw = raw_gateway_device(wanted);
    std::string type = normalize_connect_type(type_override);
    const std::string ip = !device.ip.empty() ? device.ip : json_text(raw, {"ip", "lanIp", "deviceIp"});
    if (type.empty()) {
        const std::string listed = json_text(raw, {"type", "link_mode", "linkMode"});
        if (listed == "WAN" || listed == "wan")
            type = "WAN";
        else if (listed == "LAN" || listed == "lan")
            type = "LAN";
        else
            type = ip.empty() ? "WAN" : "LAN";
    }

    // Same credential map the Device-tab connect builds in DeviceModel::Dp
    // (WAN) and the LAN endpoint builder: sn, link_mode, and the bind fields.
    json params = {
        {"sn", device.id},
        {"id", device.id},
        {"type", type},
        {"link_mode", type == "LAN" ? "lan" : "wan"},
    };
    if (!device.name.empty()) {
        params["name"] = device.name;
        params["devName"] = device.name;
    }
    if (!ip.empty())
        params["ip"] = ip;
    copy_connect_field(params, raw, "authCode", "authCode");
    copy_connect_field(params, raw, "userid", "userid");
    copy_connect_field(params, raw, "userId", "userid");
    copy_connect_field(params, raw, "code", "code");
    copy_connect_field(params, raw, "accessCode", "accessCode");
    copy_connect_field(params, raw, "clientId", "clientId");
    copy_connect_field(params, raw, "productId", "productId");
    copy_connect_field(params, raw, "deviceId", "deviceId");
    copy_connect_field(params, raw, "userId", "userId");
    copy_connect_field(params, raw, "isBind", "isBind");
    copy_connect_field(params, raw, "port", "port");
    copy_connect_field(params, raw, "ca", "ca");
    copy_connect_field(params, raw, "cert", "cert");
    copy_connect_field(params, raw, "key", "key");
    copy_connect_field(params, raw, "pincode", "pincode");
    copy_connect_field(params, raw, "devName", "devName");
    return params;
}

wxWebView *device_browser()
{
    MainFrame *frame = wxGetApp().mainframe;
    if (frame == nullptr || frame->m_printer_view == nullptr)
        return nullptr;
    return frame->m_printer_view->get_browser();
}

bool device_page_ready(wxWebView *view)
{
    if (view == nullptr)
        return false;
    wxString url;
    try {
        url = view->GetCurrentURL();
    } catch (...) {
        return false;
    }
    if (url.IsEmpty() || url == "about:blank")
        return false;
    return url.Find("device_control") != wxNOT_FOUND || url.Find("flutter_web") != wxNOT_FOUND;
}

bool run_device_script(wxWebView *view, const std::string &script)
{
    if (view == nullptr || !device_page_ready(view))
        return false;
    try {
        return WebView::RunScript(view, wxString::FromUTF8(script));
    } catch (...) {
        return false;
    }
}

json start_device_page_connect(const std::string &wanted, const std::string &type_override = {})
{
    const GatewayDeviceRef device = find_gateway_device(wanted);
    if (device.id.empty())
        throw ApiError(400, "Need a device name or id");
    if (!wxGetApp().gateway_service())
        throw ApiError(503, "The Snapmaker control service is not running");

    MainFrame *frame = wxGetApp().mainframe;
    if (frame != nullptr && !wxGetApp().ai_headless())
        frame->request_select_tab(MainFrame::tpMonitor);

    // The Device page connects through the gateway itself. Send the same
    // gateway connect request, with the bind fields from query.device.list.
    const json params = device_tab_connect_params(device.id, type_override);
    return ok_json({{"selected", device.id}, {"connected", false}, {"connect", params}});
}

json device_connect_status(const std::string &wanted)
{
    const std::string id = find_gateway_device(wanted).id;
    bool connected = false;
    try {
        connected = wxGetApp().gateway_device_connected();
    } catch (...) {
        connected = false;
    }
    std::string current_sn;
    if (auto service = wxGetApp().gateway_service()) {
        try {
            const auto current = service->request_sync("query.device.current", json::object(), std::chrono::milliseconds(1500));
            if (!current.error)
                current_sn = json_text(current.value, {"sn", "deviceSn", "serial_number"});
        } catch (...) {
        }
    }
    const bool matched = connected && (current_sn.empty() || current_sn == id);
    return ok_json({{"selected", id}, {"connected", matched}, {"current", current_sn}});
}

json connect_gateway_device(const std::string &wanted, int timeout_sec, const std::string &type_override = {})
{
    (void) timeout_sec;
    return start_device_page_connect(wanted, type_override);
}

json send_gateway_device_connect(const json &params)
{
    auto service = wxGetApp().gateway_service();
    if (!service)
        throw ApiError(503, "The Snapmaker control service is not running");

    // Read-only discovery. Failures are ignored; the connect method below is
    // the one the gateway already accepted in earlier live tests.
    for (const char *method : {"rpc.discover", "rpc.listMethods", "system.listMethods"}) {
        const auto discovered = service->request_sync(method, json::object(), std::chrono::milliseconds(1500));
        if (!discovered.error)
            break;
    }

    const auto result = service->request_sync("action.device.connect", params, std::chrono::milliseconds(20000));
    if (result.error)
        throw ApiError(502, std::string("Could not connect the printer: ") + result.error.message);
    return result.value;
}

json handle_device_select(const json &body)
{
    std::string wanted = body.value("id", std::string{});
    if (wanted.empty())
        wanted = body.value("sn", std::string{});
    if (wanted.empty())
        wanted = body.value("name", std::string{});
    if (wanted.empty())
        throw ApiError(400, "Need name, id, or sn");
    if (body.contains("type") && !body["type"].is_string())
        throw ApiError(400, "type must be LAN or WAN");
    return connect_gateway_device(wanted, body.value("timeout_sec", 20), body.value("type", std::string{}));
}

bool g_camera_on = false;
std::string g_camera_url;
std::string g_camera_salt;
std::string g_camera_pw;
int g_camera_iterations = 983;

std::string camera_domain()
{
    const json data = gateway_snapshot_data();
    const json *connection = object_child(data, "connection");
    const std::string channel = connection == nullptr ? std::string{} : json_text(*connection, {"channel", "primary_channel"});
    if (boost::icontains(channel, "wan") || boost::icontains(channel, "cloud"))
        return "wan";
    return "lan";
}

std::string lan_camera_frame_url()
{
    const std::string ip = connected_device_ip();
    if (ip.empty())
        return {};
    return "http://" + ip + "/server/files/camera/monitor.jpg";
}

std::string camera_frame_url()
{
    if (!g_camera_url.empty()) {
        if (g_camera_url.rfind("http://", 0) == 0 || g_camera_url.rfind("https://", 0) == 0)
            return g_camera_url;
        const std::string ip = connected_device_ip();
        if (!ip.empty() && g_camera_url.front() == '/')
            return "http://" + ip + g_camera_url;
    }
    return lan_camera_frame_url();
}

bool camera_frame_is_black(const std::string &jpeg)
{
    if (jpeg.size() < 2048)
        return true;
    wxMemoryInputStream stream(jpeg.data(), jpeg.size());
    wxImage image;
    if (!image.LoadFile(stream, wxBITMAP_TYPE_JPEG) || !image.IsOk())
        return jpeg.size() < 20000;
    const int width = image.GetWidth();
    const int height = image.GetHeight();
    if (width <= 0 || height <= 0)
        return true;
    const unsigned char *data = image.GetData();
    if (data == nullptr)
        return true;
    const int step = std::max(1, (width * height) / 4000);
    double sum = 0.0;
    double sum_sq = 0.0;
    int count = 0;
    for (int i = 0; i < width * height; i += step) {
        const int offset = i * 3;
        const double y = 0.2126 * data[offset] + 0.7152 * data[offset + 1] + 0.0722 * data[offset + 2];
        sum += y;
        sum_sq += y * y;
        ++count;
    }
    if (count == 0)
        return true;
    const double mean = sum / count;
    const double variance = std::max(0.0, sum_sq / count - mean * mean);
    return mean < 12.0 && variance < 40.0;
}

bool jpeg_bytes(const std::string &bytes)
{
    return bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF && static_cast<unsigned char>(bytes[1]) == 0xD8;
}

std::vector<unsigned char> decode_salt_bytes(const std::string &salt)
{
    std::vector<unsigned char> out;
    if (salt.size() >= 2 && salt.size() % 2 == 0) {
        bool hex = true;
        for (unsigned char c : salt) {
            if (!std::isxdigit(c))
                hex = false;
        }
        if (hex) {
            for (size_t i = 0; i + 1 < salt.size(); i += 2) {
                const std::string byte = salt.substr(i, 2);
                out.push_back(static_cast<unsigned char>(std::stoul(byte, nullptr, 16)));
            }
            return out;
        }
    }
    out.assign(salt.begin(), salt.end());
    return out;
}

std::string hex_prefix(const std::string &bytes, size_t count)
{
    static const char *digits = "0123456789abcdef";
    std::string out;
    const size_t n = std::min(count, bytes.size());
    for (size_t i = 0; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(bytes[i]);
        if (i)
            out.push_back(' ');
        out.push_back(digits[c >> 4]);
        out.push_back(digits[c & 0x0F]);
    }
    return out;
}

bool find_jpeg(std::string &bytes)
{
    if (jpeg_bytes(bytes))
        return true;
    const size_t limit = std::min(bytes.size(), static_cast<size_t>(4096));
    for (size_t i = 1; i + 1 < limit; ++i) {
        if (static_cast<unsigned char>(bytes[i]) == 0xFF && static_cast<unsigned char>(bytes[i + 1]) == 0xD8) {
            bytes.erase(0, i);
            return true;
        }
    }
    return false;
}

bool decrypt_with_key(const std::string &bytes, const std::string &password, const std::vector<unsigned char> &salt, int iterations, std::string &plain)
{
    if (bytes.size() < 32 || salt.empty() || password.empty())
        return false;
    const DecryptKeyIV key_iv = derive_key_iv(password, salt, iterations > 0 ? iterations : 983);
    if (key_iv.key.size() != 32 || key_iv.iv.size() != 16)
        return false;
    // The Device page skips the first 16 bytes, then AES-256-CBC decrypts the rest
    // with the PBKDF2 key and IV.
    const unsigned char *cipher = reinterpret_cast<const unsigned char *>(bytes.data() + 16);
    const int cipher_len = static_cast<int>(bytes.size() - 16);
    if (cipher_len <= 0 || cipher_len % 16 != 0)
        return false;
    std::vector<unsigned char> out(static_cast<size_t>(cipher_len) + EVP_MAX_BLOCK_LENGTH);
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr)
        return false;
    int out_len = 0;
    int final_len = 0;
    const bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_cbc(), nullptr, key_iv.key.data(), key_iv.iv.data()) == 1 &&
                    EVP_DecryptUpdate(ctx, out.data(), &out_len, cipher, cipher_len) == 1 &&
                    EVP_DecryptFinal_ex(ctx, out.data() + out_len, &final_len) == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok)
        return false;
    plain.assign(reinterpret_cast<char *>(out.data()), static_cast<size_t>(out_len + final_len));
    return find_jpeg(plain);
}

bool decrypt_camera_frame(std::string &bytes, std::string &error, const std::string &content_type)
{
    const std::string sn = connected_device_sn();
    std::vector<unsigned char> salt = decode_salt_bytes(g_camera_salt);
    if (salt.empty() && bytes.size() >= 16 && std::memcmp(bytes.data(), "Salted__", 8) == 0)
        salt.assign(bytes.begin() + 8, bytes.begin() + 16);
    if (salt.empty()) {
        static const unsigned char fallback_salt[] = {149, 92, 52, 243, 91, 38, 72, 68};
        salt.assign(fallback_salt, fallback_salt + sizeof(fallback_salt));
    }

    static const std::string password_suffix = "kN2C6si0OK98p7IibGmJ1bQxY9PLWRQi94mPCxqUVgSr5w6YGGXGBaF5bKb";
    std::string plain;
    std::string key_source = "none";
    if (!sn.empty() && !g_camera_pw.empty() && decrypt_with_key(bytes, sn + g_camera_pw, salt, g_camera_iterations, plain)) {
        key_source = "sn+start_monitor.pw";
        bytes = std::move(plain);
        return true;
    }
    if (!sn.empty() && decrypt_with_key(bytes, sn + password_suffix, salt, 983, plain)) {
        key_source = "sn+device_suffix";
        bytes = std::move(plain);
        return true;
    }

    error = "Camera frame decryption failed"
            " length=" + std::to_string(bytes.size()) +
            " content_type=" + (content_type.empty() ? std::string("unknown") : content_type) +
            " first_bytes=" + hex_prefix(bytes, 16) +
            " key_source=" + key_source +
            " pw_present=" + std::string(g_camera_pw.empty() ? "false" : "true") +
            " salt_present=" + std::string(g_camera_salt.empty() ? "false" : "true") +
            " iterations=" + std::to_string(g_camera_iterations);
    return false;
}

bool download_camera_url(const std::string &url, std::string &jpeg, std::string &error)
{
    unsigned status = 0;
    std::string content_type;
    Http::get(url)
        .timeout_connect(3)
        .timeout_max(8)
        .on_header_callback([&](std::string headers) {
            const auto pos = headers.find("Content-Type:");
            const auto pos2 = headers.find("content-type:");
            const auto at = pos != std::string::npos ? pos : pos2;
            if (at == std::string::npos)
                return;
            content_type = headers.substr(at + 13);
            const auto end = content_type.find_first_of("\r\n");
            if (end != std::string::npos)
                content_type.resize(end);
            while (!content_type.empty() && content_type.front() == ' ')
                content_type.erase(content_type.begin());
        })
        .on_complete([&](std::string body, unsigned http_status) {
            jpeg = std::move(body);
            status = http_status;
        })
        .on_error([&](std::string body, std::string err, unsigned http_status) {
            jpeg = std::move(body);
            status = http_status;
            error = err;
        })
        .perform_sync();
    if (find_jpeg(jpeg))
        return true;
    if (!jpeg.empty() && decrypt_camera_frame(jpeg, error, content_type))
        return true;
    if (error.empty())
        error = "Camera frame was not a JPEG (HTTP " + std::to_string(status) +
                ", length=" + std::to_string(jpeg.size()) +
                ", content_type=" + (content_type.empty() ? std::string("unknown") : content_type) +
                ", first_bytes=" + hex_prefix(jpeg, 16) + ")";
    return false;
}

bool download_camera_frame(std::string &jpeg, std::string &error)
{
    try {
        const std::string primary = camera_frame_url();
        const std::string lan = lan_camera_frame_url();
        if (primary.empty() && lan.empty()) {
            error = "The printer camera address is not available";
            return false;
        }
        if (!primary.empty() && download_camera_url(primary, jpeg, error))
            return true;
        if (!lan.empty() && lan != primary) {
            std::string lan_error;
            std::string lan_jpeg;
            if (download_camera_url(lan, lan_jpeg, lan_error)) {
                jpeg = std::move(lan_jpeg);
                error.clear();
                return true;
            }
            if (!lan_error.empty())
                error += "; LAN fallback: " + lan_error;
        }
        return false;
    } catch (const std::exception &e) {
        error = e.what();
        return false;
    }
}

json set_camera_power(bool on)
{
    auto service = wxGetApp().gateway_service();
    if (!service)
        throw ApiError(503, "The Snapmaker control service is not running");
    if (!wxGetApp().gateway_device_connected())
        throw ApiError(409, "No printer is connected. Select a device first.");
    const char *method = on ? "camera.start_monitor" : "camera.stop_monitor";
    json params = {{"domain", camera_domain()}};
    if (on) {
        params["interval"] = 0;
        params["expect_pw"] = true;
    }
    const auto result = service->request_sync(method, params, std::chrono::milliseconds(8000));
    if (result.error)
        throw ApiError(502, std::string(on ? "Could not turn the camera on: " : "Could not turn the camera off: ") + result.error.message);
    if (on) {
        const json *payload = &result.value;
        if (result.value.contains("result") && result.value["result"].is_object())
            payload = &result.value["result"];
        g_camera_url = json_text(*payload, {"url"});
        g_camera_salt = json_text(*payload, {"salt"});
        g_camera_pw = json_text(*payload, {"pw", "password"});
        if (payload->contains("iterations") && (*payload)["iterations"].is_number())
            g_camera_iterations = static_cast<int>((*payload)["iterations"].get<double>());
        else if (payload->contains("iterations") && (*payload)["iterations"].is_string())
            g_camera_iterations = std::atoi((*payload)["iterations"].get<std::string>().c_str());
    } else {
        g_camera_url.clear();
        g_camera_salt.clear();
        g_camera_pw.clear();
    }
    g_camera_on = on;
    return ok_json({{"on", g_camera_on}, {"domain", camera_domain()}});
}

json camera_state_json()
{
    bool connected = false;
    try {
        connected = wxGetApp().gateway_device_connected();
    } catch (...) {
        connected = false;
    }
    return ok_json({{"on", connected && g_camera_on}, {"connected", connected}});
}

std::string camera_timestamp()
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

json capture_camera_snapshot(const std::string &device_id)
{
    if (!device_id.empty()) {
        const auto current = wxGetApp().gateway_service()
            ? wxGetApp().gateway_service()->request_sync("query.device.current", json::object(), std::chrono::milliseconds(3000))
            : Gateway::GatewayService::ApiResult{};
        const std::string current_sn = current.error ? std::string{} : json_text(current.value, {"sn", "deviceSn", "serial_number"});
        if (!wxGetApp().gateway_device_connected() || (!current_sn.empty() && current_sn != device_id && resolve_gateway_device(device_id) != current_sn))
            start_device_page_connect(device_id);
        if (!wxGetApp().gateway_device_connected())
            throw ApiError(409, "No printer is connected. Select a device first.");
    } else if (!wxGetApp().gateway_device_connected()) {
        throw ApiError(409, "No printer is connected. Select a device first.");
    }

    std::string jpeg;
    std::string error;
    const bool was_on = g_camera_on;
    if (!was_on)
        set_camera_power(true);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    bool got = false;
    bool saw_black = false;
    std::string black_jpeg;
    while (std::chrono::steady_clock::now() < deadline) {
        if (download_camera_frame(jpeg, error)) {
            if (camera_frame_is_black(jpeg)) {
                saw_black = true;
                black_jpeg = jpeg;
                error = "camera warming up, only black frames";
            } else {
                got = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }

    if (!was_on) {
        try {
            set_camera_power(false);
        } catch (...) {
        }
    }
    if (!got && saw_black)
        jpeg = black_jpeg;
    if (!got && !saw_black)
        throw ApiError(504, error.empty() ? "Timed out waiting for a camera frame" : error);

    const std::string stamp = camera_timestamp();
    boost::filesystem::path dir = boost::filesystem::path(data_dir()) / "ai_camera";
    boost::filesystem::create_directories(dir);
    std::string file_stamp = stamp;
    for (char &c : file_stamp) {
        if (c == ':' || c == '-')
            c = '_';
    }
    const boost::filesystem::path path = dir / ("snapshot_" + file_stamp + ".jpg");
    std::ofstream out(path.string(), std::ios::binary);
    if (!out)
        throw ApiError(500, "Could not save the camera snapshot");
    out.write(jpeg.data(), static_cast<std::streamsize>(jpeg.size()));
    out.close();
    if (!got)
        throw ApiError(504, "camera warming up, only black frames", json{{"snapshot_path", path.string()}});

    std::string encoded;
    encoded.resize(boost::beast::detail::base64::encoded_size(jpeg.size()));
    encoded.resize(boost::beast::detail::base64::encode(encoded.data(), jpeg.data(), jpeg.size()));
    return ok_json({
        {"snapshot_path", path.string()},
        {"snapshot_time", stamp},
        {"content_type", "image/jpeg"},
        {"jpeg_base64", encoded},
        {"camera_restored_off", !was_on},
    });
}

bool printer_is_snapmaker_u1()
{
    try {
        const auto *opt = require_bundle()->printers.get_edited_preset().config.option<ConfigOptionString>("printer_model");
        if (opt == nullptr)
            return false;
        return boost::icontains(opt->value, "Snapmaker") && boost::icontains(opt->value, "U1");
    } catch (...) {
        return false;
    }
}

void select_device_if_requested(const json &payload)
{
    if (!payload.contains("device_id") || !payload["device_id"].is_string())
        return;
    const std::string id = payload["device_id"].get<std::string>();
    if (id.empty())
        return;
    DeviceManager *mgr = wxGetApp().getDeviceManager();
    if (mgr == nullptr)
        throw ApiError(503, "The device manager is not available");
    if (!mgr->set_selected_machine(id))
        throw ApiError(404, "Could not select device: " + id);
}

PartPlate *require_ready_plate(Plater *plater)
{
    PartPlate *plate = plater->get_partplate_list().get_curr_plate();
    if (plate == nullptr || !plate->is_slice_result_ready_for_print())
        throw ApiError(409, "The current plate is not sliced, or the toolpath is not ready to print");
    return plate;
}

bool confirm_bed_is_clear()
{
    MessageDialog dlg(wxGetApp().mainframe,
                      _L("An assistant asked to start a print.\n\n"
                         "Confirm that the print bed is clear, the build plate is in place, and it is safe to start.\n\n"
                         "The print will not start unless you click Yes."),
                      _L("Start print?"),
                      wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
    dlg.SetButtonLabel(wxID_YES, _L("Bed is clear, start print"));
    dlg.SetButtonLabel(wxID_NO, _L("Cancel"));
    return dlg.ShowModal() == wxID_YES;
}

std::string sanitize_upload_filename(std::string name)
{
    name = boost::filesystem::path(name).filename().string();
    name = filter_characters(name, "<>[]:/\\|?*\"");
    while (!name.empty() && (name.front() == ' ' || name.front() == '.'))
        name.erase(name.begin());
    while (!name.empty() && name.back() == ' ')
        name.pop_back();
    if (name.empty())
        throw ApiError(400, "filename is empty after removing unsupported characters");
    if (boost::filesystem::path(name).extension() != ".gcode")
        name += ".gcode";
    return name;
}

std::string upload_filename_for_request(Plater *plater, const json &payload)
{
    if (payload.contains("filename")) {
        if (!payload["filename"].is_string())
            throw ApiError(400, "filename must be a string");
        return sanitize_upload_filename(payload["filename"].get<std::string>());
    }
    return sanitize_upload_filename(plater->default_upload_filename());
}

json open_u1_job_dialog(Plater *plater, bool upload_only, const std::string &display_name)
{
    PartPlate *plate = require_ready_plate(plater);
    const std::string source_path = plate->get_tmp_gcode_path();
    if (source_path.empty() || !boost::filesystem::exists(source_path))
        throw ApiError(409, "Sliced G-code is missing. Slice the plate first.");

    nlohmann::json store_payload;
    store_payload["file_path"] = source_path;
    store_payload["file_name"] = display_name;
    store_payload["active_file"] = SSWCP::build_active_file_json(source_path, display_name, false);
    store_payload["filament_mapping"] = SSWCP::build_filament_mapping_json(source_path, display_name);

    const std::string store_id = boost::uuids::to_string(boost::uuids::random_generator()());
    const auto store_result = wxGetApp().gateway_store_preprint_context(store_id, store_payload);
    if (!store_result.ok)
        throw ApiError(502, "Could not prepare the Snapmaker send context: " + store_result.error.message);

    WebPreprintDialog *dialog = new WebPreprintDialog();
    dialog->set_swtich_to_device(false);
    dialog->set_send_page(upload_only);
    dialog->set_gcode_file_name(source_path);
    dialog->set_display_file_name(display_name);
    dialog->set_store_id(store_id);
    wxGetApp().set_web_preprint_dialog(dialog);
    const bool finished = dialog->run();
    dialog->Destroy();
    wxGetApp().set_web_preprint_dialog(nullptr);

    return ok_json({
        {"upload_only", upload_only},
        {"print_started", false},
        {"dialog_finished", finished},
        {"gcode_path", source_path},
        {"filename", display_name},
        {"note", upload_only
                     ? "The job was prepared/uploaded only. Printing was not started. Use POST /v1/print/start with confirm_start_print=true after the owner confirms the bed is clear."
                     : "The existing Snapmaker print preprocessing page was opened after a person confirmed the bed is clear."},
    });
}

json upload_with_printhost(Plater *plater, bool start_print, const std::string &filename)
{
    PartPlate *plate = require_ready_plate(plater);
    DynamicPrintConfig *printer_config = &require_bundle()->printers.get_edited_preset().config;
    PrintHostJob upload_job(printer_config);
    if (upload_job.empty())
        throw ApiError(409, "No printer upload host is configured. Connect the Snapmaker U1 in the Device tab first.");

    upload_job.upload_data.source_path = plate->get_tmp_gcode_path();
    upload_job.upload_data.upload_path = filename;
    upload_job.upload_data.use_3mf = false;
    upload_job.upload_data.post_action = start_print ? PrintHostPostUploadAction::StartPrint : PrintHostPostUploadAction::None;
    wxGetApp().printhost_job_queue().enqueue(std::move(upload_job));
    return ok_json({
        {"queued", true},
        {"print_started", start_print},
        {"upload_only", !start_print},
        {"filename", filename},
        {"note", start_print ? "Upload queued and print start requested after GUI confirmation."
                             : "Upload queued. Printing was not started."},
    });
}

json handle_print_send(const json &payload)
{
    if (payload.value("confirm_start_print", false))
        throw ApiError(400, "POST /v1/print/send never starts a print. Upload or prepare the job here, then call POST /v1/print/start with confirm_start_print=true.");

    Plater *plater = require_plater();
    select_device_if_requested(payload);
    if (payload.value("all_plates", false))
        throw ApiError(400, "Send one plate at a time. Select the plate, slice it, then send.");
    require_ready_plate(plater);

    const std::string filename = upload_filename_for_request(plater, payload);
    if (printer_is_snapmaker_u1() || wxGetApp().gateway_device_connected())
        return open_u1_job_dialog(plater, true, filename);
    if (wxGetApp().physical_printer_connected())
        return upload_with_printhost(plater, false, filename);

    throw ApiError(409, "No Snapmaker/U1 device connection is active. List devices with GET /v1/devices and connect the printer in the app first.");
}

json handle_print_start(const json &payload)
{
    if (!payload.value("confirm_start_print", false))
        throw ApiError(400, "Starting a print requires confirm_start_print=true. The owner must also confirm in the GUI that the print bed is clear.");

    Plater *plater = require_plater();
    select_device_if_requested(payload);
    require_ready_plate(plater);

    if (!confirm_bed_is_clear())
        throw ApiError(403, "Print start cancelled: a person did not confirm that the print bed is clear.");

    const std::string filename = upload_filename_for_request(plater, payload);
    if (printer_is_snapmaker_u1() || wxGetApp().gateway_device_connected())
        return open_u1_job_dialog(plater, false, filename);
    if (wxGetApp().physical_printer_connected())
        return upload_with_printhost(plater, true, filename);

    throw ApiError(409, "No Snapmaker/U1 device connection is active. Connect the printer in the app first.");
}

json handle_print_status(const std::string &device_id, bool auto_connect, bool want_snapshot)
{
    if (auto_connect && !wxGetApp().gateway_device_connected()) {
        std::string wanted = device_id;
        if (wanted.empty()) {
            const json devices = gateway_device_list();
            if (devices.size() == 1)
                wanted = devices.front().value("id", std::string{});
            else if (auto service = wxGetApp().gateway_service()) {
                const auto current = service->request_sync("query.device.current", json::object(), std::chrono::milliseconds(3000));
                if (!current.error)
                    wanted = json_text(current.value, {"sn", "deviceSn", "serial_number"});
            }
        }
        if (!wanted.empty())
            start_device_page_connect(wanted);
    }

    json out = list_devices_json();
    out["summary"] = print_summary_json();
    if (!device_id.empty() && wxGetApp().getDeviceManager() != nullptr) {
        MachineObject *obj = wxGetApp().getDeviceManager()->get_my_machine(device_id);
        if (obj != nullptr) {
            out["device"] = {
                {"id", obj->dev_id},
                {"name", obj->dev_name},
                {"print_status", obj->print_status},
                {"print_percent", obj->mc_print_percent},
                {"remaining_seconds", obj->mc_left_time},
                {"online", obj->is_online()},
            };
        }
    }
    if (want_snapshot) {
        try {
            const json snap = capture_camera_snapshot(device_id);
            out["snapshot_path"] = snap.value("snapshot_path", std::string{});
            out["snapshot_time"] = snap.value("snapshot_time", std::string{});
        } catch (const ApiError &e) {
            out["snapshot_error"] = e.what();
            if (e.extra.is_object() && e.extra.contains("snapshot_path"))
                out["snapshot_path"] = e.extra["snapshot_path"];
        } catch (const std::exception &e) {
            out["snapshot_error"] = e.what();
        }
    }
    return out;
}

json list_presets_json(const std::string &type_name)
{
    PresetBundle *bundle = require_bundle();
    const Preset::Type type = preset_type_from_api(type_name);
    PresetCollection &collection = preset_collection_for(bundle, type);
    json presets = json::array();
    const std::deque<Preset> &all = collection.get_presets();
    for (const Preset &preset : all) {
        if (preset.is_default)
            continue;
        json item = {
            {"name", preset.name},
            {"group", preset_group_name(preset)},
            {"compatible", preset.is_compatible},
            {"visible", preset.is_visible},
        };
        if (type == Preset::TYPE_FILAMENT) {
            json slots = json::array();
            for (size_t i = 0; i < bundle->filament_presets.size(); ++i) {
                if (bundle->filament_presets[i] == preset.name)
                    slots.push_back(static_cast<int>(i) + 1);
            }
            item["selected"] = !slots.empty();
            item["selected_slots"] = slots;
        } else {
            item["selected"] = collection.get_selected_preset_name() == preset.name;
        }
        presets.push_back(item);
    }
    json result = {{"type", type_name}, {"presets", presets}};
    if (type == Preset::TYPE_FILAMENT)
        result["selected"] = bundle->filament_presets;
    else
        result["selected"] = collection.get_selected_preset_name();
    return ok_json(result);
}

json select_preset_json(const json &body)
{
    if (!body.contains("type") || !body["type"].is_string() || !body.contains("name") || !body["name"].is_string())
        throw ApiError(400, "Need string fields 'type' and 'name'");
    const std::string type_name = body["type"].get<std::string>();
    const std::string name = body["name"].get<std::string>();
    const Preset::Type type = preset_type_from_api(type_name);
    PresetBundle *bundle = require_bundle();
    PresetCollection &collection = preset_collection_for(bundle, type);
    if (collection.find_preset(name) == nullptr)
        throw ApiError(404, "Unknown preset: " + name);

    Tab *tab = wxGetApp().get_tab(type);
    if (tab == nullptr)
        throw ApiError(503, "The preset tab is not ready");

    if (type == Preset::TYPE_FILAMENT) {
        if (!body.contains("slot") || !body["slot"].is_number_integer())
            throw ApiError(400, "Filament selection needs slot 1 to 4");
        const int slot = body["slot"].get<int>();
        if (slot < 1 || slot > 4)
            throw ApiError(400, "Filament slot must be from 1 to 4");
        const size_t idx = static_cast<size_t>(slot - 1);
        if (idx >= bundle->filament_presets.size())
            throw ApiError(400, "This printer does not have that filament slot");
        bundle->set_filament_preset(idx, name);
        if (!tab->select_preset(name, false, "", true))
            throw ApiError(409, "Could not select filament preset: " + name);
        Plater *plater = require_plater();
        plater->on_filaments_change(bundle->filament_presets.size());
        plater->sidebar().update_all_preset_comboboxes();
        plater->update_filament_colors_in_full_config();
    } else {
        if (!tab->select_preset(name, false, "", true))
            throw ApiError(409, "Could not select preset: " + name);
        require_plater()->sidebar().update_all_preset_comboboxes();
        require_plater()->on_config_change(bundle->full_config());
    }
    refresh_preset_ui(type);
    return list_presets_json(type_name);
}

void validate_preset_name(const std::string &name)
{
    if (name.empty())
        throw ApiError(400, "Preset name is empty");
    if (name.find_first_of("\\/:*?\"<>|") != std::string::npos)
        throw ApiError(400, "Preset name contains an invalid character");
}

json save_preset_json(const json &body)
{
    if (!body.contains("type") || !body["type"].is_string() || !body.contains("name") || !body["name"].is_string())
        throw ApiError(400, "Need string fields 'type' and 'name'");
    const std::string type_name = body["type"].get<std::string>();
    const std::string name = body["name"].get<std::string>();
    const std::string group = body.value("group", std::string("user"));
    const bool overwrite = body.value("overwrite", false);
    if (group != "user" && group != "ai")
        throw ApiError(400, "group must be user or ai");
    validate_preset_name(name);

    const Preset::Type type = preset_type_from_api(type_name);
    PresetBundle *bundle = require_bundle();
    PresetCollection &collection = preset_collection_for(bundle, type);
    if (Preset *existing = collection.find_preset(name, false, true)) {
        if (existing->is_system || existing->is_default)
            throw ApiError(403, "System presets cannot be overwritten");
        if (!overwrite)
            throw ApiError(409, "Preset already exists. Pass overwrite=true to replace it.");
    }

    Tab *tab = wxGetApp().get_tab(type);
    if (tab == nullptr)
        throw ApiError(503, "The preset tab is not ready");
    tab->save_preset(name);

    Preset *saved = collection.find_preset(name, false, true);
    if (saved == nullptr)
        throw ApiError(500, "Saving the preset failed");
    saved->is_ai_preset = (group == "ai");
    saved->save_info();
    refresh_preset_ui(type);
    return ok_json({
        {"type", type_name},
        {"name", saved->name},
        {"group", preset_group_name(*saved)},
        {"selected", true},
    });
}

json delete_ai_preset_json(const std::string &type_name, const std::string &name)
{
    const Preset::Type type = preset_type_from_api(type_name);
    PresetBundle *bundle = require_bundle();
    PresetCollection &collection = preset_collection_for(bundle, type);
    Preset *preset = collection.find_preset(name, false, true);
    if (preset == nullptr)
        throw ApiError(404, "Unknown preset: " + name);
    if (!preset_is_ai(*preset))
        throw ApiError(403, "Only AI presets can be deleted through this API");

    const bool selected = (type == Preset::TYPE_FILAMENT)
        ? std::find(bundle->filament_presets.begin(), bundle->filament_presets.end(), name) != bundle->filament_presets.end()
        : collection.get_selected_preset_name() == name;

    Tab *tab = wxGetApp().get_tab(type);
    if (selected) {
        if (tab == nullptr)
            throw ApiError(503, "The preset tab is not ready");
        // Select another visible preset first, then remove the AI preset.
        std::string fallback;
        for (const Preset &candidate : collection.get_presets()) {
            if (candidate.name != name && candidate.is_visible && !candidate.is_default) {
                fallback = candidate.name;
                break;
            }
        }
        if (fallback.empty())
            throw ApiError(409, "Cannot delete the only remaining preset");
        if (type == Preset::TYPE_FILAMENT) {
            for (size_t i = 0; i < bundle->filament_presets.size(); ++i) {
                if (bundle->filament_presets[i] == name)
                    bundle->set_filament_preset(i, fallback);
            }
        }
        tab->select_preset(fallback, false, "", true);
    }
    if (!collection.delete_preset(name))
        throw ApiError(500, "Could not delete preset: " + name);
    refresh_preset_ui(type);
    return ok_json({{"deleted", name}, {"type", type_name}, {"group", "ai"}});
}

IMSlider *require_layers_slider(Plater *plater)
{
    GLCanvas3D *canvas = plater->get_preview_canvas3D();
    if (canvas == nullptr)
        throw ApiError(503, "The preview canvas is not ready");
    IMSlider *slider = canvas->get_gcode_viewer().get_layers_slider();
    if (slider == nullptr)
        throw ApiError(503, "The preview layer slider is not ready");
    return slider;
}

void apply_preview_layer_range(Plater *plater)
{
    GLCanvas3D *canvas = plater->get_preview_canvas3D();
    if (canvas == nullptr)
        return;
    canvas->set_as_dirty();
    canvas->render();
}

json preview_layers_json()
{
    Plater *plater = require_plater();
    IMSlider *slider = require_layers_slider(plater);
    const std::vector<double> &zs = plater->get_preview_canvas3D()->get_gcode_viewer().get_layers_zs();
    if (zs.empty() || slider->GetMaxValue() < slider->GetMinValue())
        throw ApiError(409, "No sliced layers are loaded in Preview. Slice the plate and open Preview first.");
    json heights = json::array();
    for (double z : zs)
        heights.push_back(z);
    return ok_json({
        {"layer_count", static_cast<int>(zs.size())},
        {"current_top", slider->GetHigherValue()},
        {"current_bottom", slider->GetLowerValue()},
        {"current_top_z_mm", slider->GetHigherValueD()},
        {"current_bottom_z_mm", slider->GetLowerValueD()},
        {"z_heights", heights},
    });
}

int closest_layer_index(const std::vector<double> &zs, double z_mm)
{
    if (zs.empty())
        return -1;
    int best = 0;
    double best_delta = std::abs(zs[0] - z_mm);
    for (size_t i = 1; i < zs.size(); ++i) {
        const double delta = std::abs(zs[i] - z_mm);
        if (delta < best_delta) {
            best_delta = delta;
            best = static_cast<int>(i);
        }
    }
    return best;
}

json set_preview_layer_json(const json &body)
{
    Plater *plater = require_plater();
    plater->select_view_3D("Preview");
    IMSlider *slider = require_layers_slider(plater);
    const std::vector<double> &zs = plater->get_preview_canvas3D()->get_gcode_viewer().get_layers_zs();
    if (zs.empty())
        throw ApiError(409, "No sliced layers are loaded in Preview. Slice the plate first.");

    const int max_index = static_cast<int>(zs.size()) - 1;
    int top = slider->GetHigherValue();
    int bottom = slider->GetLowerValue();
    if (body.contains("z_mm")) {
        if (!body["z_mm"].is_number())
            throw ApiError(400, "z_mm must be a number");
        top = closest_layer_index(zs, body["z_mm"].get<double>());
    }
    if (body.contains("top")) {
        if (!body["top"].is_number_integer())
            throw ApiError(400, "top must be a layer index");
        top = body["top"].get<int>();
    }
    if (body.contains("bottom")) {
        if (!body["bottom"].is_number_integer())
            throw ApiError(400, "bottom must be a layer index");
        bottom = body["bottom"].get<int>();
    }
    if (!body.contains("top") && !body.contains("z_mm") && !body.contains("bottom"))
        throw ApiError(400, "Need top, bottom, or z_mm");
    if (top < 0 || top > max_index || bottom < 0 || bottom > max_index)
        throw ApiError(400, "Layer index is outside 0.." + std::to_string(max_index));
    if (bottom > top)
        throw ApiError(400, "bottom cannot be above top");

    slider->SetSelectionSpan(bottom, top);
    apply_preview_layer_range(plater);
    return preview_layers_json();
}

std::string capture_preview_png(int &width, int &height)
{
    Plater *plater = require_plater();
    plater->select_view_3D("Preview");
    GLCanvas3D *canvas = plater->get_preview_canvas3D();
    if (canvas == nullptr)
        throw ApiError(503, "The preview canvas is not ready");
    apply_preview_layer_range(plater);

    const Size size = canvas->get_canvas_size();
    width = size.get_width();
    height = size.get_height();
    if (width <= 0 || height <= 0)
        throw ApiError(409, "The preview canvas has no size yet");

    std::vector<unsigned char> rgba(static_cast<size_t>(width) * static_cast<size_t>(height) * 4, 0);
    ::glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());

    wxImage image(width, height);
    image.InitAlpha();
    for (int y = 0; y < height; ++y) {
        const int src_y = height - 1 - y;
        for (int x = 0; x < width; ++x) {
            const size_t offset = (static_cast<size_t>(src_y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
            image.SetRGB(x, y, rgba[offset], rgba[offset + 1], rgba[offset + 2]);
            image.SetAlpha(x, y, rgba[offset + 3]);
        }
    }

    wxMemoryOutputStream stream;
    if (!image.SaveFile(stream, wxBITMAP_TYPE_PNG))
        throw ApiError(500, "Could not encode the preview screenshot as PNG");
    wxStreamBuffer *buffer = stream.GetOutputStreamBuffer();
    return std::string(static_cast<const char *>(buffer->GetBufferStart()), buffer->GetBufferSize());
}

json preview_screenshot_json()
{
    int width = 0;
    int height = 0;
    const std::string png = capture_preview_png(width, height);
    std::string encoded;
    encoded.resize(boost::beast::detail::base64::encoded_size(png.size()));
    encoded.resize(boost::beast::detail::base64::encode(encoded.data(), png.data(), png.size()));
    return ok_json({
        {"content_type", "image/png"},
        {"width", width},
        {"height", height},
        {"png_base64", encoded},
    });
}

json switch_view_json(const json &body)
{
    if (!body.contains("tab") || !body["tab"].is_string())
        throw ApiError(400, "Need string field 'tab' with prepare or preview");
    const std::string tab = body["tab"].get<std::string>();
    Plater *plater = require_plater();
    if (tab == "prepare" || tab == "3d") {
        plater->select_view_3D("3D");
    } else if (tab == "preview") {
        plater->select_view_3D("Preview");
    } else {
        throw ApiError(400, "tab must be prepare or preview");
    }
    return ok_json({
        {"tab", tab == "preview" ? "preview" : "prepare"},
        {"preview_shown", plater->is_preview_shown()},
    });
}

void start_slice_like_gui(Plater *plater, bool all_plates)
{
    const DynamicPrintConfig &config = require_bundle()->full_config();
    auto &print = plater->get_partplate_list().get_current_fff_print();
    const int num_extruders = static_cast<int>(require_bundle()->filament_presets.size());
    Model::setExtruderParams(config, num_extruders);
    Model::setPrintSpeedTable(config, print.config());

    if (all_plates) {
        if (!plater->guard_before_slice_all())
            throw ApiError(409, "Slice all was blocked by the slicer guard");
    } else if (!plater->guard_before_slice_plate()) {
        throw ApiError(409, "Slice was blocked by the slicer guard");
    }
    if (!plater->reslice(all_plates ? "ai_control_api_all" : "ai_control_api"))
        throw ApiError(500, "Slicing did not start");
}

std::mutex g_dialog_mutex;
json g_dialog_snapshot = json::array();
std::atomic<bool> g_modal_showing{false};
std::map<std::string, std::string> g_dialog_reads;

std::string fnv1a_hex(const std::string &text)
{
    unsigned long long hash = 14695981039346656037ull;
    for (unsigned char c : text) {
        hash ^= c;
        hash *= 1099511628211ull;
    }
    std::ostringstream out;
    out << std::hex << hash;
    return out.str();
}

bool text_is_print_related(const std::string &text)
{
    const std::string lower = boost::algorithm::to_lower_copy(text);
    return lower.find("print") != std::string::npos ||
           lower.find("bed is clear") != std::string::npos ||
           lower.find("send g-code") != std::string::npos ||
           lower.find("send gcode") != std::string::npos;
}

void collect_dialog_widgets(wxWindow *window, json &messages, json &buttons, json &checkboxes)
{
    if (window == nullptr)
        return;
    if (auto *text = dynamic_cast<wxStaticText *>(window)) {
        const std::string label = into_u8(text->GetLabel());
        if (!label.empty())
            messages.push_back(label);
    } else if (auto *button = dynamic_cast<wxButton *>(window)) {
        const std::string label = into_u8(button->GetLabel());
        if (!label.empty())
            buttons.push_back(label);
    } else if (dynamic_cast<Button *>(window) != nullptr) {
        const std::string label = into_u8(window->GetLabel());
        if (!label.empty())
            buttons.push_back(label);
    } else if (auto *check = dynamic_cast<wxCheckBox *>(window)) {
        checkboxes.push_back({{"label", into_u8(check->GetLabel())}, {"checked", check->GetValue()}});
    } else if (auto *toggle = dynamic_cast<wxBitmapToggleButton *>(window)) {
        std::string label = into_u8(toggle->GetLabel());
        if (label.empty())
            label = "Remember my choice";
        checkboxes.push_back({{"label", label}, {"checked", toggle->GetValue()}});
    }
    for (wxWindow *child : window->GetChildren())
        collect_dialog_widgets(child, messages, buttons, checkboxes);
}

wxWindow *find_dialog_button(wxWindow *window, const std::string &wanted)
{
    if (window == nullptr)
        return nullptr;
    const std::string label = into_u8(window->GetLabel());
    if (!label.empty() && boost::algorithm::iequals(label, wanted) &&
        (dynamic_cast<wxButton *>(window) != nullptr || dynamic_cast<Button *>(window) != nullptr))
        return window;
    for (wxWindow *child : window->GetChildren()) {
        if (wxWindow *found = find_dialog_button(child, wanted))
            return found;
    }
    return nullptr;
}

json describe_dialog(wxDialog *dialog)
{
    json messages = json::array();
    json buttons = json::array();
    json checkboxes = json::array();
    json tables = json::array();
    collect_dialog_widgets(dialog, messages, buttons, checkboxes);
    if (auto *unsaved = dynamic_cast<UnsavedChangesDialog *>(dialog)) {
        json rows = json::array();
        for (const PresetItem &item : unsaved->preset_items()) {
            rows.push_back({
                {"group", into_u8(item.group_name.empty() ? item.category_name : item.group_name)},
                {"setting", into_u8(item.option_name)},
                {"old_value", into_u8(item.old_value)},
                {"new_value", into_u8(item.new_value)},
            });
        }
        tables.push_back({{"name", "unsaved_changes"}, {"rows", rows}});
    }
    const std::string id = std::to_string(reinterpret_cast<uintptr_t>(dialog));
    json described = {
        {"id", id},
        {"title", into_u8(dialog->GetTitle())},
        {"messages", messages},
        {"tables", tables},
        {"checkboxes", checkboxes},
        {"buttons", buttons},
    };
    described["content_hash"] = fnv1a_hex(described.dump());
    std::string blob = described.value("title", std::string{});
    for (const auto &message : messages)
        blob += " " + message.get<std::string>();
    described["print_related"] = text_is_print_related(blob);
    described["respond_allowed"] = !described.value("print_related", false);
    return described;
}

void refresh_dialog_snapshot()
{
    json dialogs = json::array();
    bool modal = any_modal_dialog_showing();
    for (wxWindowList::compatibility_iterator node = wxTopLevelWindows.GetFirst(); node; node = node->GetNext()) {
        wxDialog *dialog = dynamic_cast<wxDialog *>(node->GetData());
        if (dialog == nullptr || !dialog->IsShown())
            continue;
        if (!dialog->IsModal() && !modal)
            continue;
        if (dialog->IsModal() || modal)
            dialogs.push_back(describe_dialog(dialog));
    }
    if (wxDialog *top = top_active_modal_dialog()) {
        bool listed = false;
        const std::string id = std::to_string(reinterpret_cast<uintptr_t>(top));
        for (const auto &item : dialogs) {
            if (item.value("id", std::string{}) == id)
                listed = true;
        }
        if (!listed)
            dialogs.push_back(describe_dialog(top));
        modal = true;
    }
    std::lock_guard<std::mutex> lock(g_dialog_mutex);
    g_dialog_snapshot = dialogs;
    g_modal_showing = modal || !dialogs.empty();
}

json dialog_snapshot()
{
    std::lock_guard<std::mutex> lock(g_dialog_mutex);
    return g_dialog_snapshot;
}

json blocked_by_dialog_payload()
{
    json dialogs = dialog_snapshot();
    json first = dialogs.empty() ? json::object() : dialogs.front();
    return json{{"blocked_by_dialog", true}, {"dialog", first}, {"dialogs", dialogs}};
}

void throw_if_blocked_by_dialog()
{
    if (!g_modal_showing.load())
        return;
    throw ApiError(409, "A modal dialog is open. Read GET /v1/dialogs and answer it before continuing.", blocked_by_dialog_payload());
}

json list_dialogs_json_from_snapshot()
{
    json dialogs = dialog_snapshot();
    {
        std::lock_guard<std::mutex> lock(g_dialog_mutex);
        for (const auto &dialog : dialogs)
            g_dialog_reads[dialog.value("id", std::string{})] = dialog.value("content_hash", std::string{});
    }
    return ok_json({{"dialogs", dialogs}});
}

json list_dialogs_json()
{
    refresh_dialog_snapshot();
    return list_dialogs_json_from_snapshot();
}

json respond_dialog_json(const std::string &id, const json &body)
{
    if (!body.contains("button") || !body["button"].is_string())
        throw ApiError(400, "Need string field 'button'");
    if (!body.contains("content_hash") || !body["content_hash"].is_string())
        throw ApiError(400, "Need content_hash from GET /v1/dialogs");
    refresh_dialog_snapshot();
    wxDialog *target = nullptr;
    for (wxWindowList::compatibility_iterator node = wxTopLevelWindows.GetFirst(); node; node = node->GetNext()) {
        wxDialog *dialog = dynamic_cast<wxDialog *>(node->GetData());
        if (dialog != nullptr && std::to_string(reinterpret_cast<uintptr_t>(dialog)) == id) {
            target = dialog;
            break;
        }
    }
    if (target == nullptr)
        throw ApiError(404, "No open dialog with that id");
    json described = describe_dialog(target);
    if (described.value("print_related", false))
        throw ApiError(403, "This dialog is related to sending or starting a print. The API will not click it.", {{"dialog", described}});
    const std::string hash = body["content_hash"].get<std::string>();
    if (hash != described.value("content_hash", std::string{}))
        throw ApiError(409, "content_hash does not match the current dialog. Read GET /v1/dialogs again.");
    {
        std::lock_guard<std::mutex> lock(g_dialog_mutex);
        auto it = g_dialog_reads.find(id);
        if (it == g_dialog_reads.end() || it->second != hash)
            throw ApiError(409, "Read GET /v1/dialogs before responding to this dialog.");
    }
    if (body.contains("checkbox") && body["checkbox"].is_boolean()) {
        const bool checked = body["checkbox"].get<bool>();
        std::function<void(wxWindow *)> set_checks = [&](wxWindow *window) {
            if (auto *check = dynamic_cast<wxCheckBox *>(window))
                check->SetValue(checked);
            else if (auto *toggle = dynamic_cast<wxBitmapToggleButton *>(window))
                toggle->SetValue(checked);
            for (wxWindow *child : window->GetChildren())
                set_checks(child);
        };
        set_checks(target);
    }
    const std::string button = body["button"].get<std::string>();
    wxWindow *found = find_dialog_button(target, button);
    if (found == nullptr)
        throw ApiError(404, "No button labelled: " + button);
    // Button::sendButtonEvent() is private. Post the same click event the
    // control emits, using the public wxWidgets event path.
    wxCommandEvent event(wxEVT_COMMAND_BUTTON_CLICKED, found->GetId());
    event.SetEventObject(found);
    found->ProcessWindowEvent(event);
    refresh_dialog_snapshot();
    return ok_json({{"clicked", button}, {"id", id}});
}

json unsaved_preset_rows()
{
    json rows = json::array();
    if (wxGetApp().preset_bundle == nullptr)
        return rows;
    PrinterTechnology tech = wxGetApp().preset_bundle->printers.get_edited_preset().printer_technology();
    for (Tab *tab : wxGetApp().tabs_list) {
        if (tab == nullptr || !tab->supports_printer_technology(tech) || !tab->current_preset_is_dirty())
            continue;
        PresetCollection *presets = tab->get_presets();
        if (presets == nullptr)
            continue;
        for (const std::string &key : presets->current_dirty_options()) {
            rows.push_back({
                {"group", presets->get_edited_preset().name},
                {"setting", key},
                {"old_value", presets->get_selected_preset().config.has(key) ? presets->get_selected_preset().config.opt_serialize(key) : ""},
                {"new_value", presets->get_edited_preset().config.has(key) ? presets->get_edited_preset().config.opt_serialize(key) : ""},
            });
        }
    }
    return rows;
}

json predicted_open_dialog(Plater *plater)
{
    const bool project_dirty = !plater->up_to_date(false, false);
    const bool presets_dirty = wxGetApp().has_current_preset_changes();
    if (!project_dirty && !presets_dirty)
        return json();
    json dialog = {
        {"id", "pending-open"},
        {"title", project_dirty ? "Snapmaker Orca - Save" : "Load project"},
        {"messages", json::array()},
        {"tables", json::array()},
        {"checkboxes", json::array({{{"label", "Remember my choice"}, {"checked", false}}})},
        {"buttons", json::array()},
        {"print_related", false},
        {"respond_allowed", false},
        {"pending", true},
    };
    if (project_dirty) {
        dialog["messages"].push_back("The current project has unsaved changes, save it before continue?");
        dialog["buttons"] = json::array({"Yes", "No", "Cancel"});
    }
    if (presets_dirty) {
        dialog["messages"].push_back("Some presets are modified.");
        dialog["tables"].push_back({{"name", "unsaved_changes"}, {"rows", unsaved_preset_rows()}});
        dialog["buttons"] = json::array({"Discard", "Save"});
    }
    dialog["content_hash"] = fnv1a_hex(dialog.dump());
    return dialog;
}

void discard_unsaved_for_open(Plater *plater)
{
    for (Tab *tab : wxGetApp().tabs_list) {
        if (tab != nullptr && tab->current_preset_is_dirty() && tab->get_presets() != nullptr)
            tab->get_presets()->discard_current_changes();
    }
    plater->up_to_date(true, false);
}

void save_unsaved_for_open(Plater *plater)
{
    if (!plater->up_to_date(false, false)) {
        if (plater->get_project_filename(".3mf").empty())
            throw ApiError(409, "The project has unsaved changes and no filename. Save it first, or pass on_unsaved=discard.");
        const int saved = plater->save_project(false);
        if (saved == wxID_CANCEL || saved == wxID_NO || !plater->up_to_date(false, false))
            throw ApiError(409, "Could not save the current project");
    }
    for (Tab *tab : wxGetApp().tabs_list) {
        if (tab != nullptr && tab->current_preset_is_dirty())
            throw ApiError(409, "Preset changes are still unsaved. Save those presets in the GUI, or pass on_unsaved=discard.");
    }
}

json dispatch_on_main_impl(const std::string &method, const std::string &target, const std::string &body);
json run_on_main_thread(const std::string &method, const std::string &target, const std::string &body);
json finish_device_connect(const std::string &wanted, int timeout_sec, json started);
bool headless_endpoint_allowed(const std::string &method, const std::string &path);

json dispatch_on_main(const std::string &method, const std::string &target, const std::string &body)
{
    try {
        return dispatch_on_main_impl(method, target, body);
    } catch (const ApiError &) {
        throw;
    } catch (const std::exception &e) {
        throw ApiError(500, e.what());
    } catch (...) {
        throw ApiError(500, "Unknown error in the slicer API handler");
    }
}

json dispatch_on_main_impl(const std::string &method, const std::string &target, const std::string &body)
{
    const std::string path = path_only(target);
    const auto parts = split_path(path);
    const json payload = (method == "POST" || method == "PUT" || method == "PATCH") ? parse_body(body) : json::object();

    if (parts.size() >= 1 && parts[0] != "v1")
        throw ApiError(404, "Unknown path. All endpoints start with /v1/");

    if (method == "GET" && (path == "/v1/status" || path == "/v1"))
        return handle_status();
    if (method == "POST" && path == "/v1/shutdown") {
        if (!wxGetApp().ai_headless())
            throw ApiError(404, "Unknown endpoint: POST /v1/shutdown");
        wxGetApp().CallAfter([]() {
            if (wxGetApp().mainframe != nullptr)
                wxGetApp().mainframe->Close(true);
            else
                wxGetApp().ExitMainLoop();
        });
        return ok_json({{"shutting_down", true}});
    }

    if (method == "GET" && path == "/v1/dialogs")
        return list_dialogs_json();
    if (method == "POST" && parts.size() == 4 && parts[1] == "dialogs" && parts[3] == "respond")
        return respond_dialog_json(parts[2], payload);

    if (method != "GET")
        throw_if_blocked_by_dialog();

    if (method == "POST" && path == "/v1/project/open")
        return handle_open(payload);
    if (method == "POST" && path == "/v1/project/save")
        return handle_save(payload, false);
    if (method == "POST" && path == "/v1/project/export")
        return handle_save(payload, true);

    if (method == "GET" && (path == "/v1/objects" || path == "/v1/project"))
        return handle_list_objects();

    if (parts.size() == 4 && parts[1] == "objects" && parts[3] == "extruder" && method == "POST")
        return handle_set_extruder(parse_int_part(parts[2], "object id"), payload, -1);
    if (parts.size() == 6 && parts[1] == "objects" && parts[3] == "parts" && parts[5] == "extruder" && method == "POST")
        return handle_set_extruder(parse_int_part(parts[2], "object id"), payload, parse_int_part(parts[4], "part index"));
    if (parts.size() == 4 && parts[1] == "objects" && parts[3] == "transform" && method == "POST")
        return handle_transform(parse_int_part(parts[2], "object id"), payload);
    if (parts.size() == 4 && parts[1] == "objects" && parts[3] == "volumes" && method == "GET")
        return handle_list_volumes(parse_int_part(parts[2], "object id"));
    if (parts.size() == 4 && parts[1] == "objects" && parts[3] == "volumes" && method == "POST")
        return handle_add_volume(parse_int_part(parts[2], "object id"), payload);
    if (parts.size() == 5 && parts[1] == "objects" && parts[3] == "volumes" && method == "DELETE")
        return handle_delete_volume(parse_int_part(parts[2], "object id"), parse_int_part(parts[4], "volume index"));
    if (parts.size() == 4 && parts[1] == "objects" && parts[3] == "support_paint" && method == "POST")
        return handle_support_paint(parse_int_part(parts[2], "object id"), payload);

    if (method == "POST" && path == "/v1/arrange") {
        Plater *plater = require_plater();
        plater->arrange();
        return ok_json({{"started", true}, {"note", "Arrange runs as a background job. Poll GET /v1/status or GET /v1/objects."}});
    }
    if (method == "POST" && path == "/v1/orient") {
        Plater *plater = require_plater();
        if (payload.contains("object_id")) {
            const int obj_id = payload["object_id"].get<int>();
            require_object(plater, obj_id);
        }
        plater->orient();
        return ok_json({{"started", true}, {"note", "Orient runs as a background job. Poll GET /v1/objects."}});
    }

    if (method == "GET" && path == "/v1/filaments")
        return handle_filaments_get();
    if (parts.size() == 3 && parts[1] == "filaments" && (method == "POST" || method == "PUT"))
        return handle_filament_set(parse_int_part(parts[2], "filament slot"), payload);

    if (method == "GET" && path == "/v1/presets") {
        const std::string type_name = query_value(target, "type");
        if (type_name.empty())
            throw ApiError(400, "Need query parameter type=process, filament, or printer");
        return list_presets_json(type_name);
    }
    if (method == "POST" && path == "/v1/presets/select")
        return select_preset_json(payload);
    if (method == "POST" && path == "/v1/presets/save")
        return save_preset_json(payload);
    if (method == "DELETE" && parts.size() >= 4 && parts[1] == "presets") {
        std::string name = parts[3];
        for (size_t i = 4; i < parts.size(); ++i)
            name += "/" + parts[i];
        return delete_ai_preset_json(parts[2], name);
    }
    if (method == "POST" && path == "/v1/view")
        return switch_view_json(payload);
    if (method == "GET" && path == "/v1/preview/layers") {
        require_plater()->select_view_3D("Preview");
        return preview_layers_json();
    }
    if (method == "POST" && path == "/v1/preview/layer")
        return set_preview_layer_json(payload);
    if (method == "GET" && path == "/v1/preview/screenshot")
        return preview_screenshot_json();

    if (method == "GET" && path == "/v1/supports") {
        std::vector<std::string> keys(kSupportKeys.begin(), kSupportKeys.end());
        std::sort(keys.begin(), keys.end());
        return ok_json({{"settings", read_keys_from_full_config(keys)}});
    }
    if (method == "POST" && path == "/v1/supports") {
        json warnings = apply_print_config_changes(payload, false, true);
        std::vector<std::string> keys(kSupportKeys.begin(), kSupportKeys.end());
        std::sort(keys.begin(), keys.end());
        json result = {{"settings", read_keys_from_full_config(keys)}};
        if (!warnings.empty())
            result["warnings"] = warnings;
        return ok_json(result);
    }

    if (method == "GET" && path == "/v1/settings") {
        std::vector<std::string> keys(kAllowlistKeys.begin(), kAllowlistKeys.end());
        keys.insert(keys.end(), kSupportKeys.begin(), kSupportKeys.end());
        std::sort(keys.begin(), keys.end());
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
        const std::string requested = query_value(target, "keys");
        if (!requested.empty()) {
            keys.clear();
            std::stringstream ss(requested);
            std::string key;
            while (std::getline(ss, key, ',')) {
                if (!key.empty())
                    keys.push_back(key);
            }
        }
        return ok_json({{"settings", read_keys_from_full_config(keys)}});
    }
    if (method == "POST" && path == "/v1/settings") {
        json warnings = apply_print_config_changes(payload, false, false);
        json result = {{"settings", payload}};
        if (!warnings.empty())
            result["warnings"] = warnings;
        return ok_json(result);
    }

    if (parts.size() == 3 && parts[1] == "config" && method == "GET")
        return ok_json({{"key", parts[2]}, {"value", read_keys_from_full_config({parts[2]})[parts[2]]}});
    if (method == "POST" && path == "/v1/config") {
        json warnings = apply_print_config_changes(payload, true, false);
        json result = {{"updated", payload}};
        if (!warnings.empty())
            result["warnings"] = warnings;
        return ok_json(result);
    }
    if (parts.size() == 3 && parts[1] == "config" && method == "POST") {
        json one = json::object();
        one[parts[2]] = payload.contains("value") ? payload["value"] : payload;
        json warnings = apply_print_config_changes(one, true, false);
        json result = {{"key", parts[2]}, {"value", read_keys_from_full_config({parts[2]})[parts[2]]}};
        if (!warnings.empty())
            result["warnings"] = warnings;
        return ok_json(result);
    }

    if (method == "POST" && path == "/v1/slice") {
        Plater *plater = require_plater();
        const bool all_plates = payload.value("all_plates", false);
        if (all_plates) {
            if (!plater->has_sliceable_plate_for_slice_all())
                throw ApiError(409, "No plate is ready to slice");
            plater->select_plate(0);
        } else if (payload.contains("plate")) {
            const int plate = payload["plate"].get<int>();
            if (plater->select_plate(plate) != 0)
                throw ApiError(400, "Could not select plate " + std::to_string(plate));
        }
        start_slice_like_gui(plater, all_plates);
        const bool show_preview = payload.value("show_preview", true);
        if (show_preview)
            plater->select_view_3D("Preview");
        return ok_json({
            {"started", true},
            {"all_plates", all_plates},
            {"plate", plater->get_partplate_list().get_curr_plate_index()},
            {"show_preview", show_preview},
            {"note", "Poll GET /v1/slice until slicing is false, or pass wait=true."},
        });
    }
    if (method == "GET" && path == "/v1/slice") {
        Plater *plater = require_plater();
        json plates = json::array();
        auto &list = plater->get_partplate_list();
        int plate_filter = -1;
        const std::string plate_q = query_value(target, "plate");
        if (!plate_q.empty())
            plate_filter = parse_int_part(plate_q, "plate");
        for (int i = 0; i < list.get_plate_count(); ++i) {
            if (plate_filter >= 0 && i != plate_filter)
                continue;
            plates.push_back(collect_slice_result(plater, i));
        }
        return ok_json({
            {"slicing", plater->is_background_process_slicing()},
            {"current_plate", list.get_curr_plate_index()},
            {"plates", plates},
        });
    }

    if (method == "POST" && path == "/v1/gcode/export") {
        if (!payload.contains("path") || !payload["path"].is_string())
            throw ApiError(400, "Missing string field 'path'");
        const std::string dest = payload["path"].get<std::string>();
        Plater *plater = require_plater();
        int plate_idx = payload.value("plate", plater->get_partplate_list().get_curr_plate_index());
        json slice = collect_slice_result(plater, plate_idx);
        std::string src = slice.value("gcode_path", std::string{});
        if (src.empty() || !boost::filesystem::exists(src))
            src = slice.value("tmp_gcode_path", std::string{});
        if (src.empty() || !boost::filesystem::exists(src))
            throw ApiError(409, "No sliced G-code is available for that plate. Slice first.");
        const auto parent = boost::filesystem::path(dest).parent_path();
        if (!parent.empty() && !boost::filesystem::exists(parent))
            throw ApiError(400, "Output folder does not exist: " + parent.string());
        boost::filesystem::copy_file(src, dest, boost::filesystem::copy_option::overwrite_if_exists);
        return ok_json({{"path", dest}, {"source", src}, {"plate", plate_idx}});
    }

    if (method == "GET" && path == "/v1/debug/gateway_log")
        return ai_control_traffic_log_json();
    if (method == "GET" && path == "/v1/devices")
        return list_devices_json();
    if (method == "GET" && path == "/v1/devices/connect_status")
        return device_connect_status(query_value(target, "id"));
    if (method == "POST" && path == "/v1/devices/select") {
        if (payload.value("start_only", false))
            return start_device_page_connect(payload.value("id", std::string{}));
        return handle_device_select(payload);
    }
    if (method == "POST" && parts.size() == 4 && parts[1] == "devices" && parts[3] == "connect") {
        if (payload.contains("type") && !payload["type"].is_string())
            throw ApiError(400, "type must be LAN or WAN");
        return connect_gateway_device(parts[2], payload.value("timeout_sec", 20), payload.value("type", std::string{}));
    }
    if (method == "GET" && path == "/v1/camera")
        return camera_state_json();
    if (method == "POST" && path == "/v1/camera") {
        if (!payload.contains("on") || !payload["on"].is_boolean())
            throw ApiError(400, "Need boolean field 'on'");
        return set_camera_power(payload["on"].get<bool>());
    }
    if ((method == "POST" && path == "/v1/camera/snapshot") ||
        (method == "GET" && parts.size() == 5 && parts[1] == "devices" && parts[3] == "camera" && parts[4] == "snapshot")) {
        const std::string device_id = parts.size() == 5 ? parts[2] : payload.value("device_id", std::string{});
        return capture_camera_snapshot(device_id);
    }
    if (method == "GET" && path == "/v1/print/status") {
        const std::string snapshot = query_value(target, "snapshot");
        const std::string auto_connect = query_value(target, "auto_connect");
        const bool want_snapshot = snapshot == "1" || snapshot == "true";
        const bool want_connect = auto_connect == "1" || auto_connect == "true";
        return handle_print_status(query_value(target, "device_id"), want_connect, want_snapshot);
    }

    if (method == "POST" && path == "/v1/print/send")
        return handle_print_send(payload);
    if (method == "POST" && path == "/v1/print/start")
        return handle_print_start(payload);

    throw ApiError(404, "Unknown endpoint: " + method + " " + path);
}

bool headless_endpoint_allowed(const std::string &method, const std::string &path)
{
    if (method == "GET" && (path == "/v1/status" || path == "/v1" || path == "/v1/devices" || path == "/v1/print/status" ||
                            path == "/v1/camera" || path == "/v1/debug/gateway_log"))
        return true;
    if (method == "POST" && path == "/v1/camera/snapshot")
        return true;
    if (method == "GET" && path.find("/v1/devices/") == 0 && path.find("/camera/snapshot") != std::string::npos)
        return true;
    if (method == "POST" && path == "/v1/shutdown")
        return true;
    return false;
}

void start_headless_autoconnect()
{
    std::thread([]() {
        try {
            for (int i = 0; i < 40; ++i) {
                if (wxGetApp().gateway_service() && wxGetApp().gateway_service()->is_connected())
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
            if (wxGetApp().gateway_device_connected())
                return;
            json devices = run_on_main_thread("GET", "/v1/devices", "");
            std::string wanted;
            if (devices.contains("snapmaker_gateway") && devices["snapmaker_gateway"].is_object())
                wanted = devices["snapmaker_gateway"].value("id", std::string{});
            if (wanted.empty() && devices.contains("devices") && devices["devices"].is_array() && !devices["devices"].empty())
                wanted = devices["devices"].front().value("id", std::string{});
            if (!wanted.empty())
                finish_device_connect(wanted, 25, json::object());
        } catch (const std::exception &e) {
            BOOST_LOG_TRIVIAL(warning) << "AI headless auto-connect failed: " << e.what();
        } catch (...) {
            BOOST_LOG_TRIVIAL(warning) << "AI headless auto-connect failed";
        }
    }).detach();
}

bool dialog_endpoint(const std::string &method, const std::string &target)
{
    const std::string path = path_only(target);
    return path == "/v1/dialogs" || (path.find("/v1/dialogs/") == 0 && method == "POST");
}

json run_on_main_thread(const std::string &method, const std::string &target, const std::string &body)
{
    if (wxTheApp == nullptr)
        throw ApiError(503, "The application is not running");

    if (!dialog_endpoint(method, target) && g_modal_showing.load())
        throw ApiError(409, "A modal dialog is open. Read GET /v1/dialogs and answer it before continuing.", blocked_by_dialog_payload());

    if (wxThread::IsMain())
        return dispatch_on_main(method, target, body);

    auto promise = std::make_shared<std::promise<json>>();
    auto future  = promise->get_future();
    wxGetApp().CallAfter([promise, method, target, body]() {
        try {
            promise->set_value(dispatch_on_main(method, target, body));
        } catch (...) {
            try {
                promise->set_exception(std::current_exception());
            } catch (...) {
            }
        }
    });

    const bool dialog_get = method == "GET" && path_only(target) == "/v1/dialogs";
    const bool dialog_respond = method == "POST" && path_only(target).find("/v1/dialogs/") == 0;
    const int wait_ms = dialog_get ? 800 : (dialog_respond ? 3000 : kMainThreadWaitMs);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (future.wait_for(std::chrono::milliseconds(200)) == std::future_status::ready)
            return future.get();
        if (!dialog_endpoint(method, target) && g_modal_showing.load())
            throw ApiError(409, "A modal dialog is open. Read GET /v1/dialogs and answer it before continuing.", blocked_by_dialog_payload());
    }
    throw ApiError(504, "Timed out waiting for the slicer main thread");
}

json poll_slice_status()
{
    return run_on_main_thread("GET", "/v1/slice", "");
}

bool wait_until_slice_idle(int timeout_sec)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
    while (std::chrono::steady_clock::now() < deadline) {
        json status = poll_slice_status();
        if (!status.value("slicing", false))
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }
    return false;
}

json finish_device_connect(const std::string &wanted, int timeout_sec, json started)
{
    if (started.value("connected", false))
        return started;
    if (!started.contains("connect") || !started["connect"].is_object())
        started = run_on_main_thread("POST", "/v1/devices/select", json{{"id", wanted}, {"start_only", true}}.dump());
    if (started.contains("connect") && started["connect"].is_object())
        send_gateway_device_connect(started["connect"]);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(std::max(1, timeout_sec));
    while (std::chrono::steady_clock::now() < deadline) {
        json status = run_on_main_thread("GET", "/v1/devices/connect_status?id=" + Http::url_encode(wanted), "");
        if (status.value("connected", false)) {
            json result = run_on_main_thread("GET", "/v1/devices", "");
            result["selected"] = status.value("selected", wanted);
            result["connected"] = true;
            return result;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }
    throw ApiError(504, "Timed out waiting for the gateway to connect the printer");
}

json finish_slice_request(const json &payload, json started)
{
    const bool wait = payload.value("wait", true);
    const int timeout_sec = payload.value("timeout_sec", 1800);
    if (!wait)
        return started;

    if (!wait_until_slice_idle(timeout_sec))
        throw ApiError(504, "Timed out waiting for slicing to finish");

    if (payload.value("all_plates", false)) {
        const int plate_count = run_on_main_thread("GET", "/v1/status", "").value("plate_count", 1);
        for (int i = 1; i < plate_count; ++i) {
            json next = json{{"plate", i}, {"wait", false}};
            run_on_main_thread("POST", "/v1/slice", next.dump());
            if (!wait_until_slice_idle(timeout_sec))
                throw ApiError(504, "Timed out waiting for plate " + std::to_string(i) + " to finish slicing");
        }
    }
    return poll_slice_status();
}

http::response<http::string_body> make_response(http::status status, const json &body)
{
    http::response<http::string_body> res{status, 11};
    res.set(http::field::server, "SnapmakerOrca-AIControl");
    res.set(http::field::content_type, "application/json; charset=utf-8");
    res.set(http::field::cache_control, "no-store");
    res.keep_alive(false);
    res.body() = body.dump();
    res.prepare_payload();
    return res;
}

http::response<http::string_body> make_png_response(const std::string &png)
{
    http::response<http::string_body> res{http::status::ok, 11};
    res.set(http::field::server, "SnapmakerOrca-AIControl");
    res.set(http::field::content_type, "image/png");
    res.set(http::field::cache_control, "no-store");
    res.keep_alive(false);
    res.body() = png;
    res.prepare_payload();
    return res;
}

std::string base64_decode(const std::string &encoded)
{
    std::string decoded;
    decoded.resize(boost::beast::detail::base64::decoded_size(encoded.size()));
    const auto result = boost::beast::detail::base64::decode(decoded.data(), encoded.data(), encoded.size());
    decoded.resize(result.first);
    return decoded;
}

} // namespace

class DialogWatchTimer : public wxEvtHandler
{
public:
    wxTimer timer;
    DialogWatchTimer() : timer(this)
    {
        Bind(wxEVT_TIMER, [this](wxTimerEvent &) { refresh_dialog_snapshot(); });
        timer.Start(250);
        refresh_dialog_snapshot();
    }
    ~DialogWatchTimer() override { timer.Stop(); }
};

struct AIControlApi::Impl
{
    std::atomic<bool> running{false};
    std::atomic<int>  listen_port{kDefaultPort};
    std::string       token;
    std::mutex        token_mutex;
    net::io_context   ioc;
    std::unique_ptr<tcp::acceptor> acceptor;
    std::thread       thread;
    std::unique_ptr<DialogWatchTimer> dialog_watch;

    void serve_client(tcp::socket socket)
    {
        beast::flat_buffer buffer;
        http::request_parser<http::string_body> parser;
        parser.body_limit(kMaxBodyBytes);
        beast::error_code ec;
        http::read(socket, buffer, parser, ec);
        if (ec)
            return;

        auto req = parser.release();
        http::response<http::string_body> res;
        try {
            std::string expected;
            {
                std::lock_guard<std::mutex> lock(token_mutex);
                expected = token;
            }
            const std::string got = extract_token(req);
            if (expected.empty() || !tokens_equal(got, expected)) {
                res = make_response(http::status::unauthorized, error_json("Missing or invalid X-AI-Control-Token header"));
            } else if (req.method() == http::verb::options) {
                res = make_response(http::status::ok, ok_json());
            } else if (wxGetApp().ai_headless() && !headless_endpoint_allowed(std::string(req.method_string()), path_only(std::string(req.target())))) {
                res = make_response(http::status::forbidden, json{{"error", "not available in headless mode"}});
            } else if (req.method() == http::verb::get && path_only(std::string(req.target())) == "/v1/debug/gateway_log") {
                res = make_response(http::status::ok, ai_control_traffic_log_json());
            } else {
                const std::string method = std::string(req.method_string());
                const std::string target = std::string(req.target());
                json result;
                if (method == "GET" && path_only(target) == "/v1/dialogs") {
                    try {
                        result = run_on_main_thread(method, target, req.body());
                    } catch (const ApiError &) {
                        result = list_dialogs_json_from_snapshot();
                    }
                } else {
                    const std::string snap_path = path_only(target);
                    const bool snapshot_call =
                        (method == "POST" && snap_path == "/v1/camera/snapshot") ||
                        (method == "GET" && snap_path.find("/camera/snapshot") != std::string::npos) ||
                        (method == "GET" && snap_path == "/v1/print/status" &&
                         (query_value(target, "snapshot") == "1" || query_value(target, "snapshot") == "true"));
                    if (snapshot_call && !run_on_main_thread("GET", "/v1/camera", "").value("connected", false)) {
                        json devices = run_on_main_thread("GET", "/v1/devices", "");
                        std::string wanted = query_value(target, "device_id");
                        if (wanted.empty() && devices.contains("devices") && devices["devices"].is_array() && devices["devices"].size() == 1)
                            wanted = devices["devices"].front().value("id", std::string{});
                        if (wanted.empty()) {
                            const auto parts = split_path(snap_path);
                            if (parts.size() >= 3 && parts[1] == "devices")
                                wanted = parts[2];
                        }
                        if (!wanted.empty())
                            finish_device_connect(wanted, 20, json::object());
                    }
                    result = run_on_main_thread(method, target, req.body());
                }
                if (method == "POST" && path_only(target) == "/v1/slice")
                    result = finish_slice_request(parse_body(req.body()), result);
                if ((method == "POST" && path_only(target) == "/v1/devices/select") ||
                    (method == "POST" && path_only(target).find("/v1/devices/") == 0 && path_only(target).find("/connect") != std::string::npos)) {
                    const json body = parse_body(req.body());
                    std::string wanted = body.value("id", body.value("sn", body.value("name", std::string{})));
                    if (wanted.empty()) {
                        const auto parts = split_path(path_only(target));
                        if (parts.size() >= 3)
                            wanted = parts[2];
                    }
                    result = finish_device_connect(wanted, body.value("timeout_sec", 20), result);
                }
                if (method == "GET" && path_only(target) == "/v1/print/status" &&
                    (query_value(target, "auto_connect") == "1" || query_value(target, "auto_connect") == "true") &&
                    !result.value("snapmaker_gateway", json::object()).value("connected", false)) {
                    std::string wanted = query_value(target, "device_id");
                    if (wanted.empty() && result.contains("devices") && result["devices"].is_array() && result["devices"].size() == 1)
                        wanted = result["devices"].front().value("id", std::string{});
                    if (!wanted.empty()) {
                        finish_device_connect(wanted, 20, result);
                        result = run_on_main_thread(method, target, req.body());
                    }
                }
                if (method == "GET" && path_only(target) == "/v1/preview/screenshot" &&
                    query_value(std::string(req.target()), "format") != "json") {
                    res = make_png_response(base64_decode(result.value("png_base64", std::string{})));
                } else {
                    res = make_response(http::status::ok, result);
                }
            }
        } catch (const ApiError &e) {
            res = make_response(static_cast<http::status>(e.status), error_json(e));
        } catch (const std::exception &e) {
            res = make_response(http::status::internal_server_error, error_json(e.what()));
        } catch (...) {
            res = make_response(http::status::internal_server_error, error_json("Unknown error in the slicer API handler"));
        }

        http::write(socket, res, ec);
        socket.shutdown(tcp::socket::shutdown_both, ec);
    }

    void loop()
    {
        while (running.load()) {
            beast::error_code ec;
            tcp::socket socket(ioc);
            acceptor->accept(socket, ec);
            if (!running.load())
                break;
            if (ec)
                continue;
            std::thread([this, sock = std::move(socket)]() mutable {
                try {
                    serve_client(std::move(sock));
                } catch (const std::exception &e) {
                    BOOST_LOG_TRIVIAL(error) << "AI control API client error: " << e.what();
                }
            }).detach();
        }
    }
};

AIControlApi &AIControlApi::instance()
{
    static AIControlApi api;
    return api;
}

AIControlApi::~AIControlApi()
{
    stop();
}

bool AIControlApi::is_running() const
{
    return m_impl != nullptr && m_impl->running.load();
}

int AIControlApi::port() const
{
    return m_impl != nullptr ? m_impl->listen_port.load() : kDefaultPort;
}

std::string AIControlApi::token() const
{
    if (m_impl == nullptr)
        return {};
    std::lock_guard<std::mutex> lock(m_impl->token_mutex);
    return m_impl->token;
}

std::string AIControlApi::ensure_token()
{
    AppConfig *cfg = wxGetApp().app_config;
    if (cfg == nullptr)
        return {};
    std::string token = cfg->get(kTokenKey);
    if (token.empty()) {
        token = generate_token();
        cfg->set(kTokenKey, token);
        cfg->save();
    }
    return token;
}

std::string AIControlApi::regenerate_token()
{
    AppConfig *cfg = wxGetApp().app_config;
    if (cfg == nullptr)
        return {};
    const std::string token = generate_token();
    cfg->set(kTokenKey, token);
    cfg->save();
    if (m_impl != nullptr) {
        std::lock_guard<std::mutex> lock(m_impl->token_mutex);
        m_impl->token = token;
    }
    return token;
}

bool AIControlApi::start(int port, const std::string &token)
{
    stop();
    if (port <= 0 || port > 65535)
        port = kDefaultPort;

    m_impl = new Impl();
    m_impl->token = token;
    m_impl->listen_port = port;

    try {
        m_impl->acceptor = std::make_unique<tcp::acceptor>(m_impl->ioc);
        tcp::endpoint endpoint(net::ip::address_v4::loopback(), static_cast<unsigned short>(port));
        m_impl->acceptor->open(endpoint.protocol());
        m_impl->acceptor->set_option(net::socket_base::reuse_address(true));
        m_impl->acceptor->bind(endpoint);
        m_impl->acceptor->listen(net::socket_base::max_listen_connections);
    } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(error) << "AI control API failed to bind 127.0.0.1:" << port << " : " << e.what();
        delete m_impl;
        m_impl = nullptr;
        return false;
    }

    m_impl->running = true;
    m_impl->dialog_watch = std::make_unique<DialogWatchTimer>();
    m_impl->thread = std::thread([this]() { m_impl->loop(); });
    BOOST_LOG_TRIVIAL(info) << "AI control API listening on 127.0.0.1:" << port;
    return true;
}

void AIControlApi::stop()
{
    if (m_impl == nullptr)
        return;
    m_impl->running = false;
    m_impl->dialog_watch.reset();
    if (m_impl->acceptor) {
        beast::error_code ec;
        m_impl->acceptor->close(ec);
        // Unblock accept() by connecting to ourselves.
        try {
            net::io_context ioc;
            tcp::socket sock(ioc);
            sock.connect(tcp::endpoint(net::ip::address_v4::loopback(), static_cast<unsigned short>(m_impl->listen_port.load())), ec);
        } catch (...) {
        }
    }
    if (m_impl->thread.joinable())
        m_impl->thread.join();
    delete m_impl;
    m_impl = nullptr;
}

void AIControlApi::apply_from_config()
{
    AppConfig *cfg = wxGetApp().app_config;
    if (cfg == nullptr)
        return;

    if (cfg->get(kPortKey).empty())
        cfg->set(kPortKey, std::to_string(kDefaultPort));
    if (!cfg->get_bool(kEnabledKey) && !wxGetApp().ai_headless()) {
        stop();
        return;
    }

    const std::string token = ensure_token();
    int port = kDefaultPort;
    try {
        port = std::stoi(cfg->get(kPortKey));
    } catch (...) {
        port = kDefaultPort;
    }

    if (!(is_running() && this->port() == port && this->token() == token))
        start(port, token);
    if (wxGetApp().ai_headless()) {
        static std::atomic<bool> started{false};
        if (!started.exchange(true))
            start_headless_autoconnect();
    }
}

} // namespace GUI
} // namespace Slic3r
