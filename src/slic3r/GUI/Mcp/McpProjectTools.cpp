// SPDX-License-Identifier: AGPL-3.0-only
#include "McpProjectTools.hpp"
#include "McpPlateTools.hpp"
#include "McpAmsTools.hpp"

#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/FilamentMixer.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PresetBundle.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem/operations.hpp>
#include <wx/dialog.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace Slic3r::GUI::Mcp {
namespace {

using nlohmann::json;
namespace fs = boost::filesystem;

bool installed(const Preset& preset)
{
    return preset.is_visible && !preset.is_default && !preset.is_project_embedded;
}

bool selectable_machine(PresetBundle& bundle, const Preset& preset)
{
    return installed(preset) && !bundle.is_multi_nozzle_user_printer_preset(preset);
}

std::string printer_option(const Preset& preset, const char* key)
{
    const auto* option = preset.config.option<ConfigOptionString>(key);
    return option ? option->value : std::string();
}

const Preset& exact_preset(const PresetCollection& collection, const std::string& name, const char* kind)
{
    const auto* preset = collection.find_preset(name, false);
    if (!preset || preset->name != name || !installed(*preset))
        throw std::runtime_error(std::string("Exact installed ") + kind + " preset not found: " + name);
    return *preset;
}

const Preset& exact_machine(PresetBundle& bundle, const std::string& name)
{
    const auto& preset = exact_preset(bundle.printers, name, "machine");
    if (!selectable_machine(bundle, preset))
        throw std::runtime_error("Select an installed printer preset for a single nozzle diameter: " + name);
    return preset;
}

bool compatible(const PresetCollection& collection, const Preset& preset, const PresetWithVendorProfile& machine,
                const PresetWithVendorProfile* process = nullptr)
{
    const auto candidate = collection.get_preset_with_vendor_profile(preset);
    return is_compatible_with_printer(candidate, machine) &&
           (!process || is_compatible_with_print(candidate, *process, machine));
}

PresetCollection& preset_collection(PresetBundle& bundle, const std::string& type)
{
    if (type == "machine")
        return bundle.printers;
    if (type == "process")
        return bundle.prints;
    if (type == "filament")
        return bundle.filaments;
    throw std::runtime_error("Preset type must be machine, process, or filament");
}

json option_value(const ConfigOption* option)
{
    if (!option)
        return json();
    const auto type = option->type();
    if (option->is_scalar()) {
        if (type == coString || type == coEnum)
            return option->serialize();
        if (type == coBool)
            return option->getBool();
        if (type == coInt)
            return option->getInt();
        if (type == coFloat || type == coPercent || type == coFloatOrPercent)
            return option->getFloat();
        return option->serialize();
    }
    const auto* vector = dynamic_cast<const ConfigOptionVectorBase*>(option);
    if (!vector)
        return option->serialize();
    const auto values = vector->vserialize();
    if (values.empty() || values.front() == "nil")
        return json();
    if (type == coFloats || type == coFloatsOrPercents || type == coPercents) {
        try {
            return std::stod(values.front());
        } catch (const std::exception&) {
            return values.front();
        }
    }
    if (type == coInts) {
        try {
            return std::stoi(values.front());
        } catch (const std::exception&) {
            return values.front();
        }
    }
    if (type == coBools)
        return values.front() != "0";
    return values.front();
}

json key_fact(const Preset& preset, const char* key)
{
    const auto* option = preset.config.option(key);
    if (!option)
        return json();
    return option_value(option);
}

const std::vector<std::string>& project_setting_keys()
{
    static const std::vector<std::string> keys = {
        "layer_height", "initial_layer_print_height", "wall_loops", "top_shell_layers",
        "bottom_shell_layers", "sparse_infill_density", "sparse_infill_pattern", "enable_support",
        "support_type", "support_threshold_angle", "brim_type", "brim_width", "seam_position",
        "ironing_type", "outer_wall_speed", "inner_wall_speed"
    };
    return keys;
}

const std::vector<std::string>& object_setting_keys()
{
    static const std::vector<std::string> keys = {
        "layer_height", "wall_loops", "top_shell_layers", "bottom_shell_layers",
        "sparse_infill_density", "sparse_infill_pattern", "enable_support", "support_type",
        "support_threshold_angle", "brim_type", "brim_width", "seam_position", "ironing_type"
    };
    return keys;
}

const std::vector<std::string>& setting_keys(const std::string& scope)
{
    if (scope == "project")
        return project_setting_keys();
    if (scope == "object")
        return object_setting_keys();
    throw std::runtime_error("Settings scope must be project or object");
}

std::string setting_keys_text(const std::vector<std::string>& keys)
{
    std::string result;
    for (size_t i = 0; i < keys.size(); ++i) {
        if (i != 0)
            result += ", ";
        result += keys[i];
    }
    return result;
}

void require_setting_key(const std::string& scope, const std::string& key)
{
    const auto& keys = setting_keys(scope);
    if (std::find(keys.begin(), keys.end(), key) == keys.end())
        throw std::runtime_error("Setting " + key + " is not editable in " + scope +
                                 " scope. Allowed keys: " + setting_keys_text(keys));
}

std::vector<std::string> requested_setting_keys(const json& args, const std::string& scope)
{
    const auto& allowed = setting_keys(scope);
    if (!args.contains("keys"))
        return allowed;
    std::vector<std::string> keys;
    for (const auto& key : args.at("keys")) {
        const auto name = key.get<std::string>();
        require_setting_key(scope, name);
        if (std::find(keys.begin(), keys.end(), name) == keys.end())
            keys.push_back(name);
    }
    return keys;
}

std::string setting_value_text(const json& value)
{
    if (value.is_string())
        return value.get<std::string>();
    if (value.is_boolean())
        return value.get<bool>() ? "1" : "0";
    if (value.is_number_integer() || value.is_number_unsigned())
        return std::to_string(value.get<long long>());
    if (value.is_number()) {
        std::ostringstream out;
        out.precision(15);
        out << value.get<double>();
        return out.str();
    }
    throw std::runtime_error("Setting values must be strings, numbers or booleans");
}

const ConfigOption* setting_option(const DynamicPrintConfig& config, const std::string& key)
{
    const auto* option = config.option(key);
    if (!option)
        throw std::runtime_error("Process preset does not contain setting: " + key);
    return option;
}

ModelObject* settings_object(Plater& plater, const json& args, const std::string& scope)
{
    if (scope == "project") {
        if (args.contains("object"))
            throw std::runtime_error("object is only valid when scope is object");
        return nullptr;
    }
    if (!args.contains("object"))
        throw std::runtime_error("object is required when scope is object");
    const auto index = args.at("object").get<int>();
    if (index < 1)
        throw std::runtime_error("object must be at least 1");
    const auto& objects = plater.model().objects;
    if (static_cast<size_t>(index) > objects.size())
        throw std::runtime_error("Object index is outside the project: " + std::to_string(index));
    return objects[index - 1];
}

json settings_result(PresetBundle& bundle, ModelObject* object, int object_index,
                     const std::vector<std::string>& keys)
{
    const auto& edited = bundle.prints.get_edited_preset();
    const auto& saved = bundle.prints.get_selected_preset();
    json result = {{"scope", object ? "object" : "project"}};
    if (object) {
        result["object"] = object_index;
        result["object_name"] = object->name;
    }
    result["process"] = edited.name;
    json values = json::object();
    for (const auto& key : keys) {
        const auto* preset_option = setting_option(saved.config, key);
        const ConfigOption* value_option;
        bool modified;
        if (object) {
            const bool has_override = object->config.has(key);
            value_option = has_override ? object->config.option(key) : setting_option(edited.config, key);
            modified = has_override;
        } else {
            value_option = setting_option(edited.config, key);
            modified = *value_option != *preset_option;
        }
        values[key] = {{"value", value_option->serialize()},
                       {"preset_value", preset_option->serialize()},
                       {"modified", modified}};
    }
    result["values"] = std::move(values);
    return result;
}

DynamicPrintConfig parse_setting_values(const json& values, const std::string& scope)
{
    if (!values.is_object() || values.empty())
        throw std::runtime_error("values must be a nonempty object");
    DynamicPrintConfig scratch;
    for (const auto& [key, value] : values.items()) {
        require_setting_key(scope, key);
        const auto text = setting_value_text(value);
        try {
            scratch.set_deserialize_strict(key, text);
        } catch (const std::exception&) {
            throw std::runtime_error("Invalid value for " + key + ": " + text);
        }
    }
    return scratch;
}

std::string number_text(double value)
{
    std::ostringstream out;
    out.precision(6);
    out << value;
    return out.str();
}

// Range-check one parsed value against its ConfigOptionDef min/max. Vector options are checked
// value by value, skipping nil entries.
void require_option_range(const std::string& key, const ConfigOption& option, const ConfigOptionDef& def)
{
    std::string range = "[";
    range += def.min == ConfigOptionDef::min_default ? "-inf" : number_text(def.min);
    range += ", ";
    range += def.max == ConfigOptionDef::max_default ? "inf" : number_text(def.max);
    range += "]";
    const auto require = [&](double value) {
        if (value < def.min || value > def.max)
            throw std::runtime_error("Invalid value for " + key + ": " + number_text(value) +
                                     " is outside the allowed range " + range);
    };
    switch (option.type()) {
        case coInt:
            require(option.getInt());
            break;
        case coFloat:
        case coPercent:
            require(option.getFloat());
            break;
        case coFloats:
        case coPercents:
            if (const auto* vector = dynamic_cast<const ConfigOptionVector<double>*>(&option))
                for (size_t i = 0; i < vector->values.size(); ++i)
                    if (!vector->is_nil(i))
                        require(vector->values[i]);
            break;
        case coInts:
            if (const auto* vector = dynamic_cast<const ConfigOptionVector<int>*>(&option))
                for (size_t i = 0; i < vector->values.size(); ++i)
                    if (!vector->is_nil(i))
                        require(vector->values[i]);
            break;
        default:
            break;
    }
}

// layer_height and initial_layer_print_height must stay within the active machine's per-nozzle
// layer height limits, like Tab::on_value_change's limits and ObjectList's get_min/max_layer_height:
// the floor is the smallest min_layer_height, the ceiling the largest max_layer_height, defaulting
// to 75% of the nozzle diameter when a machine max is unset.
void require_machine_layer_heights(PresetBundle& bundle, const DynamicPrintConfig& values)
{
    const DynamicPrintConfig& machine = bundle.printers.get_edited_preset().config;
    const auto* nozzles = dynamic_cast<const ConfigOptionVector<double>*>(machine.option("nozzle_diameter"));
    double floor_height = 0.0;
    bool has_floor = false;
    if (const auto* mins = dynamic_cast<const ConfigOptionVector<double>*>(machine.option("min_layer_height")))
        for (size_t i = 0; i < mins->values.size(); ++i)
            if (!mins->is_nil(i) && (!has_floor || mins->values[i] < floor_height)) {
                floor_height = mins->values[i];
                has_floor = true;
            }
    double ceiling_height = 0.0;
    bool has_ceiling = false;
    if (const auto* maxs = dynamic_cast<const ConfigOptionVector<double>*>(machine.option("max_layer_height")))
        for (size_t i = 0; i < maxs->values.size(); ++i) {
            if (maxs->is_nil(i))
                continue;
            double ceiling = maxs->values[i];
            if (ceiling < EPSILON && nozzles && i < nozzles->values.size() && !nozzles->is_nil(i))
                ceiling = 0.75 * nozzles->values[i];
            if (ceiling < EPSILON)
                continue;
            if (!has_ceiling || ceiling > ceiling_height) {
                ceiling_height = ceiling;
                has_ceiling = true;
            }
        }
    for (const std::string key : {"layer_height", "initial_layer_print_height"}) {
        if (!values.has(key))
            continue;
        const double height = values.opt_float(key);
        if (has_floor && floor_height - height > EPSILON)
            throw std::runtime_error("Invalid value for " + key + ": " + number_text(height) +
                                     " mm is below the active machine's minimum layer height of " +
                                     number_text(floor_height) + " mm");
        if (has_ceiling && height - ceiling_height > EPSILON)
            throw std::runtime_error("Invalid value for " + key + ": " + number_text(height) +
                                     " mm is above the active machine's maximum layer height of " +
                                     number_text(ceiling_height) + " mm");
    }
}

// Pre-validate every modal-dialog condition of ConfigManipulation::update_print_fff_config against
// the merged config (current edited process config + requested values). Project-scope settings_set
// and settings_reset run through Tab::load_config -> TabPrint::update -> update_print_fff_config,
// which would open these dialogs; refuse the request up front instead. Object-scope overrides
// never reach update_print_fff_config, so they need no dialog checks.
void require_no_modal_settings(Plater& plater, const DynamicPrintConfig& merged)
{
    const double layer_height = merged.opt_float("layer_height");
    // "Too small layer height. Reset to 0.2"
    if (layer_height < EPSILON)
        throw std::runtime_error("Invalid value for layer_height: " + number_text(layer_height) +
                                 " mm is too small. Bambu Studio resets layer heights below " +
                                 number_text(EPSILON) + " mm to 0.2 mm with a dialog.");
    // "Should not be larger than layer height. Reset to 10%"
    if (const auto* scarf = merged.option<ConfigOptionFloatOrPercent>("seam_slope_start_height")) {
        if (scarf->percent) {
            if (scarf->value >= 100.0)
                throw std::runtime_error("Invalid value for seam_slope_start_height: " + number_text(scarf->value) +
                                         "% is not below 100%. Bambu Studio resets it to 10% with a dialog. Lower seam_slope_start_height in Bambu Studio first.");
        } else if (scarf->value >= layer_height) {
            throw std::runtime_error("Invalid value for layer_height: " + number_text(layer_height) +
                                     " mm must be greater than seam_slope_start_height (" + number_text(scarf->value) +
                                     " mm). Bambu Studio resets seam_slope_start_height to 10% with a dialog. Raise layer_height above it or lower seam_slope_start_height in Bambu Studio first.");
        }
    }
    // "Too small ironing spacing. Reset to 0.1"
    if (merged.opt_float("ironing_spacing") < 0.05)
        throw std::runtime_error("Invalid value for ironing_spacing: " + number_text(merged.opt_float("ironing_spacing")) +
                                 " mm is below the 0.05 mm minimum. Bambu Studio resets it to 0.1 mm with a dialog. Fix it in Bambu Studio first.");
    // "Too small support ironing spacing. Reset to 0.1"
    if (merged.opt_float("support_ironing_spacing") < 0.05)
        throw std::runtime_error("Invalid value for support_ironing_spacing: " + number_text(merged.opt_float("support_ironing_spacing")) +
                                 " mm is below the 0.05 mm minimum. Bambu Studio resets it to 0.1 mm with a dialog. Fix it in Bambu Studio first.");
    // "Support ironing will not work with sparse support interface." (Yes/No dialog)
    const bool has_ironing_support = merged.opt_int("raft_layers") > 1 ||
        (merged.opt_bool("enable_support") && merged.opt_int("support_interface_top_layers") > 0);
    const bool can_ironing_support = merged.opt_float("support_interface_spacing") < EPSILON &&
        merged.opt_enum<SupportMaterialInterfacePattern>("support_interface_pattern") != SupportMaterialInterfacePattern::smipGrid;
    if (has_ironing_support && !can_ironing_support && merged.opt_bool("enable_support_ironing"))
        throw std::runtime_error("Support ironing is enabled with a sparse or grid support interface. Bambu Studio opens a dialog to adjust it. Disable enable_support_ironing, or set support_interface_spacing below " +
                                 number_text(EPSILON) + " mm with a non-grid support_interface_pattern in Bambu Studio first.");
    // "Zero initial layer height is invalid. Reset to 0.2"
    if (merged.opt_float("initial_layer_print_height") < EPSILON)
        throw std::runtime_error("Invalid value for initial_layer_print_height: " + number_text(merged.opt_float("initial_layer_print_height")) +
                                 " mm is too small. Bambu Studio resets it to 0.2 mm with a dialog.");
    // "This setting is only used for model size tuning with small value." (both compensations)
    if (std::abs(merged.opt_float("xy_hole_compensation")) > 2.0)
        throw std::runtime_error("Invalid value for xy_hole_compensation: " + number_text(merged.opt_float("xy_hole_compensation")) +
                                 " mm is outside the allowed range [-2, 2]. Bambu Studio resets it to 0 with a dialog.");
    if (std::abs(merged.opt_float("xy_contour_compensation")) > 2.0)
        throw std::runtime_error("Invalid value for xy_contour_compensation: " + number_text(merged.opt_float("xy_contour_compensation")) +
                                 " mm is outside the allowed range [-2, 2]. Bambu Studio resets it to 0 with a dialog.");
    // "Too large elephant foot compensation is unreasonable."
    if (merged.opt_float("elefant_foot_compensation") > 1.0)
        throw std::runtime_error("Invalid value for elefant_foot_compensation: " + number_text(merged.opt_float("elefant_foot_compensation")) +
                                 " mm is outside the allowed range [0, 1]. Bambu Studio resets it to 0 with a dialog.");
    // "Interlocking beam width can't be zero when beam interlocking is enabled."
    if (merged.opt_bool("interlocking_beam") && merged.opt_float("interlocking_beam_width") <= 0.0)
        throw std::runtime_error("Invalid value for interlocking_beam_width: interlocking_beam is enabled but the width is " +
                                 number_text(merged.opt_float("interlocking_beam_width")) +
                                 " mm. Bambu Studio resets it to 0.01 mm with a dialog. Set a positive width or disable interlocking_beam in Bambu Studio first.");
    // "Fuzzy skin [Extrusion] and [Combined] modes require the Arachne wall generator." (Yes/No dialog)
    if (merged.opt_enum<FuzzySkinType>("fuzzy_skin") != FuzzySkinType::Disabled_fuzzy &&
        merged.opt_enum<PerimeterGeneratorType>("wall_generator") == PerimeterGeneratorType::Classic &&
        (merged.opt_enum<FuzzySkinMode>("fuzzy_skin_mode") == FuzzySkinMode::Extrusion ||
         merged.opt_enum<FuzzySkinMode>("fuzzy_skin_mode") == FuzzySkinMode::Combined))
        throw std::runtime_error(std::string("Fuzzy skin mode ") +
                                 (merged.opt_enum<FuzzySkinMode>("fuzzy_skin_mode") == FuzzySkinMode::Extrusion ? "extrusion" : "combined") +
                                 " requires the Arachne wall generator. Bambu Studio opens a dialog to change it. Set wall_generator to arachne, or fuzzy_skin_mode to displacement, in Bambu Studio first.");
    // "%1% infill pattern doesn't support 100% density." (Yes/No or OK dialog)
    if (merged.option<ConfigOptionPercent>("sparse_infill_density")->value == 100.0) {
        const ConfigOption* pattern_option = merged.option("sparse_infill_pattern");
        const ConfigOptionDef* top_surface_def = merged.def()->get("top_surface_pattern");
        if (pattern_option && top_surface_def) {
            const std::string pattern = pattern_option->serialize();
            const auto& allowed = top_surface_def->enum_values;
            if (std::find(allowed.begin(), allowed.end(), pattern) == allowed.end())
                throw std::runtime_error("Invalid value for sparse_infill_pattern: " + pattern +
                                         " does not support sparse_infill_density 100%. Bambu Studio switches the pattern or resets the density with a dialog. Use a pattern accepted by top_surface_pattern or a density below 100%.");
        }
    }
    // "While printing by Object, the extruder may collide skirt."
    if (merged.opt_enum<PrintSequence>("print_sequence") == PrintSequence::ByObject &&
        merged.opt_int("skirt_height") > 1 && merged.opt_int("skirt_loops") > 0)
        throw std::runtime_error("Invalid value for skirt_height: printing by object with skirt_height " +
                                 std::to_string(merged.opt_int("skirt_height")) +
                                 " and skirt_loops " + std::to_string(merged.opt_int("skirt_loops")) +
                                 " collides with the extruder. Bambu Studio resets skirt_height to 1 with a dialog. Set skirt_height to 1 or print by layer in Bambu Studio first.");
    // "lock depth should smaller than skin depth."
    if (merged.opt_float("infill_lock_depth") > merged.opt_float("skin_infill_depth"))
        throw std::runtime_error("Invalid value for infill_lock_depth: " + number_text(merged.opt_float("infill_lock_depth")) +
                                 " mm exceeds skin_infill_depth (" + number_text(merged.opt_float("skin_infill_depth")) +
                                 " mm). Bambu Studio resets it to half the skin depth with a dialog. Lower infill_lock_depth in Bambu Studio first.");
    // show_spiral_mode_settings_dialog (Yes/No dialog) when spiral vase mode would need adjusting.
    bool spiral_any = merged.opt_bool("spiral_mode");
    if (!spiral_any) {
        for (PartPlate* plate : plater.get_partplate_list().get_plate_list())
            if (plate->config()->has("spiral_mode") && plate->config()->opt_bool("spiral_mode")) {
                spiral_any = true;
                break;
            }
    }
    if (spiral_any) {
        const bool speed_params = merged.opt_enum<TimelapseType>("timelapse_type") != TimelapseType::tlTraditional ||
                                  merged.opt_bool("z_direction_outwall_speed_continuous") ||
                                  merged.opt_bool("enable_wrapping_detection");
        bool adjust_params = speed_params;
        if (merged.opt_bool("spiral_mode") && !adjust_params)
            adjust_params = merged.opt_int("wall_loops") != 1 ||
                            merged.opt_int("top_shell_layers") != 0 ||
                            merged.option<ConfigOptionPercent>("sparse_infill_density")->value != 0.0 ||
                            merged.opt_bool("enable_support") ||
                            merged.opt_int("enforce_support_layers") != 0 ||
                            merged.opt_bool("detect_thin_wall");
        if (adjust_params)
            throw std::runtime_error("Spiral vase mode is enabled. Setting wall_loops, top_shell_layers, sparse_infill_density, enable_support or the related timelapse and speed settings would open Bambu Studio's spiral vase dialog. Disable spiral vase mode in Bambu Studio first.");
    }
    // "Alternate extra wall is incompatible with spiral vase mode." (Yes/No dialog)
    if (merged.opt_bool("alternate_extra_wall") && merged.opt_bool("spiral_mode"))
        throw std::runtime_error("alternate_extra_wall is incompatible with spiral vase mode. Bambu Studio opens a dialog to adjust them. Disable one of them in Bambu Studio first.");
    // "Periodic modifier is incompatible with spiral vase mode." (Yes/No dialog)
    if (merged.opt_bool("periodic_modifier") && merged.opt_bool("spiral_mode"))
        throw std::runtime_error("periodic_modifier is incompatible with spiral vase mode. Bambu Studio opens a dialog to adjust them. Disable one of them in Bambu Studio first.");
    // Alternate-extra-wall companion prompt (Yes/No dialog) for non-recommended companions.
    if (merged.opt_bool("alternate_extra_wall") && !merged.opt_bool("spiral_mode")) {
        const bool evt_enabled = merged.opt_enum<EnsureVerticalThicknessLevel>("ensure_vertical_shell_thickness") == EnsureVerticalThicknessLevel::evtEnabled;
        const bool walls_not_recommended = merged.opt_int("wall_loops") != 2;
        const bool density_zero = merged.option<ConfigOptionPercent>("sparse_infill_density")->value == 0.0;
        if (evt_enabled || walls_not_recommended || density_zero)
            throw std::runtime_error("alternate_extra_wall is enabled with non-recommended companions (ensure_vertical_shell_thickness, wall_loops or sparse_infill_density). Bambu Studio opens a dialog to adjust them. Apply the recommended companions or disable alternate_extra_wall in Bambu Studio first.");
    }
}

// Range-check every requested value (both scopes) and, for project scope, refuse anything whose
// merged config would open a modal dialog. Runs before any state change or snapshot.
void validate_setting_values(PresetBundle& bundle, const DynamicPrintConfig& values)
{
    const ConfigDef* defs = values.def();
    for (const auto& key : values.keys())
        if (const ConfigOptionDef* def = defs->get(key))
            require_option_range(key, *values.option(key), *def);
    require_machine_layer_heights(bundle, values);
}

void validate_project_settings(Plater& plater, PresetBundle& bundle, const DynamicPrintConfig& values)
{
    validate_setting_values(bundle, values);
    // Merge the requested values into the current edited process config exactly like
    // Tab::load_config does, then check the merged config for dialog conditions.
    DynamicPrintConfig merged = bundle.prints.get_edited_preset().config;
    for (const auto& key : values.keys())
        merged.set_key_value(key, values.option(key)->clone());
    require_no_modal_settings(plater, merged);
}

void apply_project_settings(GUI_App& app, Plater& plater, PresetBundle& bundle, const DynamicPrintConfig& values)
{
    Tab* print_tab = app.get_tab(Preset::TYPE_PRINT);
    if (!print_tab || !print_tab->completed())
        throw std::runtime_error("The process settings tab is not ready");
    plater.take_snapshot("MCP settings");
    print_tab->load_config(values);
    print_tab->update_dirty();
    print_tab->reload_config();
    plater.on_config_change(bundle.full_config());
    plater.get_partplate_list().invalid_all_slice_result();
    plater.update_project_dirty_from_presets();
}

void apply_object_settings(GUI_App& app, Plater& plater, ModelObject& object, int object_index,
                           const DynamicPrintConfig& values)
{
    ObjectList* object_list = app.obj_list();
    if (!object_list)
        throw std::runtime_error("The object list is not ready");
    plater.take_snapshot("MCP settings");
    for (const auto& key : values.keys())
        object.config.set_key_value(key, values.option(key)->clone());
    object_list->object_config_options_changed(ObjectVolumeID{&object, nullptr});
    // MCP object numbers are 1-based; Plater uses 0-based indices.
    plater.changed_object(object_index - 1);
    plater.set_plater_dirty(true);
}

void reset_object_settings(GUI_App& app, Plater& plater, ModelObject& object, int object_index,
                           const std::vector<std::string>& keys)
{
    ObjectList* object_list = app.obj_list();
    if (!object_list)
        throw std::runtime_error("The object list is not ready");
    bool has_override = false;
    for (const auto& key : keys)
        if (object.config.has(key)) {
            has_override = true;
            break;
        }
    if (!has_override)
        // Nothing to reset: no snapshot and no change, like the GUI's no-op.
        return;
    plater.take_snapshot("MCP settings");
    for (const auto& key : keys)
        object.config.erase(key);
    object_list->object_config_options_changed(ObjectVolumeID{&object, nullptr});
    // MCP object numbers are 1-based; Plater uses 0-based indices.
    plater.changed_object(object_index - 1);
    plater.set_plater_dirty(true);
}

json settings_get(PresetBundle& bundle, Plater& plater, const json& args)
{
    const auto scope = args.at("scope").get<std::string>();
    auto* object = settings_object(plater, args, scope);
    const auto index = object ? args.at("object").get<int>() : 0;
    const auto keys = requested_setting_keys(args, scope);
    return settings_result(bundle, object, index, keys);
}

json settings_set(GUI_App& app, Plater& plater, PresetBundle& bundle, const json& args)
{
    const auto scope = args.at("scope").get<std::string>();
    auto* object = settings_object(plater, args, scope);
    const auto index = object ? args.at("object").get<int>() : 0;
    const auto values = parse_setting_values(args.at("values"), scope);
    // Validate ranges and, for project scope, every modal-dialog condition of
    // ConfigManipulation::update_print_fff_config before any state change or snapshot.
    if (object)
        validate_setting_values(bundle, values);
    else
        validate_project_settings(plater, bundle, values);
    std::vector<std::string> keys;
    for (const auto& [key, value] : args.at("values").items())
        keys.push_back(key);
    if (object)
        apply_object_settings(app, plater, *object, index, values);
    else
        apply_project_settings(app, plater, bundle, values);
    return settings_result(bundle, object, index, keys);
}

json settings_reset(GUI_App& app, Plater& plater, PresetBundle& bundle, const json& args)
{
    const auto scope = args.at("scope").get<std::string>();
    auto* object = settings_object(plater, args, scope);
    const auto index = object ? args.at("object").get<int>() : 0;
    const auto keys = requested_setting_keys(args, scope);
    if (object) {
        reset_object_settings(app, plater, *object, index, keys);
    } else {
        const auto& saved = bundle.prints.get_selected_preset();
        DynamicPrintConfig values;
        for (const auto& key : keys) {
            const auto* option = setting_option(saved.config, key);
            values.set_deserialize_strict(key, option->serialize());
        }
        // The reset values land in the same merged config as settings_set, so validate them the
        // same way before any state change or snapshot.
        validate_project_settings(plater, bundle, values);
        apply_project_settings(app, plater, bundle, values);
    }
    return settings_result(bundle, object, index, keys);
}

json machine_facts(const Preset& preset)
{
    json facts = json::object();
    if (auto printer_model = key_fact(preset, "printer_model"); !printer_model.is_null())
        facts["printer_model"] = printer_model;
    if (const auto nozzle_variant = printer_option(preset, "printer_variant"); !nozzle_variant.empty())
        facts["nozzle_variant"] = nozzle_variant;
    if (auto nozzle_diameter = key_fact(preset, "nozzle_diameter"); !nozzle_diameter.is_null())
        facts["nozzle_diameter"] = nozzle_diameter;
    if (auto printable_height = key_fact(preset, "printable_height"); !printable_height.is_null())
        facts["printable_height"] = printable_height;
    if (const auto* area = preset.config.option<ConfigOptionPoints>("printable_area"); area && !area->values.empty()) {
        double min_x = area->values.front().x();
        double max_x = min_x;
        double min_y = area->values.front().y();
        double max_y = min_y;
        for (const auto& point : area->values) {
            min_x = std::min(min_x, point.x());
            max_x = std::max(max_x, point.x());
            min_y = std::min(min_y, point.y());
            max_y = std::max(max_y, point.y());
        }
        facts["bed_size_mm"] = {max_x - min_x, max_y - min_y};
    }
    return facts;
}

std::string process_tier(const std::string& name)
{
    const auto at = name.find('@');
    std::string tier = name.substr(0, at == std::string::npos ? name.size() : at);
    const auto first = tier.find_first_not_of(" \t\r\n");
    const auto last = tier.find_last_not_of(" \t\r\n");
    return first == std::string::npos ? std::string() : tier.substr(first, last - first + 1);
}

json process_facts(const Preset& preset)
{
    json facts = {{"tier", process_tier(preset.name)}};
    for (const char* key : {"layer_height", "initial_layer_print_height", "wall_loops", "top_shell_layers",
                            "bottom_shell_layers", "sparse_infill_density", "sparse_infill_pattern", "enable_support",
                            "support_type", "brim_type", "outer_wall_speed", "inner_wall_speed"}) {
        if (auto value = key_fact(preset, key); !value.is_null())
            facts[key] = value;
    }
    return facts;
}

json filament_facts(const Preset& preset)
{
    json facts = json::object();
    for (const char* key : {"filament_type", "filament_vendor", "nozzle_temperature", "nozzle_temperature_range_low",
                            "nozzle_temperature_range_high", "filament_density", "filament_cost", "filament_diameter",
                            "filament_max_volumetric_speed"}) {
        if (auto value = key_fact(preset, key); !value.is_null())
            facts[key] = value;
    }
    return facts;
}

json preset_entry(const Preset& preset, bool compatible, const json& active, const json& facts)
{
    json entry = {{"name", preset.name}, {"is_system", preset.is_system},
                  {"is_user", !preset.is_system && !preset.is_default}, {"inherits", preset.inherits()},
                  {"compatible", compatible}, {"active", active}};
    for (const auto& [key, value] : facts.items())
        entry[key] = value;
    return entry;
}

json list_presets(PresetBundle& bundle, const json& args)
{
    const auto type = args.at("type").get<std::string>();
    auto& collection = preset_collection(bundle, type);
    const auto& active_machine = bundle.printers.get_edited_preset();
    const auto& machine = args.contains("machine")
        ? exact_machine(bundle, args.at("machine").get<std::string>()) : active_machine;
    const auto target = bundle.printers.get_preset_with_vendor_profile(machine);
    std::optional<PresetWithVendorProfile> process;
    const bool include_incompatible = args.value("include_incompatible", false);
    if (args.contains("process")) {
        const auto& selected_process = exact_preset(bundle.prints, args.at("process").get<std::string>(), "process");
        process.emplace(bundle.prints.get_preset_with_vendor_profile(selected_process));
    }

    json result = {{"type", type}, {"machine", machine.name}, {"presets", json::array()}};
    for (const auto& preset : collection.get_presets()) {
        bool entry_compatible = true;
        json active = false;
        if (type == "machine") {
            if (!selectable_machine(bundle, preset))
                continue;
            active = preset.name == bundle.printers.get_edited_preset().name;
        } else if (type == "process") {
            if (!installed(preset))
                continue;
            entry_compatible = compatible(collection, preset, target);
            active = preset.name == bundle.prints.get_edited_preset().name;
        } else {
            if (!installed(preset))
                continue;
            entry_compatible = compatible(collection, preset, target, process ? &*process : nullptr);
            active = json::array();
            for (size_t i = 0; i < bundle.filament_presets.size(); ++i)
                if (bundle.filament_presets[i] == preset.name)
                    active.push_back(i + 1);
        }
        if (!entry_compatible && !include_incompatible)
            continue;
        const json facts = type == "machine" ? machine_facts(preset)
                           : type == "process" ? process_facts(preset) : filament_facts(preset);
        result["presets"].push_back(preset_entry(preset, entry_compatible, active, facts));
    }
    return result;
}

json preset_details(PresetBundle& bundle, const json& args)
{
    const auto type = args.at("type").get<std::string>();
    const auto& collection = preset_collection(bundle, type);
    const auto& preset = exact_preset(collection, args.at("name").get<std::string>(), type.c_str());
    json values = json::object();
    if (!args.contains("keys")) {
        for (const auto& key : preset.config.keys())
            values[key] = preset.config.option(key)->serialize();
    } else {
        std::vector<std::string> unknown;
        for (const auto& key : args.at("keys")) {
            const auto name = key.get<std::string>();
            if (!preset.config.has(name)) {
                unknown.push_back(name);
                continue;
            }
            values[name] = preset.config.option(name)->serialize();
        }
        if (!unknown.empty()) {
            std::string names;
            for (size_t i = 0; i < unknown.size(); ++i) {
                if (i != 0)
                    names += ", ";
                names += unknown[i];
            }
            throw std::runtime_error("Unknown preset option keys: " + names);
        }
    }
    return {{"name", preset.name}, {"type", type}, {"inherits", preset.inherits()},
            {"is_system", preset.is_system}, {"values", values}};
}

json filament_slots_result(PresetBundle& bundle)
{
    const auto* filament_colors = bundle.project_config.option<ConfigOptionStrings>("filament_colour");
    json result = json::array();
    for (size_t i = 0; i < bundle.filament_presets.size(); ++i) {
        const auto* preset = bundle.filaments.find_preset(bundle.filament_presets[i], false);
        const std::string color = filament_colors && i < filament_colors->values.size() ? filament_colors->values[i] : std::string();
        result.push_back({{"slot", static_cast<int>(i) + 1},
                          {"preset", bundle.filament_presets[i]},
                          {"type", preset ? key_fact(*preset, "filament_type") : json()},
                          {"color", color.empty() ? json() : json(color.front() == '#' ? color : "#" + color)}});
    }
    return result;
}

json inspect(Plater& plater, PresetBundle& bundle, const json& args)
{
    auto& plates = plater.get_partplate_list();
    auto& plate = *plates.get_curr_plate();
    const auto& selected = bundle.printers.get_edited_preset();
    auto project_file = into_path(plater.get_project_filename(".3mf"));
    if (!project_file.empty() && !project_file.is_absolute())
        project_file = fs::absolute(project_file);
    const bool project_dirty = plater.is_project_dirty() || bundle.printers.current_is_dirty() ||
        bundle.prints.current_is_dirty() || bundle.filaments.current_is_dirty();
    json result = {{"active_plate", plates.get_curr_plate_index() + 1}, {"plate_count", plates.get_plate_count()},
                   {"project_object_count", plater.model().objects.size()},
                   {"project_path", project_file.empty() ? json() : json(into_u8(from_path(project_file)))},
                   {"project_dirty", project_dirty},
                   {"plate_name", plate.get_plate_name()}, {"objects", json::array()},
                   {"active_machine", selected.name}, {"nozzle_variant", printer_option(selected, "printer_variant")},
                   {"active_process", bundle.prints.get_edited_preset().name},
                   {"process_modified", bundle.prints.current_is_dirty()},
                   {"active_filaments", bundle.filament_presets},
                   {"filament_slots", filament_slots_result(bundle)},
                   {"machines", json::array()}, {"processes", json::array()}, {"filaments", json::array()}};
    const auto& objects = plater.model().objects;
    for (const auto& [object_index, instance_index] : plate.get_obj_and_inst_set()) {
        if (object_index < 0 || static_cast<size_t>(object_index) >= objects.size())
            continue;
        const auto& object = *objects[object_index];
        if (instance_index < 0 || static_cast<size_t>(instance_index) >= object.instances.size())
            continue;
        const Vec3d position = object.instances[instance_index]->get_offset() - plate.get_origin();
        result["objects"].push_back({{"name", object.name}, {"instance", instance_index + 1},
                                     {"position_mm", {position.x(), position.y(), position.z()}}});
    }
    const auto active_machine_name = bundle.printers.get_edited_preset().name;
    for (const auto& preset : bundle.printers.get_presets())
        if (selectable_machine(bundle, preset)) {
            json nozzle_diameter = key_fact(preset, "nozzle_diameter");
            json machine = {{"name", preset.name}, {"printer_model", printer_option(preset, "printer_model")},
                            {"nozzle_variant", printer_option(preset, "printer_variant")},
                            {"is_system", preset.is_system}, {"active", preset.name == active_machine_name}};
            if (!nozzle_diameter.is_null())
                machine["nozzle_diameter"] = nozzle_diameter;
            result["machines"].push_back(machine);
        }

    const auto& machine = args.contains("machine") ? exact_machine(bundle, args.at("machine")) : selected;
    const auto target = bundle.printers.get_preset_with_vendor_profile(machine);
    std::optional<PresetWithVendorProfile> process;
    if (args.contains("process")) {
        const auto& selected_process = exact_preset(bundle.prints, args.at("process").get<std::string>(), "process");
        if (!compatible(bundle.prints, selected_process, target))
            throw std::runtime_error("Process preset is incompatible with " + machine.name + ": " + selected_process.name);
        process.emplace(bundle.prints.get_preset_with_vendor_profile(selected_process));
    }
    for (const auto& preset : bundle.prints.get_presets())
        if (installed(preset) && compatible(bundle.prints, preset, target))
            result["processes"].push_back(preset.name);
    for (const auto& preset : bundle.filaments.get_presets())
        if (installed(preset) && compatible(bundle.filaments, preset, target, process ? &*process : nullptr))
            result["filaments"].push_back(preset.name);
    return result;
}

void select_presets(GUI_App& app, Plater& plater, PresetBundle& bundle, const json& args)
{
    const bool has_machine = args.contains("machine");
    const bool has_process = args.contains("process");
    const bool has_filaments = args.contains("filaments");
    if (!has_machine && !has_process && !has_filaments)
        throw std::runtime_error("Supply at least one of machine, process, or filaments");
    const auto machine_name = has_machine ? args.at("machine").get<std::string>()
                                           : bundle.printers.get_edited_preset().name;
    std::vector<std::string> filament_names = has_filaments
        ? args.at("filaments").get<std::vector<std::string>>() : bundle.filament_presets;
    if (has_filaments && filament_names.size() != bundle.filament_presets.size())
        throw std::runtime_error("Supply exactly one filament preset per existing project slot. Use filament_slot_add or filament_slot_remove to change the slot count.");
    if (multi_nozzle_diameter_mode_enabled(bundle.project_config))
        throw std::runtime_error("Preset selection requires single-diameter mode. Change nozzle mode in Bambu Studio first.");
    if (bundle.printers.current_is_dirty() || bundle.prints.current_is_dirty() || bundle.filaments.current_is_dirty())
        throw std::runtime_error("The process, machine or filament preset has unsaved edits. Call settings_reset with scope=\"project\" to discard MCP setting changes, or save or discard the edits in Bambu Studio, before switching presets.");

    const auto& machine = exact_machine(bundle, machine_name);
    const auto target = bundle.printers.get_preset_with_vendor_profile(machine);
    std::optional<PresetWithVendorProfile> target_process;
    std::string process_name;
    bool keep_active_process = false;
    if (has_process) {
        process_name = args.at("process").get<std::string>();
        const auto& process = exact_preset(bundle.prints, process_name, "process");
        if (!compatible(bundle.prints, process, target))
            throw std::runtime_error("Process preset is incompatible with " + machine_name + ": " + process_name);
        target_process.emplace(bundle.prints.get_preset_with_vendor_profile(process));
    } else {
        const auto& active_process = bundle.prints.get_edited_preset();
        process_name = active_process.name;
        if (compatible(bundle.prints, active_process, target)) {
            target_process.emplace(bundle.prints.get_preset_with_vendor_profile(active_process));
            keep_active_process = true;
        }
    }
    for (size_t i = 0; i < bundle.filament_presets.size(); ++i) {
        if (bundle.is_mixed_filament(i))
            throw std::runtime_error("Resolve mixed filament slots in Bambu Studio before switching presets");
        if (!has_filaments)
            continue;
        const auto& filament = exact_preset(bundle.filaments, filament_names[i], "filament");
        if (!compatible(bundle.filaments, filament, target, target_process ? &*target_process : nullptr)) {
            throw std::runtime_error(target_process
                ? "Filament preset is incompatible with " + machine_name + " / " + process_name + ": " + filament.name
                : "Filament preset is incompatible with " + machine_name + ": " + filament.name);
        }
    }

    auto* printer_tab = app.get_tab(Preset::TYPE_PRINTER);
    auto* print_tab = app.get_tab(Preset::TYPE_PRINT);
    auto* filament_tab = app.get_tab(Preset::TYPE_FILAMENT);
    if (!printer_tab || !print_tab || !filament_tab)
        throw std::runtime_error("Preset tabs are not ready");

    const auto select = [](PresetCollection& collection, Tab& tab, const std::string& name) {
        if (collection.get_edited_preset().name != name &&
            (!tab.select_preset(name, false, "", false, true) || collection.get_edited_preset().name != name))
            throw std::runtime_error("Bambu Studio could not select " + name + ". Inspect the current presets before retrying.");
    };
    plater.take_snapshot("Select presets");
    if (bundle.printers.get_edited_preset().name != machine_name)
        plater.update_objects_position_when_select_preset([&] {
            select(bundle.printers, *printer_tab, machine_name);
            plater.on_config_change(bundle.full_config());
        });
    if (has_process)
        select(bundle.prints, *print_tab, process_name);
    else if (keep_active_process)
        select(bundle.prints, *print_tab, process_name);
    if (has_filaments) {
        if (filament_names.size() == 1)
            select(bundle.filaments, *filament_tab, filament_names.front());
        for (size_t i = 0; i < filament_names.size(); ++i)
            bundle.set_filament_preset(i, filament_names[i]);
    }
    plater.sidebar().refresh_filament_diameter_buttons(true);
    plater.on_config_change(bundle.full_config());
    plater.get_partplate_list().invalid_all_slice_result();
    plater.update_project_dirty_from_presets();
    bundle.export_selections(*app.app_config);
    if (!bundle.incompatible_nozzle_diameter_slots.empty()) {
        const auto slot = bundle.incompatible_nozzle_diameter_slots.front();
        throw std::runtime_error("Filament slot " + std::to_string(slot + 1) +
                                 " is incompatible with the configured nozzle setup. Inspect the current selections.");
    }
    if (has_filaments && bundle.filament_presets != filament_names)
        throw std::runtime_error("Bambu Studio resolved different filament presets. Inspect the current selections.");
}

fs::path file_argument(const json& args, const char* extension)
{
    const auto path = args.at("path").get<std::string>();
    if (path.find('\0') != std::string::npos || path.find_first_of("\"'<>") != std::string::npos)
        throw std::runtime_error("Path contains characters unsupported by Bambu Studio");
    const auto file = into_path(wxString::FromUTF8(path));
    if (!file.is_absolute() || !boost::iends_with(file.extension().string(), extension))
        throw std::runtime_error(std::string("Expected an absolute ") + extension + " path");
    return file;
}

void save_copy(Plater& plater, const fs::path& output)
{
    if (!fs::is_directory(output.parent_path()) || fs::exists(fs::symlink_status(output)))
        throw std::runtime_error("Choose a new .3mf path in an existing directory");
    // Export beside the destination, then publish with a no-replace operation.
    const auto staging = output.parent_path() / fs::unique_path(".bambu-mcp-%%%%%%%%%%%%");
    if (!fs::create_directory(staging))
        throw std::runtime_error("Could not create a staging directory");
    struct Cleanup {
        fs::path directory;
        ~Cleanup() { boost::system::error_code ignored; fs::remove_all(directory, ignored); }
    } cleanup{staging};
    const auto temporary = staging / output.filename();
    if (auto* canvas = plater.get_assmeble_canvas3D())
        canvas->prepare_assembly_steps_for_project_save();
    if (plater.export_3mf(temporary, SaveStrategy::SplitModel | SaveStrategy::ShareMesh | SaveStrategy::Silence) < 0)
        throw std::runtime_error("Bambu Studio could not save an editable project");
    fs::create_hard_link(temporary, output);

    Slic3r::remove_backup(plater.model(), false);
    plater.set_project_filename(from_path(output));
    plater.up_to_date(true, false);
    plater.up_to_date(true, true);
    wxGetApp().update_saved_preset_from_current_preset();
    plater.reset_project_dirty_after_save();
}

json statistics(Plater& plater)
{
    auto& plates = plater.get_partplate_list();
    auto* plate = plates.get_curr_plate();
    json report = {{"plate", plates.get_curr_plate_index() + 1}};
    if (plater.is_background_process_slicing()) {
        report["status"] = "slicing";
        return report;
    }
    const auto* result = plate->get_slice_result();
    if (!plate->is_slice_result_valid() || !result) {
        report["status"] = "no_valid_slice";
        return report;
    }

    report["status"] = "sliced";
    const auto& stats = result->print_statistics;
    const double time = stats.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)].time;
    if (time > 0)
        report["print_time_seconds"] = time;
    report["filament"] = json::array();
    for (const auto& [slot, volume] : stats.total_volumes_per_extruder) {
        json entry = {{"slot", slot + 1}, {"volume_mm3", volume}};
        if (slot < result->filament_densities.size() && result->filament_densities[slot] > 0)
            entry["mass_g"] = volume * result->filament_densities[slot] / 1000;
        if (slot < result->filament_diameters.size() && result->filament_diameters[slot] > 0) {
            const double diameter = result->filament_diameters[slot];
            entry["length_mm"] = volume / (std::acos(-1.0) * diameter * diameter / 4);
        }
        report["filament"].push_back(std::move(entry));
    }
    return report;
}

