#pragma once
#include <string>

namespace kairn {
class McpServer;
class Engine;

std::string agentInstructions();                 // MCP server instructions (kept short on purpose)
void registerTools(McpServer& server, Engine& engine);
} // namespace kairn
