#include "agent/mcp_server.h"

#include "core/log.h"

#include <httplib.h>

#include <thread>

using json = nlohmann::json;

namespace kairn {

struct McpServer::Impl {
    httplib::Server server;
    std::thread thread;
};

McpServer::McpServer(std::string instructions) : impl_(std::make_unique<Impl>()), instructions_(std::move(instructions)) {}

McpServer::~McpServer() { stop(); }

void McpServer::addTool(ToolDef tool) { tools_.push_back(std::move(tool)); }

namespace {
json rpcError(const json& id, int code, const std::string& msg) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", msg}}}};
}
json rpcResult(const json& id, json result) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}
bool originAllowed(const httplib::Request& req) {
    if (!req.has_header("Origin")) return true; // non-browser clients
    std::string o = req.get_header_value("Origin");
    return o.rfind("http://localhost", 0) == 0 || o.rfind("http://127.0.0.1", 0) == 0;
}
} // namespace

json McpServer::handle(const json& req) {
    json id = req.value("id", json());
    std::string method = req.value("method", "");
    const json params = req.value("params", json::object());

    if (method == "initialize") {
        static const char* kSupported[] = {"2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};
        std::string requested = params.value("protocolVersion", "");
        std::string version = "2025-06-18";
        for (const char* v : kSupported)
            if (requested == v) version = v;
        return rpcResult(id, {{"protocolVersion", version},
                              {"capabilities", {{"tools", {{"listChanged", false}}}}},
                              {"serverInfo", {{"name", "kairn"}, {"version", KAIRN_VERSION}}},
                              {"instructions", instructions_}});
    }
    if (method == "ping") return rpcResult(id, json::object());
    if (method == "tools/list") {
        json list = json::array();
        for (auto& t : tools_)
            list.push_back({{"name", t.name}, {"description", t.description}, {"inputSchema", t.inputSchema}});
        return rpcResult(id, {{"tools", list}});
    }
    if (method == "tools/call") {
        std::string name = params.value("name", "");
        json args = params.value("arguments", json::object());
        for (auto& t : tools_) {
            if (t.name != name) continue;
            ToolResult r;
            try {
                r = t.handler(args);
            } catch (const std::exception& e) {
                r = {std::string("tool threw: ") + e.what(), true};
            }
            json content = json::array();
            if (!r.imageBase64.empty())
                content.push_back({{"type", "image"}, {"data", r.imageBase64}, {"mimeType", r.imageMime}});
            if (!r.text.empty() || content.empty()) content.push_back({{"type", "text"}, {"text", r.text}});
            return rpcResult(id, {{"content", content}, {"isError", r.isError}});
        }
        return rpcError(id, -32602, "unknown tool: " + name);
    }
    return rpcError(id, -32601, "method not found: " + method);
}

bool McpServer::start(const std::string& host, int port) {
    auto& svr = impl_->server;
    svr.Post("/mcp", [this](const httplib::Request& req, httplib::Response& res) {
        if (!originAllowed(req)) {
            res.status = 403;
            return;
        }
        json body = json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object()) {
            res.set_content(rpcError(nullptr, -32700, "parse error (batches are not supported)").dump(),
                            "application/json");
            return;
        }
        if (!body.contains("id")) { // notification or response: acknowledge
            res.status = 202;
            return;
        }
        res.set_content(handle(body).dump(), "application/json");
    });
    // No server-initiated stream; spec-compliant clients fall back to POST-only.
    svr.Get("/mcp", [](const httplib::Request&, httplib::Response& res) { res.status = 405; });
    svr.Delete("/mcp", [](const httplib::Request&, httplib::Response& res) { res.status = 405; });

    // httplib's default sets SO_REUSEPORT, which lets a second engine listen on the same port and take half the
    // requests. SO_REUSEADDR alone still allows a quick restart but refuses a port another engine is using.
    svr.set_socket_options([](socket_t sock) { httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1); });
    if (!svr.bind_to_port(host, port)) {
        log::error("mcp", "could not bind {}:{}: another engine is using it (hint: --port {} for a second copy). MCP "
                          "disabled.", host, port, port + 1);
        return false;
    }
    port_ = port;
    impl_->thread = std::thread([this] { impl_->server.listen_after_bind(); });
    log::info("mcp", "listening on http://{}:{}/mcp", host, port);
    return true;
}

void McpServer::stop() {
    if (!impl_) return;
    impl_->server.stop();
    if (impl_->thread.joinable()) impl_->thread.join();
}

} // namespace kairn