void require_clean_filament_presets(PresetBundle& bundle)
{
    if (bundle.filaments.current_is_dirty())
        throw std::runtime_error("The process, machine or filament preset has unsaved edits. Call settings_reset with scope=\"project\" to discard MCP setting changes, or save or discard the edits in Bambu Studio, before switching presets.");
}

std::optional<PresetWithVendorProfile> compatible_active_process(PresetBundle& bundle,
                                                                  const PresetWithVendorProfile& machine)
{
    const auto& process = bundle.prints.get_edited_preset();
    if (!compatible(bundle.prints, process, machine))
        return std::nullopt;
    return bundle.prints.get_preset_with_vendor_profile(process);
}

json filament_slot_add(GUI_App& app, Plater& plater, PresetBundle& bundle, const json& args)
{
    require_clean_filament_presets(bundle);
    if (multi_nozzle_diameter_mode_enabled(bundle.project_config))
        throw std::runtime_error("Filament slot changes require single-diameter mode. Change nozzle mode in Bambu Studio first.");
    if (plater.sidebar().combos_filament().size() >= MAX_PHYSICAL_FILAMENT_COUNT ||
        bundle.filament_presets.size() >= MAX_FILAMENT_COUNT)
        throw std::runtime_error("Bambu Studio cannot add another filament slot");

    std::optional<PresetWithVendorProfile> target_process;
    std::optional<std::string> preset_name;
    if (args.contains("preset")) {
        preset_name = args.at("preset").get<std::string>();
        const auto& machine = bundle.printers.get_edited_preset();
        const auto target = bundle.printers.get_preset_with_vendor_profile(machine);
        const auto& preset = exact_preset(bundle.filaments, *preset_name, "filament");
        const auto compatible_process = compatible_active_process(bundle, target);
        if (compatible_process)
            target_process.emplace(compatible_process->preset, compatible_process->vendor);
        if (!compatible(bundle.filaments, preset, target, target_process ? &*target_process : nullptr))
            throw std::runtime_error("Filament preset is incompatible with the active machine: " + *preset_name);
    }

    Plater::TakeSnapshot snapshot(&plater, "Add Filament");
    const size_t old_count = bundle.filament_presets.size();
    const size_t new_slot = plater.sidebar().combos_filament().size();
    // Sidebar::add_custom_filament sets the preset during creation, so the sidebar combo shows
    // the requested preset right away; without a preset, add the slot the normal way.
    if (preset_name)
        plater.sidebar().add_custom_filament(Plater::get_next_color_for_filament(), *preset_name);
    else
        plater.sidebar().add_filament();
    if (bundle.filament_presets.size() <= old_count || new_slot >= bundle.filament_presets.size())
        throw std::runtime_error("Bambu Studio did not add a filament slot");
    if (preset_name)
        bundle.set_filament_preset(new_slot, *preset_name);
    plater.sidebar().refresh_filament_diameter_buttons(true);
    plater.on_config_change(bundle.full_config());
    plater.get_partplate_list().invalid_all_slice_result();
    plater.set_plater_dirty(true);
    plater.update_project_dirty_from_presets();
    bundle.export_selections(*app.app_config);
    plater.update();
    return {{"filament_slots", filament_slots_result(bundle)}};
}

