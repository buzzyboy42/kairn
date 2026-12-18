#pragma once
// MCP `query` (find entities) and `edit` (atomic scene-file / live edits with undo).
#include "agent/mcp_server.h"

#include <nlohmann/json.hpp>

namespace kairn {
class Engine;

ToolResult queryTool(Engine& eng, const nlohmann::json& args);
ToolResult editTool(Engine& eng, const nlohmann::json& args);
// The same edit, called directly on the main thread (the editor). Shares the undo/redo history with MCP.
ToolResult applyEdit(Engine& eng, const nlohmann::json& args);
size_t undoDepth();
size_t redoDepth();
} // namespace kairn
