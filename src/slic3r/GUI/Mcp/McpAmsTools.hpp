// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include "McpProtocol.hpp"

namespace Slic3r::GUI {
class GUI_App;

namespace Mcp {

// Returns the AMS state Bambu Studio already holds for the printer selected in its Device tab.
// This tool is strictly read-only: it never connects, selects, binds, refreshes, or commands a printer.
nlohmann::json run_ams_tool(GUI_App& app);

}
}