json filament_slot_remove(GUI_App& app, Plater& plater, PresetBundle& bundle, const json& args)
{
    require_clean_filament_presets(bundle);
    const size_t slot_count = bundle.filament_presets.size();
    const int slot = args.at("slot").get<int>();
    if (slot < 1 || static_cast<size_t>(slot) > slot_count)
        throw std::runtime_error("slot must be between 1 and " + std::to_string(slot_count));
    const bool has_replacement = args.contains("replace_with");
    const int replace_with = has_replacement ? args.at("replace_with").get<int>() : -1;
    if (has_replacement && (replace_with < 1 || static_cast<size_t>(replace_with) > slot_count))
        throw std::runtime_error("replace_with must be between 1 and " + std::to_string(slot_count));
    if (has_replacement && replace_with == slot)
        throw std::runtime_error("replace_with must be a different filament slot");

    // MCP slot numbers are 1-based. Plater::delete_filament's underlying removal path is 0-based and
    // uses -1 for a plain delete. The public Sidebar wrapper can show modal warnings, so this uses the
    // same non-interactive PresetBundle/PartPlate/Plater sequence it runs after those warnings.
    const size_t filament_id = static_cast<size_t>(slot) - 1;
    // Mirror Sidebar::delete_filament's guards up front: it refuses any delete while only one
    // physical slot remains, and its mixed-slot and used-slot warnings are modal, so refuse them.
    if (bundle.physical_filament_config_indices().size() <= 1)
        throw std::runtime_error("The last remaining physical filament slot cannot be removed");
    if (bundle.is_mixed_filament(filament_id))
        throw std::runtime_error("Filament slot " + std::to_string(slot) +
                                 " is a mixed filament slot. Resolve the mixed filament in Bambu Studio before removing it.");
    // A physical slot used as a component by a mixed filament would break that mixed filament on
    // delete; the GUI warns with a modal dialog here, so refuse instead.
    if (const auto* components = bundle.project_config.option<ConfigOptionStrings>("filament_mixed_components")) {
        const unsigned int fid1 = static_cast<unsigned int>(filament_id) + 1;
        std::vector<int> mixed_using;
        for (size_t i = 0; i < components->values.size(); ++i) {
            if (!bundle.is_mixed_filament(i))
                continue;
            const std::vector<unsigned int> comps = parse_mixed_components(components->values[i]);
            if (std::find(comps.begin(), comps.end(), fid1) != comps.end())
                mixed_using.push_back(static_cast<int>(i) + 1);
        }
        if (!mixed_using.empty()) {
            std::string slots_text;
            for (size_t i = 0; i < mixed_using.size(); ++i) {
                if (i != 0)
                    slots_text += ", ";
                slots_text += std::to_string(mixed_using[i]);
            }
            throw std::runtime_error("Filament slot " + std::to_string(slot) +
                                     " is used as a component by mixed filament slot " + slots_text +
                                     ". Removing it would make those mixed filaments unusable. Resolve them in Bambu Studio first.");
        }
    }
    const int replace_id = has_replacement ? replace_with - 1 : -1;
    std::vector<unsigned char> is_mixed_before_delete;
    if (const auto* mixed = bundle.project_config.option<ConfigOptionBools>("filament_is_mixed"))
        is_mixed_before_delete = mixed->values;

    // Mirror Sidebar::delete_filament's Filament-tab reselect: removing slot 1 (or the only
    // edited filament) selects filament_presets[0] in the Filament tab before the delete. The
    // filament collection is clean here, so select_preset cannot show the dirty-preset dialog.
    const bool reselect_first = filament_id == 0 || bundle.is_the_only_edited_filament(static_cast<unsigned int>(filament_id));
    Tab* filament_tab = nullptr;
    if (reselect_first) {
        filament_tab = app.get_tab(Preset::TYPE_FILAMENT);
        if (!filament_tab)
            throw std::runtime_error("The filament settings tab is not ready");
    }

    Plater::TakeSnapshot snapshot(&plater, "Delete Filament");
    if (reselect_first)
        filament_tab->select_preset(bundle.filament_presets[0], false, "", true);
    bundle.update_num_filaments(static_cast<unsigned int>(filament_id));
    const size_t count_after_delete = bundle.filament_presets.size();
    plater.get_partplate_list().on_filament_deleted(count_after_delete, static_cast<int>(filament_id));
    plater.on_filaments_delete(count_after_delete, static_cast<int>(filament_id),
                                replace_id > static_cast<int>(filament_id) ? replace_id - 1 : replace_id,
                                is_mixed_before_delete);
    if (auto* print_tab = app.get_tab(Preset::TYPE_PRINT))
        print_tab->update();
    plater.get_partplate_list().invalid_all_slice_result();
    plater.set_plater_dirty(true);
    plater.update_project_dirty_from_presets();
    bundle.export_selections(*app.app_config);
    plater.update();
    return {{"filament_slots", filament_slots_result(bundle)}};
}

} // namespace

