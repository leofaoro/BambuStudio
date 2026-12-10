// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from OrcaSlicer contributors’ McpProtocol at e44bb4f5bd7c10ac84a9a674c7877335fe8c2314.
#include "McpProtocol.hpp"

#include <stdexcept>
#include <utility>

namespace Slic3r::GUI::Mcp {
namespace {

using nlohmann::json;

constexpr auto modern_version = "2026-07-28";
constexpr auto legacy_version = "2025-11-25";
constexpr auto earlier_version = "2025-06-18";
constexpr int catalog_ttl_ms = 300000;
constexpr auto instructions = "Prepare editable local projects. Inspect installed presets, then use their exact names. "
                              "Poll plate_statistics after plate_slice. Save to a new absolute .3mf path.";

json tool(const char* name, const char* description, json properties = json::object(), json required = json::array())
{
    return {{"name", name}, {"description", description},
            {"inputSchema", {{"type", "object"}, {"properties", std::move(properties)},
                             {"required", std::move(required)}, {"additionalProperties", false}}}};
}

const json& tools()
{
    const json text = {{"type", "string"}, {"minLength", 1}};
    const json path = {{"path", text}};
    static const json list = json::array({
        tool("project_open", "Open an editable Bambu Studio .3mf by absolute path. Requires a clean current project.", path, {"path"}),
        tool("project_import", "Import a local STL into the active plate by absolute path.", path, {"path"}),
        tool("plate_inspect", "Inspect the active plate and installed H3C presets. Pass an exact H3C machine preset to list its compatible process and filament presets.",
             {{"machine", text}, {"process", text}}),
        tool("presets_select", "Select an exact installed H3C machine/nozzle variant, process, and one filament preset per existing project slot.",
             {{"machine", text}, {"process", text}, {"filaments", {{"type", "array"}, {"items", text}, {"minItems", 1}}}},
             {"machine", "process", "filaments"}),
        tool("plate_slice", "Slice the active plate in Bambu Studio, or reuse its current valid result, then poll plate_statistics."),
        tool("plate_statistics", "Read the active plate slicing status and available estimates."),
        tool("project_save", "Save all plates, models and settings as an editable project at a new absolute .3mf path.", path, {"path"})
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
        const auto nonempty_string = [](const json& value) { return value.is_string() && !value.get_ref<const std::string&>().empty(); };
        const auto& type = schema.at("properties").at(it.key()).at("type");
        if (type == "array") {
            if (!it->is_array() || it->empty())
                throw std::runtime_error(it.key() + " must be a nonempty array");
            for (const auto& value : *it)
                if (!nonempty_string(value))
                    throw std::runtime_error(it.key() + " must contain only nonempty strings");
        } else if (!nonempty_string(*it)) {
            throw std::runtime_error(it.key() + " must be a nonempty string");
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
