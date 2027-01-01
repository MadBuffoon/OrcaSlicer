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

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/GatewayDevice.hpp"
#include "slic3r/Utils/GatewayService.hpp"
#include "slic3r/Utils/GatewayProtocol.hpp"
#include "slic3r/Utils/PrintHost.hpp"
#include "common_func/common_func.hpp"

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <boost/algorithm/string.hpp>

#include <nlohmann/json.hpp>

#include <wx/app.h>
#include <wx/thread.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <future>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_set>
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
    explicit ApiError(int status_, const std::string &msg) : std::runtime_error(msg), status(status_) {}
};

json error_json(const std::string &msg)
{
    return json{{"ok", false}, {"error", msg}};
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
            return eq == std::string::npos ? std::string{} : pair.substr(eq + 1);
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
            parts.push_back(item);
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

void apply_print_config_changes(const json &changes, bool allow_any_known_key, bool supports_only)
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

    if (tab != nullptr)
        tab->load_config(cfg);
    else
        bundle->prints.get_edited_preset().config.apply(cfg);

    Plater *plater = require_plater();
    plater->on_config_change(bundle->full_config());
    plater->update(true, true);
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

    const int rc = plater->export_3mf(boost::filesystem::path(path), SaveStrategy::Silence);
    if (rc != 0)
        throw ApiError(500, "Failed to save the project as 3MF");
    if (!export_copy)
        plater->set_project_filename(wxString::FromUTF8(path));
    return ok_json({{"path", path}});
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

json list_devices_json()
{
    json devices = json::array();
    if (DeviceManager *mgr = wxGetApp().getDeviceManager()) {
        auto add_machine = [&](MachineObject *obj, const std::string &source) {
            if (obj == nullptr)
                return;
            devices.push_back({
                {"id", obj->dev_id},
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
        if (MachineObject *selected = mgr->get_selected_machine()) {
            // already listed if present
            (void) selected;
        }
    }

    json gateway = json::object();
    gateway["connected"] = wxGetApp().gateway_device_connected();
    if (auto service = wxGetApp().gateway_service()) {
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

json open_u1_job_dialog(Plater *plater, bool upload_only)
{
    PartPlate *plate = require_ready_plate(plater);
    const std::string source_path = plate->get_tmp_gcode_path();
    if (source_path.empty() || !boost::filesystem::exists(source_path))
        throw ApiError(409, "Sliced G-code is missing. Slice the plate first.");

    std::string display_name = boost::filesystem::path(source_path).filename().string();
    if (display_name.empty())
        display_name = "ai_control_job.gcode";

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
        {"note", upload_only
                     ? "The job was prepared/uploaded only. Printing was not started. Use POST /v1/print/start with confirm_start_print=true after the owner confirms the bed is clear."
                     : "The existing Snapmaker print preprocessing page was opened after a person confirmed the bed is clear."},
    });
}

json upload_with_printhost(Plater *plater, bool start_print)
{
    PartPlate *plate = require_ready_plate(plater);
    DynamicPrintConfig *printer_config = &require_bundle()->printers.get_edited_preset().config;
    PrintHostJob upload_job(printer_config);
    if (upload_job.empty())
        throw ApiError(409, "No printer upload host is configured. Connect the Snapmaker U1 in the Device tab first.");

    upload_job.upload_data.source_path = plate->get_tmp_gcode_path();
    upload_job.upload_data.upload_path = boost::filesystem::path(upload_job.upload_data.source_path).filename();
    upload_job.upload_data.use_3mf = false;
    upload_job.upload_data.post_action = start_print ? PrintHostPostUploadAction::StartPrint : PrintHostPostUploadAction::None;
    wxGetApp().printhost_job_queue().enqueue(std::move(upload_job));
    return ok_json({
        {"queued", true},
        {"print_started", start_print},
        {"upload_only", !start_print},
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

    if (printer_is_snapmaker_u1() || wxGetApp().gateway_device_connected())
        return open_u1_job_dialog(plater, true);
    if (wxGetApp().physical_printer_connected())
        return upload_with_printhost(plater, false);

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

    if (printer_is_snapmaker_u1() || wxGetApp().gateway_device_connected())
        return open_u1_job_dialog(plater, false);
    if (wxGetApp().physical_printer_connected())
        return upload_with_printhost(plater, true);

    throw ApiError(409, "No Snapmaker/U1 device connection is active. Connect the printer in the app first.");
}

json handle_print_status(const std::string &device_id)
{
    json out = list_devices_json();
    if (!device_id.empty() && wxGetApp().getDeviceManager() != nullptr) {
        MachineObject *obj = wxGetApp().getDeviceManager()->get_my_machine(device_id);
        if (obj == nullptr)
            throw ApiError(404, "Unknown device id: " + device_id);
        out["device"] = {
            {"id", obj->dev_id},
            {"name", obj->dev_name},
            {"print_status", obj->print_status},
            {"print_percent", obj->mc_print_percent},
            {"remaining_seconds", obj->mc_left_time},
            {"online", obj->is_online()},
        };
    }
    return out;
}

json dispatch_on_main(const std::string &method, const std::string &target, const std::string &body)
{
    const std::string path = path_only(target);
    const auto parts = split_path(path);
    const json payload = (method == "POST" || method == "PUT" || method == "PATCH") ? parse_body(body) : json::object();

    if (parts.size() >= 1 && parts[0] != "v1")
        throw ApiError(404, "Unknown path. All endpoints start with /v1/");

    if (method == "GET" && (path == "/v1/status" || path == "/v1"))
        return handle_status();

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

    if (method == "GET" && path == "/v1/supports") {
        std::vector<std::string> keys(kSupportKeys.begin(), kSupportKeys.end());
        std::sort(keys.begin(), keys.end());
        return ok_json({{"settings", read_keys_from_full_config(keys)}});
    }
    if (method == "POST" && path == "/v1/supports") {
        apply_print_config_changes(payload, false, true);
        std::vector<std::string> keys(kSupportKeys.begin(), kSupportKeys.end());
        std::sort(keys.begin(), keys.end());
        return ok_json({{"settings", read_keys_from_full_config(keys)}});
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
        apply_print_config_changes(payload, false, false);
        return ok_json({{"settings", payload}});
    }

    if (parts.size() == 3 && parts[1] == "config" && method == "GET")
        return ok_json({{"key", parts[2]}, {"value", read_keys_from_full_config({parts[2]})[parts[2]]}});
    if (method == "POST" && path == "/v1/config") {
        apply_print_config_changes(payload, true, false);
        return ok_json({{"updated", payload}});
    }
    if (parts.size() == 3 && parts[1] == "config" && method == "POST") {
        json one = json::object();
        one[parts[2]] = payload.contains("value") ? payload["value"] : payload;
        apply_print_config_changes(one, true, false);
        return ok_json({{"key", parts[2]}, {"value", read_keys_from_full_config({parts[2]})[parts[2]]}});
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
        if (!plater->reslice("ai_control_api"))
            throw ApiError(500, "Slicing did not start");
        return ok_json({
            {"started", true},
            {"all_plates", all_plates},
            {"plate", plater->get_partplate_list().get_curr_plate_index()},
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

    if (method == "GET" && path == "/v1/devices")
        return list_devices_json();
    if (method == "GET" && path == "/v1/print/status")
        return handle_print_status(query_value(target, "device_id"));

    if (method == "POST" && path == "/v1/print/send")
        return handle_print_send(payload);
    if (method == "POST" && path == "/v1/print/start")
        return handle_print_start(payload);

    throw ApiError(404, "Unknown endpoint: " + method + " " + path);
}

json run_on_main_thread(const std::string &method, const std::string &target, const std::string &body)
{
    if (wxTheApp == nullptr)
        throw ApiError(503, "The application is not running");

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

    if (future.wait_for(std::chrono::milliseconds(kMainThreadWaitMs)) != std::future_status::ready)
        throw ApiError(504, "Timed out waiting for the slicer main thread");
    return future.get();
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

} // namespace

struct AIControlApi::Impl
{
    std::atomic<bool> running{false};
    std::atomic<int>  listen_port{kDefaultPort};
    std::string       token;
    std::mutex        token_mutex;
    net::io_context   ioc;
    std::unique_ptr<tcp::acceptor> acceptor;
    std::thread       thread;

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
            } else {
                const std::string method = std::string(req.method_string());
                const std::string target = std::string(req.target());
                json result = run_on_main_thread(method, target, req.body());
                if (method == "POST" && path_only(target) == "/v1/slice")
                    result = finish_slice_request(parse_body(req.body()), result);
                res = make_response(http::status::ok, result);
            }
        } catch (const ApiError &e) {
            res = make_response(static_cast<http::status>(e.status), error_json(e.what()));
        } catch (const std::exception &e) {
            res = make_response(http::status::internal_server_error, error_json(e.what()));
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
            try {
                serve_client(std::move(socket));
            } catch (const std::exception &e) {
                BOOST_LOG_TRIVIAL(error) << "AI control API client error: " << e.what();
            }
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
    m_impl->thread = std::thread([this]() { m_impl->loop(); });
    BOOST_LOG_TRIVIAL(info) << "AI control API listening on 127.0.0.1:" << port;
    return true;
}

void AIControlApi::stop()
{
    if (m_impl == nullptr)
        return;
    m_impl->running = false;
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
    if (!cfg->get_bool(kEnabledKey)) {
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

    if (is_running() && this->port() == port && this->token() == token)
        return;
    start(port, token);
}

} // namespace GUI
} // namespace Slic3r
