#pragma once
// Minimal MCP server over Streamable HTTP (JSON responses, no SSE).
// Binds to 127.0.0.1 only. Tools are registered by engine/agent/tools.cpp.
#include <nlohmann/json.hpp>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace kairn {

struct ToolResult {
    std::string text;
    bool isError = false;
    std::string imageBase64; // optional image content
    std::string imageMime = "image/jpeg";
};

struct ToolDef {
    std::string name;
    std::string description;
    nlohmann::json inputSchema;
    std::function<ToolResult(const nlohmann::json& args)> handler; // runs on an HTTP thread
};

class McpServer {
public:
    explicit McpServer(std::string instructions);
    ~McpServer();
    void addTool(ToolDef tool);
    bool start(const std::string& host, int port); // false if the port can't be bound
    void stop();
    int port() const { return port_; }

private:
    nlohmann::json handle(const nlohmann::json& req);
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string instructions_;
    std::vector<ToolDef> tools_;
    int port_ = 0;
};

} // namespace kairn
