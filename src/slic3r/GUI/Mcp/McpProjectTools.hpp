// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include "McpProtocol.hpp"

namespace Slic3r::GUI {
class GUI_App;

namespace Mcp {
nlohmann::json run_project_tool(GUI_App& app, const std::string& name, const nlohmann::json& args);
}
}
