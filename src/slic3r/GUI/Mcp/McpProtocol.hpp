// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from OrcaSlicer contributors’ McpProtocol at e44bb4f5bd7c10ac84a9a674c7877335fe8c2314.
#pragma once

#include <nlohmann/json.hpp>

#include <functional>
#include <string>

namespace Slic3r::GUI::Mcp {

struct PostRequest
{
    std::string body;
    std::string protocol_version;
    std::string method_header;
    std::string name_header;
};

struct PostReply
{
    int status;
    std::string body;
};

using ToolCall = std::function<nlohmann::json(const std::string&, const nlohmann::json&)>;
PostReply handle_post(const PostRequest& request, const std::string& app_version, const ToolCall& call);

}
