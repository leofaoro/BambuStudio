// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include "McpProtocol.hpp"

#include <string>

namespace Slic3r {
class PresetBundle;
namespace GUI {
class GUI_App;
class Plater;

namespace Mcp {

// True for every plate or object tool handled by run_plate_tool().
bool is_plate_object_tool(const std::string& name);

// True for the plate/object tools that only read the open project (plate_list, object_list).
// They stay allowed while Bambu Studio is busy; every other plate/object tool mutates the project.
bool plate_object_tool_is_read_only(const std::string& name);

// True when the project is busy: background slicing is running, the UI job worker is not idle, or a
// plate job (ArrangeJob/OrientJob) is running on Plater::priv::Jobs. Both plate_list's busy flag and
// run_project_tool's mutating-tool refusal use this so they stay in sync.
bool project_busy(Plater& plater);

// Runs one plate or object tool and returns its result. The caller (run_project_tool) has already
// performed the readiness checks and, for mutating tools, the busy check. MCP plate, object and
// instance numbers are 1-based in arguments and results; this layer converts them to Bambu's 0-based
// indices at every API boundary. Throws std::runtime_error with a clear message on bad arguments or
// a refused action.
nlohmann::json run_plate_tool(GUI_App& app, Plater& plater, PresetBundle& bundle,
                              const std::string& name, const nlohmann::json& args);

}
}
}
