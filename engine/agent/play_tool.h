#pragma once
// MCP `play`: run the game with scripted input in fixed steps, return an event log.
#include "agent/mcp_server.h"

#include <nlohmann/json.hpp>

namespace kairn {
class Engine;
ToolResult playTool(Engine& eng, const nlohmann::json& args);
} // namespace kairn
