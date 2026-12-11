// SPDX-License-Identifier: AGPL-3.0-only
#include "McpProjectTools.hpp"

#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem/operations.hpp>
#include <wx/dialog.h>

#include <cmath>
#include <optional>
#include <stdexcept>

namespace Slic3r::GUI::Mcp {
namespace {

using nlohmann::json;
namespace fs = boost::filesystem;

bool installed(const Preset& preset)
{
    return preset.is_visible && !preset.is_default && !preset.is_project_embedded;
}

std::string printer_option(const Preset& preset, const char* key)
{
    const auto* option = preset.config.option<ConfigOptionString>(key);
    return option ? option->value : std::string();
}

bool h3c(const Preset& preset)
{
    return installed(preset) && printer_option(preset, "printer_model") == "Bambu Lab H3C";
}

bool selectable_h3c(const Preset& preset)
{
    return h3c(preset) && !printer_option(preset, "printer_variant").empty();
}

const Preset& exact_preset(const PresetCollection& collection, const std::string& name, const char* kind)
{
    const auto* preset = collection.find_preset(name, false);
    if (!preset || preset->name != name || !installed(*preset))
        throw std::runtime_error(std::string("Exact installed ") + kind + " preset not found: " + name);
    return *preset;
}

const Preset& exact_h3c(PresetBundle& bundle, const std::string& name)
{
    const auto& preset = exact_preset(bundle.printers, name, "machine");
    if (!selectable_h3c(preset))
        throw std::runtime_error("Select an installed Bambu Lab H3C machine preset with an explicit nozzle variant");
    return preset;
}

bool compatible(const PresetCollection& collection, const Preset& preset, const PresetWithVendorProfile& machine,
                const PresetWithVendorProfile* process = nullptr)
{
    const auto candidate = collection.get_preset_with_vendor_profile(preset);
    return is_compatible_with_printer(candidate, machine) &&
           (!process || is_compatible_with_print(candidate, *process, machine));
}

json inspect(Plater& plater, PresetBundle& bundle, const json& args)
{
    auto& plates = plater.get_partplate_list();
    auto& plate = *plates.get_curr_plate();
    const auto& selected = bundle.printers.get_edited_preset();
    json result = {{"active_plate", plates.get_curr_plate_index() + 1}, {"plate_count", plates.get_plate_count()},
                   {"project_object_count", plater.model().objects.size()},
                   {"plate_name", plate.get_plate_name()}, {"objects", json::array()},
                   {"active_machine", selected.name}, {"nozzle_variant", printer_option(selected, "printer_variant")},
                   {"active_process", bundle.prints.get_edited_preset().name}, {"active_filaments", bundle.filament_presets},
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
    for (const auto& preset : bundle.printers.get_presets())
        if (selectable_h3c(preset) && !bundle.is_multi_nozzle_user_printer_preset(preset))
            result["machines"].push_back({{"name", preset.name}, {"nozzle_variant", printer_option(preset, "printer_variant")}});

    const Preset* machine = args.contains("machine") ? &exact_h3c(bundle, args.at("machine")) : &selected;
    if (!h3c(*machine))
        return result;
    const auto target = bundle.printers.get_preset_with_vendor_profile(*machine);
    std::optional<PresetWithVendorProfile> process;
    if (args.contains("process")) {
        const auto& selected_process = exact_preset(bundle.prints, args.at("process"), "process");
        if (!compatible(bundle.prints, selected_process, target))
            throw std::runtime_error("Process preset is incompatible with " + machine->name + ": " + selected_process.name);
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
    const auto machine_name = args.at("machine").get<std::string>();
    const auto process_name = args.at("process").get<std::string>();
    const auto filament_names = args.at("filaments").get<std::vector<std::string>>();
    if (filament_names.size() != bundle.filament_presets.size())
        throw std::runtime_error("Supply exactly one filament preset per existing project slot");
    if (multi_nozzle_diameter_mode_enabled(bundle.project_config))
        throw std::runtime_error("Preset selection requires single-diameter mode. Change nozzle mode in Bambu Studio first.");
    if (bundle.printers.current_is_dirty() || bundle.prints.current_is_dirty() || bundle.filaments.current_is_dirty())
        throw std::runtime_error("Resolve unsaved preset edits in Bambu Studio before switching presets");

    const auto& machine = exact_h3c(bundle, machine_name);
    if (bundle.is_multi_nozzle_user_printer_preset(machine))
        throw std::runtime_error("Choose an H3C machine preset for a single nozzle diameter: " + machine_name);
    const auto& process = exact_preset(bundle.prints, process_name, "process");
    const auto target = bundle.printers.get_preset_with_vendor_profile(machine);
    const auto target_process = bundle.prints.get_preset_with_vendor_profile(process);
    if (!compatible(bundle.prints, process, target))
        throw std::runtime_error("Process preset is incompatible with " + machine_name + ": " + process_name);
    for (size_t i = 0; i < filament_names.size(); ++i) {
        if (bundle.is_mixed_filament(i))
            throw std::runtime_error("Resolve mixed filament slots in Bambu Studio before switching presets");
        const auto& filament = exact_preset(bundle.filaments, filament_names[i], "filament");
        if (!compatible(bundle.filaments, filament, target, &target_process))
            throw std::runtime_error("Filament preset is incompatible with " + machine_name + " / " + process_name + ": " + filament.name);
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
    plater.take_snapshot("Select H3C presets");
    if (bundle.printers.get_edited_preset().name != machine_name)
        plater.update_objects_position_when_select_preset([&] {
            select(bundle.printers, *printer_tab, machine_name);
            plater.on_config_change(bundle.full_config());
        });
    select(bundle.prints, *print_tab, process_name);
    if (filament_names.size() == 1)
        select(bundle.filaments, *filament_tab, filament_names.front());

    for (size_t i = 0; i < filament_names.size(); ++i)
        bundle.set_filament_preset(i, filament_names[i]);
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
    if (bundle.filament_presets != filament_names)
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
    if (plater->is_background_process_slicing() || !plater->get_ui_job_worker().is_idle())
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

    if (plater->only_gcode_mode() || plater->is_gcode_3mf())
        throw std::runtime_error("Open an editable project or start a new project in Bambu Studio");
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
    if (name == "plate_slice") {
        if (!h3c(bundle.printers.get_edited_preset()))
            throw std::runtime_error("Select an installed H3C machine preset before slicing");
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
