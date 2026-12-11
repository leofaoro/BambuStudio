// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from OrcaSlicer contributors’ McpProtocol at e44bb4f5bd7c10ac84a9a674c7877335fe8c2314.
#include "McpProtocol.hpp"

#include <limits>
#include <stdexcept>
#include <utility>

namespace Slic3r::GUI::Mcp {
namespace {

using nlohmann::json;

constexpr auto modern_version = "2026-07-28";
constexpr auto legacy_version = "2025-11-25";
constexpr auto earlier_version = "2025-06-18";
constexpr int catalog_ttl_ms = 300000;
constexpr auto instructions = "Prepare editable local projects. Inspect or list presets and choose exact names. "
                              "Prefer the active machine unless the user names another. Use plate_list and object_list "
                              "to discover plates and objects. For multi-colour, check ams_status, add slots with "
                              "filament_slot_add using matching_presets, and assign them with object_set_filament or "
                              "part_set_filament. Poll plate_statistics after plate_slice. Save to a new absolute .3mf "
                              "path. Print submission and printer control remain out of scope.";

json tool(const char* name, const char* description, json properties = json::object(), json required = json::array())
{
    return {{"name", name}, {"description", description},
            {"inputSchema", {{"type", "object"}, {"properties", std::move(properties)},
                             {"required", std::move(required)}, {"additionalProperties", false}}}};
}

const json& tools()
{
    const json text = {{"type", "string"}, {"minLength", 1}};
    const json boolean = {{"type", "boolean"}};
    const json path = {{"path", text}};
    const json preset_type = {{"type", "string"}, {"enum", {"machine", "process", "filament"}}};
    const json settings_scope = {{"type", "string"}, {"enum", {"project", "object"}}};
    const json object_index = {{"type", "integer"}};
    const json setting_values = {{"type", "object"}};
    const json setting_keys = {{"type", "array"}, {"items", text}};
    static const json list = json::array({
        tool("project_open", "Open an editable Bambu Studio .3mf by absolute path. Requires a clean current project.", path, {"path"}),
        tool("project_new", "Start a new empty project, like File > New. Refuses with an error if the current project or presets are dirty; save or close them first. No dialog is shown. Returns a plate_inspect-shaped result."),
        tool("project_import", "Import a local STL into the active plate by absolute path.", path, {"path"}),
        tool("plate_inspect", "Inspect the active plate, installed machine, process, filament presets, current project path and dirty state, and the project's 1-based filament slots. Uses the active machine unless machine is given; process narrows filament compatibility.",
             {{"machine", text}, {"process", text}}),
        tool("presets_list", "List installed machine, process, or filament presets with compatibility and key facts. Uses the active machine unless machine is supplied; process narrows filament compatibility.",
             {{"type", preset_type}, {"machine", text}, {"process", text}, {"include_incompatible", boolean}}, {"type"}),
        tool("preset_details", "Read every option or selected options from one exact installed machine, process, or filament preset.",
             {{"type", preset_type}, {"name", text}, {"keys", {{"type", "array"}, {"items", text}}}}, {"type", "name"}),
        tool("presets_select", "Select exact installed presets. Omitted machine keeps the active machine, omitted process keeps a compatible active process or lets Bambu Studio resolve a default, and omitted filaments keep current slots. Supply at least one argument.",
             {{"machine", text}, {"process", text}, {"filaments", {{"type", "array"}, {"items", text}, {"minItems", 1}}}}),
        tool("settings_get", "Read project or object process settings as text in Bambu Studio's own units, for example sparse_infill_density \"15%\" and layer_height \"0.16\". Reading does not change the open project; settings_set and settings_reset keep changes in the open project, project_save saves them, and system presets are never modified.",
             {{"scope", settings_scope}, {"object", object_index}, {"keys", setting_keys}}, {"scope"}),
        tool("settings_set", "Set project or object process settings. Values are text in Bambu Studio's own units, for example sparse_infill_density \"15%\" and layer_height \"0.16\"; booleans may be true/false or \"1\"/\"0\". Changes stay in the open project and are saved by project_save; system presets are never modified.",
             {{"scope", settings_scope}, {"object", object_index}, {"values", setting_values}}, {"scope", "values"}),
        tool("settings_reset", "Reset project or object process settings. Values are text in Bambu Studio's own units, for example sparse_infill_density \"15%\" and layer_height \"0.16\". Reset stays in the open project and is saved by project_save; system presets are never modified.",
             {{"scope", settings_scope}, {"object", object_index}, {"keys", setting_keys}}, {"scope"}),
        tool("plate_slice", "Slice the active plate in Bambu Studio, or reuse its current valid result, then poll plate_statistics."),
        tool("plate_statistics", "Read the active plate slicing status and available estimates."),
        tool("project_save", "Save all plates, models and settings as an editable project at a new absolute .3mf path. The saved file becomes the current project, like Save As, so project_new and project_open work afterwards.", path, {"path"}),
        tool("plate_list", "List every plate with its active flag, name, lock and slice state, and the objects standing on it. Plate, object and instance numbers are 1-based. Read-only, so it is allowed while Bambu Studio is busy."),
        tool("plate_select", "Make the 1-based plate the active plate, like clicking its tab. Returns the fresh plate_list.", {{"plate", object_index}}, {"plate"}),
        tool("plate_add", "Append a new empty plate, like the GUI add-plate button; optional name. Returns the fresh plate_list. The new plate is an editable project change saved by project_save.", {{"name", text}}),
        tool("plate_rename", "Rename the 1-based plate. Returns the fresh plate_list. The rename is an editable project change saved by project_save.", {{"plate", object_index}, {"name", text}}, {"plate", "name"}),
        tool("object_list", "List every project object with its filament slot, override count, parts (1-based volume index, name, type, own filament slot or null, and size), instances (plate, position, rotation, scale) and bounding-box size. Numbers are 1-based. Read-only, so it is allowed while Bambu Studio is busy."),
        tool("object_rename", "Rename the 1-based object. Returns the fresh object_list. The rename is an editable project change saved by project_save.", {{"object", object_index}, {"name", text}}, {"object", "name"}),
        tool("object_delete", "Delete the whole 1-based object, like the GUI delete. Returns the fresh object_list. The deletion is an editable project change saved by project_save.", {{"object", object_index}}, {"object"}),
        tool("object_duplicate", "Duplicate the 1-based object count (1..50) times as separate new objects, not extra instances of the same object. Each copy keeps the source object's geometry, settings and instances and stands on the source object's plate, stepping diagonally like Bambu Studio's own clone logic; a copy that cannot fit on the plate is refused with an error. Returns the fresh object_list. The new objects are editable project changes saved by project_save.", {{"object", object_index}, {"count", object_index}}, {"object", "count"}),
        tool("object_transform", "Transform the 1-based object, or one instance with instance. position_x_mm and position_y_mm are absolute relative to the instance's plate origin; rotate_x_deg, rotate_y_deg and rotate_z_deg are relative; scale_percent is uniform and absolute (1..10000). At least one change is required. Returns the fresh object_list; the edit is an editable project change saved by project_save.",
             {{"object", object_index}, {"instance", object_index}, {"position_x_mm", {{"type", "number"}}}, {"position_y_mm", {{"type", "number"}}},
              {"rotate_x_deg", {{"type", "number"}}}, {"rotate_y_deg", {{"type", "number"}}}, {"rotate_z_deg", {{"type", "number"}}}, {"scale_percent", {{"type", "number"}}}},
             {"object"}),
        tool("object_move_to_plate", "Move every instance of the 1-based object onto the 1-based plate, keeping each instance's position relative to the plate origin. Returns the fresh object_list. The move is an editable project change saved by project_save.", {{"object", object_index}, {"plate", object_index}}, {"object", "plate"}),
        tool("object_set_filament", "Set the 1-based object's filament (extruder option) to slot (1..number of project filament slots), like the GUI Change filament action. Returns the fresh object_list. The change is an editable project change saved by project_save.", {{"object", object_index}, {"slot", object_index}}, {"object", "slot"}),
        tool("part_set_filament", "Set the 1-based part's filament (the volume's own extruder option) to slot (1..number of project filament slots). Only model_part and modifier volumes can be assigned; other volume types are refused. Mirrors the GUI volume filament change and returns the fresh object_list.", {{"object", object_index}, {"part", object_index}, {"slot", object_index}}, {"object", "part", "slot"}),
        tool("object_split_to_parts", "Split the 1-based object's single connected model-part mesh into separate parts, like the GUI Split to parts action. Refuses objects that already have more than one model part or whose mesh has only one body. No modal dialog is shown. Returns the fresh object_list.", {{"object", object_index}}, {"object"}),
        tool("object_arrange", "Arrange the given plate in place (default: active plate); select plate first when plate is given. all_plates=true runs Arrange All, which may move objects between plates and remove plates left empty, so do not use it on a multi-plate layout that must be kept. Runs asynchronously: returns {status:'started'} immediately, then poll plate_list until busy is false. Arranged instances are editable project changes saved by project_save.",
             {{"plate", object_index}, {"all_plates", boolean}}),
        tool("object_auto_orient", "Start Bambu Studio's orient job for the 1-based object, or for every object on the active plate when object is omitted. Runs asynchronously: returns {status:'started'} immediately, then poll plate_list until busy is false. Oriented objects are editable project changes saved by project_save.",
             {{"object", object_index}}),
        tool("filament_slot_add", "Append a project filament slot like the GUI add-filament action. Optionally set the new slot to an exact installed filament preset compatible with the active machine; the preset is validated before anything changes. Returns filament_slots. This changes the open project and is saved by project_save; printer commands are out of scope.", {{"preset", text}}),
        tool("filament_slot_remove", "Remove a 1-based project filament slot, optionally merging it into another 1-based slot. Objects and parts using the removed slot are remapped as the GUI does. Refuses the last remaining slot and shows no modal dialog. Returns filament_slots. This changes the open project and is saved by project_save; printer commands are out of scope.", {{"slot", object_index}, {"replace_with", object_index}}, {"slot"}),
        tool("ams_status", "Read-only AMS status from a printer already connected in Bambu Studio's Device tab. Reports cached printer, active machine, printer/preset match, 1-based AMS positions with raw AMS unit IDs, tray labels and filament codes, every external-spool virtual tray in external_spools with its raw vt_id and Device-tab loaded state, and installed presets compatible with the active machine only. When the active machine preset is not for the connected printer, printer_matches_active_machine is false and note explains that matching_presets requires selecting that printer's machine preset first. This tool never connects, selects, binds, refreshes, commands, or sends work to the printer; print submission and printer control remain out of scope. Allowed while Bambu Studio is busy.", {{}})
    });
    return list;
}

void validate_arguments(const json& arguments, const json& schema)
{
    if (!arguments.is_object())
        throw std::runtime_error("arguments must be an object");
    for (const auto& key : schema.at("required"))
        if (!arguments.contains(key.get<std::string>()))
            throw std::runtime_error("Missing argument: " + key.get<std::string>());
    for (auto it = arguments.begin(); it != arguments.end(); ++it) {
        if (!schema.at("properties").contains(it.key()))
            throw std::runtime_error("Unknown argument: " + it.key());
        const auto& property = schema.at("properties").at(it.key());
        const auto& type = property.at("type");
        const auto nonempty_string = [](const json& value) {
            return value.is_string() && !value.get_ref<const std::string&>().empty();
        };
        if (type == "array") {
            if (!it->is_array())
                throw std::runtime_error(it.key() + " must be an array");
            const auto min_items = property.value("minItems", size_t(0));
            if (it->size() < min_items)
                throw std::runtime_error(it.key() + " must contain at least " + std::to_string(min_items) + " items");
            for (const auto& value : *it)
                if (!nonempty_string(value))
                    throw std::runtime_error(it.key() + " must contain only nonempty strings");
        } else if (type == "string") {
            if (!nonempty_string(*it))
                throw std::runtime_error(it.key() + " must be a nonempty string");
            if (property.contains("enum")) {
                std::string allowed_names;
                bool listed = false;
                for (const auto& allowed : property.at("enum")) {
                    if (!allowed.is_string())
                        throw std::runtime_error(it.key() + " has an invalid enum schema");
                    listed = listed || allowed == *it;
                    if (!allowed_names.empty())
                        allowed_names += ", ";
                    allowed_names += allowed.get<std::string>();
                }
                if (!listed)
                    throw std::runtime_error(it.key() + " must be one of: " + allowed_names);
            }
        } else if (type == "boolean") {
            if (!it->is_boolean())
                throw std::runtime_error(it.key() + " must be a boolean");
        } else if (type == "integer") {
            if (!it->is_number_integer())
                throw std::runtime_error(it.key() + " must be an integer");
            const long long value = it->get<long long>();
            if ((it.key() == "object" || it.key() == "plate" || it.key() == "instance" ||
                 it.key() == "count" || it.key() == "slot") && value < 1)
                throw std::runtime_error(it.key() + " must be at least 1");
            // Tools read integer arguments with get<int>(); reject values that do not fit.
            if (value > std::numeric_limits<int>::max())
                throw std::runtime_error(it.key() + " must be at most " + std::to_string(std::numeric_limits<int>::max()));
        } else if (type == "object") {
            if (!it->is_object() || it->empty())
                throw std::runtime_error(it.key() + " must be a nonempty object");
            for (const auto& value : *it)
                if (!value.is_string() && !value.is_number() && !value.is_boolean())
                    throw std::runtime_error(it.key() + " must contain only strings, numbers or booleans");
        } else if (type == "number") {
            if (!it->is_number())
                throw std::runtime_error(it.key() + " must be a number");
        } else {
            throw std::runtime_error(it.key() + " has an unsupported schema type");
        }
    }
}

PostReply error(int status, const json& id, int code, const std::string& message, json data = nullptr)
{
    json detail = {{"code", code}, {"message", message}};
    if (!data.is_null())
        detail["data"] = std::move(data);
    return {status, json{{"jsonrpc", "2.0"}, {"id", id}, {"error", std::move(detail)}}.dump()};
}

}

PostReply handle_post(const PostRequest& request, const std::string& app_version, const ToolCall& call)
{
    const json message = json::parse(request.body, nullptr, false);
    if (message.is_discarded())
        return error(400, nullptr, -32700, "Parse error");
    if (!message.is_object() || !message.contains("jsonrpc") || message.at("jsonrpc") != "2.0" ||
        !message.contains("method") || !message.at("method").is_string())
        return error(400, nullptr, -32600, "Expected one JSON-RPC 2.0 request");
    if (!message.contains("id"))
        return {202, {}};
    const auto& id = message.at("id");
    if (!id.is_string() && !id.is_number_integer())
        return error(400, nullptr, -32600, "id must be a string or an integer");

    const std::string method = message.at("method");
    const json params = message.value("params", json::object());
    if (!params.is_object())
        return error(200, id, -32602, "params must be an object");
    const auto meta = params.value("_meta", json::object());
    constexpr auto version_key = "io.modelcontextprotocol/protocolVersion";
    const bool modern = meta.is_object() && meta.contains(version_key);
    const auto is_legacy = [](const std::string& version) { return version == legacy_version || version == earlier_version; };
    if (modern) {
        if (meta.at(version_key) != modern_version)
            return error(400, id, -32022, "Unsupported MCP protocol version",
                         {{"supported", {modern_version, legacy_version, earlier_version}}});
        if (request.protocol_version != modern_version || request.method_header != method)
            return error(400, id, -32020, "MCP version or method header does not match the request");
    } else if (method != "initialize" && !request.protocol_version.empty() && !is_legacy(request.protocol_version)) {
        return error(400, id, -32600, "Unsupported MCP-Protocol-Version");
    }

    const json server_info = {{"name", "bambu-studio"}, {"title", "Bambu Studio"}, {"version", app_version}};
    json result = json::object();
    if (method == "initialize" && !modern) {
        const json version = params.value("protocolVersion", json(legacy_version));
        if (!version.is_string())
            return error(200, id, -32602, "protocolVersion must be a string");
        result = {{"protocolVersion", is_legacy(version) ? version : json(legacy_version)},
                  {"capabilities", {{"tools", {{"listChanged", false}}}}},
                  {"serverInfo", server_info}, {"instructions", instructions}};
    } else if (method == "server/discover" && modern) {
        result = {{"supportedVersions", {modern_version, legacy_version, earlier_version}},
                  {"capabilities", {{"tools", json::object()}}}, {"instructions", instructions},
                  {"_meta", {{"io.modelcontextprotocol/serverInfo", server_info}}},
                  {"ttlMs", catalog_ttl_ms}, {"cacheScope", "public"}};
    } else if (method == "tools/list") {
        result["tools"] = tools();
        if (modern) {
            result["ttlMs"] = catalog_ttl_ms;
            result["cacheScope"] = "public";
        }
    } else if (method == "tools/call") {
        const json name = params.value("name", json());
        if (!name.is_string())
            return error(200, id, -32602, "name must be a string");
        if (modern && request.name_header != name)
            return error(400, id, -32020, "Mcp-Name must match the tool name");
        const auto& list = tools();
        auto it = list.begin();
        for (; it != list.end() && it->at("name") != name; ++it) {}
        if (it == list.end())
            return error(200, id, -32602, "Unknown tool: " + name.get<std::string>());

        try {
            const auto arguments = params.value("arguments", json::object());
            validate_arguments(arguments, it->at("inputSchema"));
            auto value = call(name.get<std::string>(), arguments);
            result = {{"content", {{{"type", "text"}, {"text", value.dump()}}}}, {"structuredContent", std::move(value)}};
        } catch (const std::exception& e) {
            result = {{"content", {{{"type", "text"}, {"text", e.what()}}}}, {"isError", true}};
        }
    } else if (method != "ping") {
        return error(200, id, -32601, "Method not found: " + method);
    }
    if (modern)
        result["resultType"] = "complete";
    return {200, json{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}}.dump()};
}

}
