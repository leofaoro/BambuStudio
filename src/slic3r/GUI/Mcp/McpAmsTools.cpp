// SPDX-License-Identifier: AGPL-3.0-only
// Read-only AMS status for the native MCP server. All device values are copied into JSON on the UI
// thread before this function returns; no MachineObject, DevAms, or DevAmsTray pointer is retained.

#include "McpAmsTools.hpp"

#include "slic3r/GUI/DeviceCore/DevFilaSystem.h"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "libslic3r/PresetBundle.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r::GUI::Mcp {
namespace {

using nlohmann::json;

json nullable_int(const std::string& value)
{
    if (value.empty())
        return json();
    try {
        size_t used = 0;
        const int parsed = std::stoi(value, &used);
        return used == value.size() ? json(parsed) : json();
    } catch (const std::exception&) {
        return json();
    }
}

std::string normalized_color(std::string color)
{
    if (!color.empty() && color.front() == '#')
        color.erase(color.begin());
    std::transform(color.begin(), color.end(), color.begin(),
                   [](unsigned char character) { return static_cast<char>(std::toupper(character)); });
    return color;
}

bool colors_match(const std::string& left, const std::string& right)
{
    const std::string left_color = normalized_color(left);
    const std::string right_color = normalized_color(right);
    if (left_color.empty() || right_color.empty())
        return false;
    const size_t length = std::min<size_t>(std::min(left_color.size(), right_color.size()), 8);
    return left_color.compare(0, length, right_color, 0, length) == 0;
}

json color_json(const std::string& color)
{
    if (color.empty())
        return json();
    const std::string value = normalized_color(color);
    if (value.size() == 6 || value.size() == 8)
        return "#" + value;
    return json();
}

const char* ams_type_name(DevAmsType type)
{
    switch (type) {
        case DevAmsType::EXT_SPOOL: return "external_spool";
        case DevAmsType::AMS: return "ams";
        case DevAmsType::AMS_LITE: return "ams_lite";
        case DevAmsType::N3F: return "ams_2pro";
        case DevAmsType::N3S: return "ams_ht";
        case DevAmsType::AMS_LITE_MIXED: return "ams_lite_mixed";
        case DevAmsType::ZMULTI_A: return "ams_3h";
        case DevAmsType::ZMULTI_B: return "ams_b";
        default: return "other";
    }
}

std::string tray_label(const std::string& dev_id, const std::string& ams_id, const std::string& slot_id, DevAmsType ams_type)
{
    try {
        return DevFilaSystem::GetTrayNameByAmsSlotId(dev_id, std::stoi(ams_id), std::stoi(slot_id), ams_type);
    } catch (const std::exception&) {
        return {};
    }
}

bool installed_preset(const Preset& preset)
{
    return preset.is_visible && !preset.is_default && !preset.is_project_embedded;
}

json matching_presets(PresetBundle& bundle, const std::string& setting_id, const std::string& tray_color)
{
    json result = json::array();
    if (setting_id.empty() || bundle.printers.get_edited_preset().name.empty())
        return result;
    const auto& machine = bundle.printers.get_edited_preset();
    const auto target = bundle.printers.get_preset_with_vendor_profile(machine);
    struct Candidate
    {
        int score;
        std::string name;
    };
    std::vector<Candidate> candidates;
    for (const auto& preset : bundle.filaments.get_presets()) {
        if (!installed_preset(preset) || preset.filament_id != setting_id)
            continue;
        const auto candidate = bundle.filaments.get_preset_with_vendor_profile(preset);
        if (!is_compatible_with_printer(candidate, target))
            continue;
        const auto* preset_colors = preset.config.option<ConfigOptionStrings>("filament_colour");
        const std::string preset_color = preset_colors && !preset_colors->values.empty() ? preset_colors->values.front() : std::string();
        int score = 0;
        if (colors_match(preset_color, tray_color))
            score = preset.inherits().empty() ? 2 : 1;
        candidates.push_back({score, preset.name});
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& left, const Candidate& right) {
        return left.score > right.score;
    });
    for (const auto& candidate : candidates)
        result.push_back(candidate.name);
    return result;
}

json tray_json(const DevAmsTray& tray, int slot, bool loaded, PresetBundle* bundle, const std::string& label)
{
    const bool remain_percent_known = loaded &&
        tray.remain_fetch_status == DevAmsTray::RemainFetchStatus::Done;
    return {{"slot", slot},
            {"label", label.empty() ? json() : json(label)},
            {"loaded", loaded},
            {"filament_type", tray.get_display_filament_type()},
            {"color", color_json(tray.color)},
            {"filament_code", tray.tray_id_name},
            {"sub_brand", tray.sub_brands},
            {"remain_percent", remain_percent_known && tray.remain >= 0 && tray.remain <= 100 ? json(tray.remain) : json()},
            {"remain_g", tray.remain_g >= 0 ? json(tray.remain_g) : json()},
            {"nozzle_temp_min", nullable_int(tray.nozzle_temp_min)},
            {"nozzle_temp_max", nullable_int(tray.nozzle_temp_max)},
            {"matching_presets", bundle ? matching_presets(*bundle, tray.setting_id, tray.color) : json::array()}};
}