json run_project_tool(GUI_App& app, const std::string& name, const json& args)
{
    if (app.is_recreating_gui())
        throw std::runtime_error("Bambu Studio is rebuilding its GUI; retry when it is ready");

    auto* plater = app.plater();
    if (app.is_closing() || !plater || !app.preset_bundle || plater->is_loading_project())
        throw std::runtime_error("Bambu Studio is loading or closing");
    for (auto* window : wxTopLevelWindows)
        if (auto* dialog = dynamic_cast<wxDialog*>(window); dialog && dialog->IsModal())
            throw std::runtime_error("Close the active Bambu Studio dialog and retry");

    auto& bundle = *app.preset_bundle;
    if (name == "plate_statistics")
        return statistics(*plater);
    if (name == "plate_inspect")
        return inspect(*plater, bundle, args);
    if (name == "presets_list")
        return list_presets(bundle, args);
    if (name == "preset_details")
        return preset_details(bundle, args);
    if (name == "settings_get")
        return settings_get(bundle, *plater, args);
    if (plate_object_tool_is_read_only(name))
        return run_plate_tool(app, *plater, bundle, name, args);
    if (name == "ams_status")
        return run_ams_tool(app);
    if (project_busy(*plater))
        throw std::runtime_error("Bambu Studio is busy with a plate operation");
    if (name == "project_open") {
        const auto path = file_argument(args, ".3mf");
        if (boost::iends_with(into_u8(from_path(path)), ".gcode.3mf") ||
            !fs::is_regular_file(path) || !is_bbs_project_3mf(into_u8(from_path(path))))
            throw std::runtime_error("Expected an existing Bambu Studio project .3mf");
        if (plater->is_project_dirty() || bundle.printers.current_is_dirty() ||
            bundle.prints.current_is_dirty() || bundle.filaments.current_is_dirty())
            throw std::runtime_error("Save or close the current project in Bambu Studio before opening another");
        if (plater->load_project(from_path(path), "-", false) == wxID_CANCEL || plater->model().objects.empty())
            throw std::runtime_error("Bambu Studio did not open a project with editable models");
        if (plater->only_gcode_mode() || plater->is_gcode_3mf())
            throw std::runtime_error("Open an editable project to continue");
        return inspect(*plater, bundle, json::object());
    }

    if (name == "project_new") {
        // Same dirty gate project_open applies: refuse to discard unsaved project or preset edits.
        if (plater->is_project_dirty() || bundle.printers.current_is_dirty() ||
            bundle.prints.current_is_dirty() || bundle.filaments.current_is_dirty())
            throw std::runtime_error("Save or close the current project in Bambu Studio before starting a new one");
        // skip_confirm and silent keep File > New from showing any dialog.
        plater->new_project(true, true);
        return inspect(*plater, bundle, json::object());
    }

    if (plater->only_gcode_mode() || plater->is_gcode_3mf())
        throw std::runtime_error("Open an editable project or start a new project in Bambu Studio");
    if (is_plate_object_tool(name))
        return run_plate_tool(app, *plater, bundle, name, args);
    if (name == "settings_set") {
        return settings_set(app, *plater, bundle, args);
    }
    if (name == "settings_reset") {
        return settings_reset(app, *plater, bundle, args);
    }
    if (name == "project_import") {
        const auto path = file_argument(args, ".stl");
        if (!fs::is_regular_file(path))
            throw std::runtime_error("STL file not found");
        Plater::TakeSnapshot snapshot(plater, "Import STL");
        const auto objects = plater->load_files(std::vector<fs::path>{path}, LoadStrategy::LoadModel);
        if (objects.empty())
            throw std::runtime_error("Bambu Studio did not import any models from the STL");
        return inspect(*plater, bundle, json::object());
    }
    if (name == "presets_select") {
        select_presets(app, *plater, bundle, args);
        return inspect(*plater, bundle, json::object());
    }
    if (name == "filament_slot_add")
        return filament_slot_add(app, *plater, bundle, args);
    if (name == "filament_slot_remove")
        return filament_slot_remove(app, *plater, bundle, args);
    if (name == "plate_slice") {
        if (!selectable_machine(bundle, bundle.printers.get_edited_preset()))
            throw std::runtime_error("The active machine must be an installed printer preset before slicing");
        if (!plater->get_partplate_list().get_curr_plate()->has_printable_instances())
            throw std::runtime_error("The active plate has no printable instances");
        if (plater->has_post_process_scripts())
            throw std::runtime_error("MCP slicing requires a process with no post-processing scripts");
        plater->reslice();
        auto report = statistics(*plater);
        if (report.at("status") == "no_valid_slice")
            throw std::runtime_error("Bambu Studio did not start slicing. Check the active plate for validation errors.");
        return report;
    }
    if (name == "project_save") {
        const auto path = file_argument(args, ".3mf");
        if (boost::iends_with(into_u8(from_path(path)), ".gcode.3mf"))
            throw std::runtime_error("Use a project .3mf suffix");
        save_copy(*plater, path);
        return {{"path", args.at("path")}, {"plate_count", plater->get_partplate_list().get_plate_count()}};
    }
    throw std::runtime_error("Unknown project tool");
}

} // namespace Slic3r::GUI::Mcp