// Mirrors how the Device tab's AMS panel decides a slot shows filament:
// AMSinfo::parse_ams_info (AMS units) and AMSinfo::parse_ext_info (external
// feeds) in src/slic3r/GUI/Widgets/AMSItem.cpp. An AMS slot shows filament only
// when is_exists and is_tray_info_ready() both hold, while an external feed
// shows filament whenever its tray info is ready and never consults is_exists,
// because multi-unit printers such as ams_3h report external-feed tray info
// even when is_exists is false.
bool tray_shows_filament(const DevAmsTray& tray, bool external_feed)
{
    if (external_feed)
        return tray.is_tray_info_ready();
    return tray.is_exists && tray.is_tray_info_ready();
}

json no_printer_result()
{
    return {{"printer_connected", false},
            {"printer", nullptr},
            {"ams", json::array()},
            {"external_spools", json::array()},
            {"note", "No printer is selected or connected. Connect your printer in Bambu Studio's Device tab."}};
}

} // namespace

nlohmann::json run_ams_tool(GUI_App& app)
{
    DeviceManager* device_manager = app.getDeviceManager();
    MachineObject* machine = device_manager ? device_manager->get_selected_machine() : nullptr;
    if (machine == nullptr || !machine->is_connected())
        return no_printer_result();
    if (!app.preset_bundle)
        throw std::runtime_error("The preset bundle is not ready");

    const std::string printer_model = into_u8(machine->get_printer_type_display_str());
    const std::string active_machine_name = app.preset_bundle->printers.get_edited_preset().name;
    const std::string active_printer_model = app.preset_bundle->printers.get_edited_preset().get_printer_type(app.preset_bundle);
    const bool printer_matches_active_machine = active_printer_model == machine->get_show_printer_type();
    json printer = {{"name", machine->get_dev_name()},
                    {"model", printer_model},
                    {"connection", machine->is_lan_mode_printer() ? "lan" :
                                    machine->is_cloud_mode_printer() ? "cloud" : "unknown"}};
    json result = {{"printer_connected", true},
                   {"printer", std::move(printer)},
                   {"active_machine", active_machine_name},
                   {"printer_matches_active_machine", printer_matches_active_machine},
                   {"ams", json::array()},
                   {"external_spools", json::array()}};
    if (!printer_matches_active_machine)
        result["note"] = "The connected printer is " + printer_model + " but the active machine preset is " + active_machine_name +
                         ". Select a " + printer_model + " machine preset with presets_select before using matching_presets.";

    const auto fila_system = machine->GetFilaSystem();
    if (fila_system) {
        size_t ams_position = 0;
        for (const auto& [ams_id, ams] : fila_system->GetAmsList()) {
            if (ams == nullptr) {
                ++ams_position;
                continue;
            }
            json humidity = json::object();
            if (ams->SupportHumidityLevel() && ams->GetHumidityLevel() >= 0)
                humidity["level"] = ams->GetHumidityLevel();
            if (ams->SupportHumidityPercent() && ams->GetHumidityPercent() >= 0)
                humidity["percent"] = ams->GetHumidityPercent();
            json entry = {{"ams", static_cast<int>(ams_position) + 1},
                          {"ams_id", ams_id},
                          {"type", ams_type_name(ams->GetAmsType())},
                          {"humidity", humidity.empty() ? json() : std::move(humidity)},
                          {"trays", json::array()}};
            size_t tray_position = 0;
            for (const auto& [tray_id, tray] : ams->GetTrays()) {
                if (tray == nullptr) {
                    ++tray_position;
                    continue;
                }
                int slot = 0;
                try {
                    slot = std::stoi(tray_id) + 1;
                } catch (const std::exception&) {
                    slot = static_cast<int>(tray_position) + 1;
                }
                const DevAmsType label_type = ams->IsAmsLiteMixed() ? DevAmsType::AMS_LITE_MIXED : ams->GetAmsType();
                entry["trays"].push_back(tray_json(*tray, slot, tray_shows_filament(*tray, false), app.preset_bundle,
                                                   tray_label(machine->get_dev_id(), ams_id, tray_id, label_type)));
                ++tray_position;
            }
            result["ams"].push_back(std::move(entry));
            ++ams_position;
        }

        // Report every external spool, the same way the Device tab lists each
        // virtual tray (StatusPanel parses every GetVirtualTrays() entry).
        for (const auto& [vt_id, vt_tray] : fila_system->GetVirtualTrays()) {
            json external = tray_json(vt_tray, 1, tray_shows_filament(vt_tray, true), app.preset_bundle,
                                      tray_label(machine->get_dev_id(), vt_id, vt_id, DevAmsType::EXT_SPOOL));
            external["vt_id"] = vt_id;
            result["external_spools"].push_back(std::move(external));
        }
    }
    return result;
}

} // namespace Slic3r::GUI::Mcp
