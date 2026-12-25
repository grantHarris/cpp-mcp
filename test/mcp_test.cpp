/**
 * @file mcp_test.cpp
 * @brief Tests for MCP 2025-03-26 spec compliance
 *
 * Tests cover: JSON-RPC message format, server lifecycle, Streamable HTTP
 * transport, legacy SSE transport, tools, resources, resource templates,
 * session management, and CORS headers.
 */

#include <gtest/gtest.h>
#include <fstream>
#include <future>
#include "mcp_message.h"
#include "mcp_server.h"
#include "mcp_tool.h"
#include "mcp_sse_client.h"
#include "httplib.h"

using namespace mcp;
using json = nlohmann::ordered_json;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static int next_port() {
    static int port = 9100;
    return port++;
}

// POST a JSON-RPC request to the Streamable HTTP endpoint and return the
// parsed JSON response body.
static json mcp_post_text(httplib::Client& cli, const std::string& path,
                          const std::string& body, const std::string& session_id = "",
                          const httplib::Headers& extra_headers = {}) {
    httplib::Headers headers;
    headers.emplace("Content-Type", "application/json");
    headers.emplace("Accept", "application/json, text/event-stream");
    if (!session_id.empty()) {
        headers.emplace("Mcp-Session-Id", session_id);
    }
    for (const auto& header : extra_headers) {
        headers.emplace(header.first, header.second);
    }
    auto res = cli.Post(path, headers, body, "application/json");
    if (!res) return json{{"_http_error", true}};
    json out;
    out["_status"] = res->status;
    if (!res->body.empty()) {
        try {
            out["_body"] = json::parse(res->body);
        } catch (...) {
            out["_body_raw"] = res->body;
        }
    }
    // Capture Mcp-Session-Id header if present
    if (res->has_header("Mcp-Session-Id")) {
        out["_session_id"] = res->get_header_value("Mcp-Session-Id");
    }
    return out;
}

static json mcp_post(httplib::Client& cli, const std::string& path,
                     const json& body, const std::string& session_id = "",
                     const httplib::Headers& extra_headers = {}) {
    return mcp_post_text(cli, path, body.dump(), session_id, extra_headers);
}

// An array nested `depth` levels deep, as JSON text.
static std::string nested_array(size_t depth) {
    return std::string(depth, '[') + std::string(depth, ']');
}

// Initialize via Streamable HTTP and return {session_id, response_json}
static std::pair<std::string, json> mcp_initialize(httplib::Client& cli,
                                                    const std::string& path = "/mcp",
                                                    const httplib::Headers& extra_headers = {}) {
    json init_req = {
        {"jsonrpc", "2.0"},
        {"id", 1},
        {"method", "initialize"},
        {"params", {
            {"protocolVersion", MCP_VERSION},
            {"clientInfo", {{"name", "TestClient"}, {"version", "1.0.0"}}},
            {"capabilities", json::object()}
        }}
    };
    auto res = mcp_post(cli, path, init_req, "", extra_headers);
    std::string sid = res.value("_session_id", "");
    json body = res.value("_body", json::object());

    // Send initialized notification
    if (!sid.empty()) {
        json notif = {
            {"jsonrpc", "2.0"},
            {"method", "notifications/initialized"}
        };
        mcp_post(cli, path, notif, sid, extra_headers);
    }
    return {sid, body};
}

// ===========================================================================
// Message Format Tests (pure unit tests, no server needed)
// ===========================================================================

TEST(MessageFormat, RequestRoundTrip) {
    auto req = request::create("test/method", {{"key", "value"}});
    json j = req.to_json();

    EXPECT_EQ(j["jsonrpc"], "2.0");
    EXPECT_TRUE(j.contains("id"));
    EXPECT_EQ(j["method"], "test/method");
    EXPECT_EQ(j["params"]["key"], "value");
}

TEST(MessageFormat, NotificationOmitsId) {
    auto notif = request::create_notification("initialized");
    json j = notif.to_json();

    EXPECT_FALSE(j.contains("id"));
    EXPECT_TRUE(notif.is_notification());
    EXPECT_EQ(j["method"], "notifications/initialized");
}

TEST(MessageFormat, SuccessResponse) {
    auto res = response::create_success(42, {{"ok", true}});
    json j = res.to_json();

    EXPECT_EQ(j["id"], 42);
    EXPECT_TRUE(j.contains("result"));
    EXPECT_FALSE(j.contains("error"));
}

TEST(MessageFormat, ErrorResponse) {
    auto res = response::create_error(1, error_code::invalid_params,
                                       "bad params", {{"field", "x"}});
    json j = res.to_json();

    EXPECT_EQ(j["error"]["code"], static_cast<int>(error_code::invalid_params));
    EXPECT_EQ(j["error"]["message"], "bad params");
    EXPECT_EQ(j["error"]["data"]["field"], "x");
    EXPECT_FALSE(j.contains("result"));
}

// Spec: notifications MUST NOT include id — from_json must handle absent id
TEST(MessageFormat, FromJsonNotificationWithoutId) {
    json j = {{"jsonrpc", "2.0"}, {"method", "notifications/progress"},
              {"params", {{"token", "abc"}}}};
    auto req = request::from_json(j);
    EXPECT_TRUE(req.is_notification());
    EXPECT_EQ(req.method, "notifications/progress");
}

// from_json with null id should also produce a notification
TEST(MessageFormat, FromJsonNotificationWithNullId) {
    json j = {{"jsonrpc", "2.0"}, {"id", nullptr}, {"method", "notifications/test"}};
    auto req = request::from_json(j);
    EXPECT_TRUE(req.is_notification());
}

// from_json with minimal JSON (missing optional fields)
TEST(MessageFormat, FromJsonMinimal) {
    json j = {{"method", "ping"}};
    auto req = request::from_json(j);
    EXPECT_EQ(req.method, "ping");
    EXPECT_EQ(req.jsonrpc, "2.0");
    EXPECT_TRUE(req.params.empty());
}

// response::from_json with only result (no error key)
TEST(MessageFormat, ResponseFromJsonNoError) {
    json j = {{"jsonrpc", "2.0"}, {"id", 1}, {"result", {{"ok", true}}}};
    auto res = response::from_json(j);
    EXPECT_FALSE(res.is_error());
    EXPECT_EQ(res.result["ok"], true);
}

// response::from_json with only error (no result key)
TEST(MessageFormat, ResponseFromJsonNoResult) {
    json j = {{"jsonrpc", "2.0"}, {"id", 1},
              {"error", {{"code", -32600}, {"message", "Invalid Request"}}}};
    auto res = response::from_json(j);
    EXPECT_TRUE(res.is_error());
    EXPECT_TRUE(res.result.empty());
}

// ===========================================================================
// Tool Builder Tests
// ===========================================================================

TEST(ProtocolVersion, ConstantsExposed) {
    EXPECT_STREQ(mcp::LATEST_MCP_VERSION, "2025-11-25");
    EXPECT_TRUE(mcp::is_supported_version("2025-11-25"));
    EXPECT_TRUE(mcp::is_supported_version("2025-06-18"));
    EXPECT_TRUE(mcp::is_supported_version("2025-03-26"));
    EXPECT_FALSE(mcp::is_supported_version("2024-11-05"));
    EXPECT_FALSE(mcp::is_supported_version(""));
}

TEST(ToolBuilder, BasicTool) {
    auto t = tool_builder("echo")
        .with_description("Echoes input back")
        .with_string_param("text", "Text to echo")
        .build();

    EXPECT_EQ(t.name, "echo");
    EXPECT_EQ(t.description, "Echoes input back");
    json schema = t.parameters_schema;
    EXPECT_EQ(schema["type"], "object");
    EXPECT_TRUE(schema["properties"].contains("text"));
    EXPECT_EQ(schema["required"][0], "text");
}

TEST(ToolBuilder, OptionalParam) {
    auto t = tool_builder("search")
        .with_description("Search")
        .with_string_param("query", "Search query", true)
        .with_number_param("limit", "Max results", false)
        .build();

    json required = t.parameters_schema["required"];
    EXPECT_EQ(required.size(), 1);
    EXPECT_EQ(required[0], "query");
}

TEST(ThreadPool, ZeroThreadsFallsBackToOneWorker) {
    thread_pool pool(0);
    auto result = pool.enqueue([] { return 42; });
    ASSERT_EQ(result.wait_for(std::chrono::seconds(1)), std::future_status::ready);
    EXPECT_EQ(result.get(), 42);
}

// server::stop() frees session state once wait_idle() returns, so a task's
// captures must already be destroyed by then.
TEST(ThreadPool, WaitIdleWaitsForTaskCapturesToBeDestroyed) {
    thread_pool pool(1);
    std::atomic<bool> destroyed{false};
    std::promise<void> release;
    auto released = release.get_future().share();
    std::shared_ptr<int> capture(new int(0), [&destroyed](int* p) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        delete p;
        destroyed = true;
    });
    pool.enqueue([capture, released] { released.wait(); });
    capture.reset(); // The worker now owns the last reference.
    release.set_value();
    pool.wait_idle();
    EXPECT_TRUE(destroyed);
}

// ===========================================================================
// Server fixture — starts a server with Streamable HTTP on a unique port
// ===========================================================================

class ServerTest : public ::testing::Test {
protected:
    void SetUp() override {
        port_ = next_port();
        server::configuration conf;
        conf.host = "127.0.0.1";
        conf.port = port_;
        conf.name = "TestServer";
        conf.version = "1.0.0";

        srv_ = std::make_unique<server>(conf);

        json caps = {
            {"tools", {{"listChanged", true}}},
            {"resources", {{"subscribe", true}}}
        };
        srv_->set_capabilities(caps);

        // Register a simple echo tool
        auto echo = tool_builder("echo")
            .with_description("Echo")
            .with_string_param("text", "text")
            .build();
        srv_->register_tool(echo, [](const json& args, const std::string&) -> json {
            return json::array({{{"type", "text"}, {"text", args.value("text", "")}}});
        });

        // Register a resource
        auto res = std::make_shared<text_resource>("test://hello", "hello",
                                                    "text/plain", "A test resource");
        res->set_text("Hello, world!");
        srv_->register_resource("test://hello", res);

        // Register a resource template
        srv_->register_resource_template(
            "test://items/{id}", "item", "application/json", "Item by ID",
            [](const std::string& uri, const std::map<std::string, std::string>& params,
               const std::string&) -> json {
                return {{"uri", uri}, {"mimeType", "application/json"},
                        {"text", "{\"id\":\"" + params.at("id") + "\"}"}};
            });

        // Register a prompt
        prompt greet_prompt;
        greet_prompt.name = "greet";
        greet_prompt.description = "Generate a greeting";
        greet_prompt.arguments = {{"name", "Name to greet", true}};
        srv_->register_prompt(greet_prompt, [](const json& args, const std::string&) -> json {
            std::string name = args.value("name", "world");
            return {
                {"description", "A greeting"},
                {"messages", json::array({
                    {{"role", "user"}, {"content", {{"type", "text"}, {"text", "Say hello to " + name}}}}
                })}
            };
        });

        srv_->start(false);
        // Give the server a moment to bind
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        cli_ = std::make_unique<httplib::Client>("127.0.0.1", port_);
        cli_->set_connection_timeout(2);
        cli_->set_read_timeout(5);
    }

    void TearDown() override {
        cli_.reset();
        if (srv_) srv_->stop();
        srv_.reset();
    }

    int port_;
    std::unique_ptr<server> srv_;
    std::unique_ptr<httplib::Client> cli_;
};

// ===========================================================================
// Streamable HTTP Transport Tests
// ===========================================================================

TEST_F(ServerTest, InitializeReturnsSessionId) {
    auto [sid, body] = mcp_initialize(*cli_);
    EXPECT_FALSE(sid.empty());
    EXPECT_EQ(body["result"]["protocolVersion"], MCP_VERSION);
    EXPECT_EQ(body["result"]["serverInfo"]["name"], "TestServer");
}

TEST_F(ServerTest, InitializeUnsupportedVersionFallsBackToLatest) {
    json req = {
        {"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
        {"params", {
            {"protocolVersion", "1999-01-01"},
            {"clientInfo", {{"name", "OldClient"}, {"version", "0.1"}}},
            {"capabilities", json::object()}
        }}
    };
    auto res = mcp_post(*cli_, "/mcp", req);
    // Unknown version → server falls back to its latest supported.
    EXPECT_EQ(res["_body"]["result"]["protocolVersion"], LATEST_MCP_VERSION);
}

TEST_F(ServerTest, InitializeNegotiatesClientRequestedVersion) {
    // 2025-06-18 is in our supported set; server should echo it back.
    json req = {
        {"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
        {"params", {
            {"protocolVersion", "2025-06-18"},
            {"clientInfo", {{"name", "Mid"}, {"version", "1.0"}}},
            {"capabilities", json::object()}
        }}
    };
    auto res = mcp_post(*cli_, "/mcp", req);
    EXPECT_EQ(res["_body"]["result"]["protocolVersion"], "2025-06-18");
}

TEST_F(ServerTest, InitializeStoresNegotiatedVersionPerSession) {
    json req = {
        {"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
        {"params", {
            {"protocolVersion", "2025-03-26"},
            {"clientInfo", {{"name", "Old"}, {"version", "1.0"}}},
            {"capabilities", json::object()}
        }}
    };
    auto res = mcp_post(*cli_, "/mcp", req);
    std::string sid = res.value("_session_id", "");
    ASSERT_FALSE(sid.empty());
    EXPECT_EQ(srv_->session_protocol_version(sid), "2025-03-26");
}

TEST_F(ServerTest, PingAfterInitialize) {
    auto [sid, _] = mcp_initialize(*cli_);
    json ping = {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "ping"}};
    auto res = mcp_post(*cli_, "/mcp", ping, sid);
    EXPECT_EQ(res["_status"], 200);
    EXPECT_EQ(res["_body"]["result"], json::object());
}

TEST_F(ServerTest, RejectMissingSessionId) {
    // Non-initialize request without Mcp-Session-Id should get 400
    json req = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "ping"}};
    auto res = mcp_post(*cli_, "/mcp", req);
    EXPECT_EQ(res["_status"], 400);
}

TEST_F(ServerTest, RejectInvalidSessionId) {
    json req = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "ping"}};
    auto res = mcp_post(*cli_, "/mcp", req, "nonexistent-session");
    EXPECT_EQ(res["_status"], 404);
}

TEST_F(ServerTest, RejectReInitialize) {
    auto [sid, _] = mcp_initialize(*cli_);
    // Try to initialize again on the same session
    json init_req = {
        {"jsonrpc", "2.0"}, {"id", 99}, {"method", "initialize"},
        {"params", {
            {"protocolVersion", MCP_VERSION},
            {"clientInfo", {{"name", "Dup"}, {"version", "1.0"}}},
            {"capabilities", json::object()}
        }}
    };
    auto res = mcp_post(*cli_, "/mcp", init_req, sid);
    EXPECT_EQ(res["_status"], 400);
}

TEST_F(ServerTest, DeleteSession) {
    auto [sid, _] = mcp_initialize(*cli_);
    ASSERT_FALSE(sid.empty());

    httplib::Headers headers;
    headers.emplace("Mcp-Session-Id", sid);
    auto res = cli_->Delete("/mcp", headers);
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 200);

    // Subsequent request should fail with 404
    json req = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "ping"}};
    auto res2 = mcp_post(*cli_, "/mcp", req, sid);
    EXPECT_EQ(res2["_status"], 404);
}

TEST_F(ServerTest, NotificationReturns202) {
    auto [sid, _] = mcp_initialize(*cli_);
    json notif = {{"jsonrpc", "2.0"}, {"method", "notifications/test"}};
    auto res = mcp_post(*cli_, "/mcp", notif, sid);
    EXPECT_EQ(res["_status"], 202);
}

// MCP-Protocol-Version header (spec 2025-06-18). Server must emit it on
// every response and validate it on post-init Streamable HTTP requests.
TEST_F(ServerTest, InitializeResponseSendsProtocolVersionHeader) {
    json init_req = {
        {"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
        {"params", {
            {"protocolVersion", "2025-03-26"},
            {"clientInfo", {{"name", "T"}, {"version", "1"}}},
            {"capabilities", json::object()}
        }}
    };
    httplib::Headers h = {
        {"Content-Type", "application/json"},
        {"Accept", "application/json, text/event-stream"}
    };
    auto res = cli_->Post("/mcp", h, init_req.dump(), "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 200);
    EXPECT_EQ(res->get_header_value_count("MCP-Protocol-Version"), 1u);
    EXPECT_EQ(res->get_header_value("MCP-Protocol-Version"), "2025-03-26");
}

TEST_F(ServerTest, RejectsMismatchedProtocolVersionHeader) {
    auto [sid, _] = mcp_initialize(*cli_);  // negotiates LATEST_MCP_VERSION
    httplib::Headers h = {
        {"Content-Type", "application/json"},
        {"Accept", "application/json, text/event-stream"},
        {"Mcp-Session-Id", sid},
        {"MCP-Protocol-Version", "2025-03-26"}  // mismatch
    };
    json ping = {{"jsonrpc", "2.0"}, {"id", 99}, {"method", "ping"}};
    auto res = cli_->Post("/mcp", h, ping.dump(), "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400);
}

TEST_F(ServerTest, RejectsUnknownProtocolVersionHeader) {
    auto [sid, _] = mcp_initialize(*cli_);
    httplib::Headers h = {
        {"Content-Type", "application/json"},
        {"Accept", "application/json, text/event-stream"},
        {"Mcp-Session-Id", sid},
        {"MCP-Protocol-Version", "1999-01-01"}
    };
    json ping = {{"jsonrpc", "2.0"}, {"id", 99}, {"method", "ping"}};
    auto res = cli_->Post("/mcp", h, ping.dump(), "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400);
}

TEST_F(ServerTest, AcceptsMissingProtocolVersionHeader) {
    // Spec compat: missing header implies 2025-03-26. We allow it through.
    auto [sid, _] = mcp_initialize(*cli_);
    json ping = {{"jsonrpc", "2.0"}, {"id", 99}, {"method", "ping"}};
    auto res = mcp_post(*cli_, "/mcp", ping, sid);  // helper omits the header
    EXPECT_EQ(res["_status"], 200);
}

// Opens an SSE stream and returns its status and every Content-Type value, then cancels:
// the stream never ends on its own.
static std::pair<int, std::vector<std::string>> sse_content_types(
    httplib::Client& cli, const std::string& path, const httplib::Headers& headers = {}) {
    int status = 0;
    std::vector<std::string> types;
    cli.Get(path, headers,
            [&](const httplib::Response& r) {
                status = r.status;
                auto range = r.headers.equal_range("Content-Type");
                for (auto it = range.first; it != range.second; ++it) {
                    types.push_back(it->second);
                }
                return false;
            },
            [](const char*, size_t) { return false; });
    return {status, types};
}

// A repeated Content-Type reads as "text/event-stream, text/event-stream", which strict
// clients (the MCP Python SDK 2.x) refuse.
TEST_F(ServerTest, LegacySseStreamSendsOneContentType) {
    auto [status, types] = sse_content_types(*cli_, "/sse");
    EXPECT_EQ(status, 200);
    EXPECT_EQ(types, std::vector<std::string>{"text/event-stream"});
}

TEST_F(ServerTest, StreamableHttpGetStreamSendsOneContentType) {
    auto [sid, _] = mcp_initialize(*cli_);
    ASSERT_FALSE(sid.empty());
    auto [status, types] = sse_content_types(
        *cli_, "/mcp", {{"Mcp-Session-Id", sid}, {"Accept", "text/event-stream"}});
    EXPECT_EQ(status, 200);
    EXPECT_EQ(types, std::vector<std::string>{"text/event-stream"});
}

// Origin allowlist with HTTP 403 (spec 2025-11-25).
namespace {
struct OriginServer {
    std::unique_ptr<server> srv;
    std::unique_ptr<httplib::Client> cli;
    int port;

    explicit OriginServer(std::vector<std::string> allowlist) {
        port = next_port();
        server::configuration conf;
        conf.host = "127.0.0.1";
        conf.port = port;
        conf.allowed_origins = std::move(allowlist);
        srv = std::make_unique<server>(conf);
        srv->start(false);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        cli = std::make_unique<httplib::Client>("127.0.0.1", port);
        cli->set_connection_timeout(2);
        cli->set_read_timeout(5);
    }
    ~OriginServer() {
        cli.reset();
        if (srv) srv->stop();
    }
};

httplib::Result post_init_with_origin(httplib::Client& c, const std::string& origin) {
    json init = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
                 {"params", {{"protocolVersion", LATEST_MCP_VERSION},
                             {"clientInfo", {{"name", "t"}, {"version", "0"}}},
                             {"capabilities", json::object()}}}};
    httplib::Headers h = {
        {"Content-Type", "application/json"},
        {"Accept", "application/json, text/event-stream"},
        {"Origin", origin}
    };
    return c.Post("/mcp", h, init.dump(), "application/json");
}
}  // namespace

TEST(OriginAllowlist, RejectsDisallowedOrigin) {
    OriginServer s({"http://localhost:3000"});
    auto resp = post_init_with_origin(*s.cli, "http://evil.example.com");
    ASSERT_TRUE(resp);
    EXPECT_EQ(resp->status, 403);
}

TEST(OriginAllowlist, AllowsListedOrigin) {
    OriginServer s({"http://localhost:3000"});
    auto resp = post_init_with_origin(*s.cli, "http://localhost:3000");
    ASSERT_TRUE(resp);
    EXPECT_EQ(resp->status, 200);
    EXPECT_EQ(resp->get_header_value("Access-Control-Allow-Origin"),
              "http://localhost:3000");
    EXPECT_EQ(resp->get_header_value("Vary"), "Origin");
}

TEST(OriginAllowlist, EmptyAllowlistAllowsAllOrigins) {
    OriginServer s({});
    auto resp = post_init_with_origin(*s.cli, "http://anywhere.example.com");
    ASSERT_TRUE(resp);
    EXPECT_EQ(resp->status, 200);
    EXPECT_EQ(resp->get_header_value("Access-Control-Allow-Origin"), "*");
}

TEST(OriginAllowlist, MissingOriginIsAllowed) {
    OriginServer s({"http://localhost:3000"});
    json init = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
                 {"params", {{"protocolVersion", LATEST_MCP_VERSION},
                             {"clientInfo", {{"name", "t"}, {"version", "0"}}},
                             {"capabilities", json::object()}}}};
    httplib::Headers h = {
        {"Content-Type", "application/json"},
        {"Accept", "application/json, text/event-stream"}
    };
    auto resp = s.cli->Post("/mcp", h, init.dump(), "application/json");
    ASSERT_TRUE(resp);
    EXPECT_EQ(resp->status, 200);
}

TEST(OriginAllowlist, RejectsDisallowedPreflightOrigin) {
    OriginServer s({"http://localhost:3000"});
    httplib::Headers h = {
        {"Origin", "http://evil.example.com"},
        {"Access-Control-Request-Method", "POST"},
        {"Access-Control-Request-Headers", "Authorization, Content-Type"}
    };
    auto resp = s.cli->Options("/mcp", h);
    ASSERT_TRUE(resp);
    EXPECT_EQ(resp->status, 403);
    EXPECT_FALSE(resp->has_header("Access-Control-Allow-Origin"));
}

TEST(OriginAllowlist, AllowsListedPreflightOrigin) {
    OriginServer s({"http://localhost:3000"});
    httplib::Headers h = {
        {"Origin", "http://localhost:3000"},
        {"Access-Control-Request-Method", "POST"},
        {"Access-Control-Request-Headers", "Authorization, Content-Type"}
    };
    auto resp = s.cli->Options("/mcp", h);
    ASSERT_TRUE(resp);
    EXPECT_EQ(resp->status, 204);
    EXPECT_EQ(resp->get_header_value("Access-Control-Allow-Origin"),
              "http://localhost:3000");
    EXPECT_NE(resp->get_header_value("Access-Control-Allow-Headers").find("Authorization"),
              std::string::npos);
}

namespace {
struct AuthServer {
    std::unique_ptr<server> srv;
    std::unique_ptr<httplib::Client> cli;
    int port;

    explicit AuthServer(auth_handler handler,
                        std::vector<std::string> allowed_origins = {},
                        std::string resource_metadata_url = {}) {
        port = next_port();
        server::configuration conf;
        conf.host = "127.0.0.1";
        conf.port = port;
        conf.name = "AuthServer";
        conf.allowed_origins = std::move(allowed_origins);
        conf.auth_resource_metadata_url = std::move(resource_metadata_url);
        srv = std::make_unique<server>(conf);
        srv->set_auth_handler(std::move(handler));
        srv->start(false);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        cli = std::make_unique<httplib::Client>("127.0.0.1", port);
        cli->set_connection_timeout(2);
        cli->set_read_timeout(5);
    }

    ~AuthServer() {
        cli.reset();
        if (srv) srv->stop();
    }
};
}  // namespace

TEST(Authentication, InitializeRequiresBearerToken) {
    AuthServer s([](const std::string& token, const std::string&) {
        return token == "good";
    });
    json init = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
                 {"params", {{"protocolVersion", LATEST_MCP_VERSION},
                             {"clientInfo", {{"name", "t"}, {"version", "0"}}},
                             {"capabilities", json::object()}}}};
    httplib::Headers h = {
        {"Content-Type", "application/json"},
        {"Accept", "application/json, text/event-stream"}
    };
    auto resp = s.cli->Post("/mcp", h, init.dump(), "application/json");
    ASSERT_TRUE(resp);
    EXPECT_EQ(resp->status, 401);
    EXPECT_EQ(resp->get_header_value("WWW-Authenticate"), "Bearer");
}

TEST(Authentication, ValidBearerTokenAuthorizesSessionRequests) {
    AuthServer s([](const std::string& token, const std::string&) {
        return token == "good";
    });
    httplib::Headers auth = {{"Authorization", "Bearer good"}};
    auto [sid, body] = mcp_initialize(*s.cli, "/mcp", auth);
    ASSERT_FALSE(sid.empty());
    EXPECT_EQ(body["result"]["serverInfo"]["name"], "AuthServer");

    json ping = {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "ping"}};
    auto no_auth = mcp_post(*s.cli, "/mcp", ping, sid);
    EXPECT_EQ(no_auth["_status"], 401);

    auto bad_auth = mcp_post(*s.cli, "/mcp", ping, sid,
                             {{"Authorization", "Bearer bad"}});
    EXPECT_EQ(bad_auth["_status"], 401);

    auto ok = mcp_post(*s.cli, "/mcp", ping, sid, auth);
    EXPECT_EQ(ok["_status"], 200);
    EXPECT_EQ(ok["_body"]["result"], json::object());
}

TEST(Authentication, RefreshedBearerTokenAuthorizesExistingSession) {
    AuthServer s([](const std::string& token, const std::string&) {
        return token == "good" || token == "other";
    });
    auto [sid, _] = mcp_initialize(*s.cli, "/mcp",
                                   {{"Authorization", "Bearer good"}});
    ASSERT_FALSE(sid.empty());

    json ping = {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "ping"}};
    auto switched = mcp_post(*s.cli, "/mcp", ping, sid,
                             {{"Authorization", "Bearer other"}});
    EXPECT_EQ(switched["_status"], 200);

    auto original = mcp_post(*s.cli, "/mcp", ping, sid,
                             {{"Authorization", "Bearer good"}});
    EXPECT_EQ(original["_status"], 200);
}

TEST(Authentication, LegacyFailureIncludesCorsHeaders) {
    AuthServer s([](const std::string& token, const std::string&) {
        return token == "good";
    }, {"https://app.example.com"});

    httplib::Headers headers = {
        {"Origin", "https://app.example.com"},
        {"Content-Type", "application/json"}
    };
    auto response = s.cli->Post("/message?session_id=missing", headers, "{}",
                                "application/json");
    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 401);
    EXPECT_EQ(response->get_header_value("Access-Control-Allow-Origin"),
              "https://app.example.com");
    EXPECT_EQ(response->get_header_value("WWW-Authenticate"), "Bearer");
}

TEST(Authentication, DetailedHandlerReturnsScopeChallenge) {
    int port = next_port();
    server::configuration conf;
    conf.host = "127.0.0.1";
    conf.port = port;
    conf.auth_resource_metadata_url =
        "https://mcp.example.com/.well-known/oauth-protected-resource";
    server srv(conf);
    srv.set_detailed_auth_handler([](const std::string&, const std::string&) {
        return auth_result::insufficient_scope("files:read");
    });
    srv.start(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    httplib::Client cli("127.0.0.1", port);
    json init = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
                 {"params", {{"protocolVersion", LATEST_MCP_VERSION},
                             {"clientInfo", {{"name", "t"}, {"version", "0"}}},
                             {"capabilities", json::object()}}}};
    httplib::Headers headers = {{"Authorization", "Bearer narrow"}};
    auto response = cli.Post("/mcp", headers, init.dump(), "application/json");
    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 403);
    const auto challenge = response->get_header_value("WWW-Authenticate");
    EXPECT_EQ(0u, challenge.find("Bearer error=\"insufficient_scope\", scope=\"files:read\", "
                                 "resource_metadata=\"https://mcp.example.com/")) << challenge;
    EXPECT_NE(std::string::npos,
              response->get_header_value("Access-Control-Expose-Headers").find("WWW-Authenticate"));

    srv.stop();
}

// start(false) must report the bind outcome, not just that a thread was
// spawned. Before this, listen() ran bind and accept-loop together on the
// worker, so start() returned true for a server that never bound and the host
// was left to infer failure -- by polling is_running(), or by probing the port
// with a TCP connect, which does not even identify the owner where
// SO_REUSEPORT is in play. The bind is forced to fail with an address this
// machine does not own (RFC 5737 TEST-NET-1).
TEST(ServerLifecycle, StartReportsBindFailureSynchronously) {
    server::configuration conf;
    conf.host = "192.0.2.1";  // TEST-NET-1: guaranteed not a local address
    conf.port = next_port();
    conf.name = "CannotBind";
    conf.version = "1.0.0";

    server losing(conf);
    EXPECT_FALSE(losing.start(false)) << "start() must return the bind failure";
    EXPECT_FALSE(losing.is_running());
}

// A successful start still reports true, and the server is actually reachable
// by the time start() returns -- the point of binding on the calling thread.
TEST(ServerLifecycle, StartReportsSuccessOnlyOnceBound) {
    server::configuration conf;
    conf.host = "127.0.0.1";
    conf.port = next_port();
    conf.name = "Binds";
    conf.version = "1.0.0";

    server winner(conf);
    ASSERT_TRUE(winner.start(false));
    EXPECT_TRUE(winner.is_running());

    // No sleep, no polling: if start() only returns after the bind, the port
    // is already accepting.
    httplib::Client cli("127.0.0.1", conf.port);
    cli.set_connection_timeout(2);
    auto res = cli.Get("/");
    EXPECT_TRUE(res) << "port should be accepting the moment start() returns";

    winner.stop();
}

// Destroying a server whose listen() failed used to abort the host process.
// The listener thread clears running_ when the bind fails, stop() returned
// early on exactly that flag, and so server_thread_ -- a unique_ptr<std::thread>
// that is still joinable even after the thread has finished -- was destroyed
// unjoined, which calls std::terminate. A host has no way to defend against it:
// the crash happens inside the destructor of a server it was told had failed.
// A port another live server holds must be refused. httplib's default socket
// options set SO_REUSEPORT wherever the platform defines it, which silently
// permits a second bind and has the kernel load-balance connections between
// the two -- so both servers report success and each serves an arbitrary half
// of the traffic. For a control interface that is worse than failing outright:
// it works when tested and drops requests in production, and no amount of
// checking the bind result downstream can detect it.
TEST(ServerLifecycle, SecondServerCannotStealAPortInUse) {
    const int port = next_port();

    server::configuration held;
    held.host = "127.0.0.1";
    held.port = port;
    held.name = "Holder";
    held.version = "1.0.0";

    server holder(held);
    ASSERT_TRUE(holder.start(false)) << "the first server must get the port";

    server::configuration contender = held;
    contender.name = "Contender";

    server second(contender);
    EXPECT_FALSE(second.start(false)) << "a port already served must not be shared";
    EXPECT_FALSE(second.is_running());

    holder.stop();
}

// The property SO_REUSEADDR is actually kept for: a port left in TIME_WAIT by a
// previous run rebinds immediately, so a restart does not have to wait.
TEST(ServerLifecycle, PortIsReusableAfterTheHolderStops) {
    const int port = next_port();

    server::configuration conf;
    conf.host = "127.0.0.1";
    conf.port = port;
    conf.name = "Restarts";
    conf.version = "1.0.0";

    {
        server first(conf);
        ASSERT_TRUE(first.start(false));
        first.stop();
    }

    server second(conf);
    EXPECT_TRUE(second.start(false)) << "a released port must rebind without waiting";
    second.stop();
}

TEST(ServerLifecycle, DestroyingAServerThatFailedToBindDoesNotTerminate) {
    server::configuration conf;
    conf.host = "192.0.2.1";
    conf.port = next_port();
    conf.name = "CannotBind";
    conf.version = "1.0.0";

    {
        auto losing = std::make_unique<server>(conf);
        losing->start(false);
        ASSERT_FALSE(losing->is_running());

        // The assertion is that this scope exits at all: the destructor runs
        // here, and before the fix it aborted the process.
    }

    SUCCEED() << "destroyed a failed server without terminating";
}

TEST(RequestLimits, RejectsOversizedRequestBody) {
    int port = next_port();
    server::configuration conf;
    conf.host = "127.0.0.1";
    conf.port = port;
    conf.max_request_body_size = 64;
    server srv(conf);
    srv.start(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(2);
    cli.set_read_timeout(2);

    std::string body(256, 'x');
    auto resp = cli.Post("/mcp", body, "application/json");
    ASSERT_TRUE(resp);
    EXPECT_EQ(resp->status, 413);

    srv.stop();
}

TEST(SessionTimeout, ActivePostOnlySessionStaysAliveInBlockingMode) {
    int port = next_port();
    server::configuration conf;
    conf.host = "127.0.0.1";
    conf.port = port;
    conf.session_timeout = 1;
    server srv(conf);
    std::thread server_thread([&] { srv.start(true); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(2);
    cli.set_read_timeout(2);
    auto [sid, _] = mcp_initialize(cli);

    int last_status = 0;
    if (sid.empty()) {
        ADD_FAILURE() << "Failed to initialize blocking-mode server";
    } else {
        for (int i = 0; i < 8; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            json ping = {{"jsonrpc", "2.0"}, {"id", i + 2}, {"method", "ping"}};
            auto response = mcp_post(cli, "/mcp", ping, sid);
            last_status = response.value("_status", 0);
            EXPECT_EQ(last_status, 200);
        }
    }

    srv.stop();
    server_thread.join();
    EXPECT_EQ(last_status, 200);
}

// Spec 2025-06-18 removed JSON-RPC batching. Servers MUST reject array bodies.
TEST_F(ServerTest, BatchRejected) {
    auto [sid, _] = mcp_initialize(*cli_);
    json batch = json::array({
        {{"jsonrpc", "2.0"}, {"id", 10}, {"method", "ping"}},
        {{"jsonrpc", "2.0"}, {"id", 11}, {"method", "ping"}}
    });
    auto res = mcp_post(*cli_, "/mcp", batch, sid);
    EXPECT_EQ(res["_status"], 400);
    EXPECT_EQ(res["_body"]["error"]["code"].get<int>(),
              static_cast<int>(error_code::invalid_request));
}

TEST_F(ServerTest, BatchedInitializeRejected) {
    json batch = json::array({
        {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
         {"params", {{"protocolVersion", MCP_VERSION},
                     {"clientInfo", {{"name", "Bad"}, {"version", "1.0"}}},
                     {"capabilities", json::object()}}}},
        {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "ping"}}
    });
    auto res = mcp_post(*cli_, "/mcp", batch);
    EXPECT_EQ(res["_status"], 400);
}

TEST_F(ServerTest, MalformedJsonRpcReturnsProtocolError) {
    auto [sid, _] = mcp_initialize(*cli_);
    json bad = {{"jsonrpc", "2.0"}, {"id", 77}, {"method", 42},
                {"params", json::object()}};
    auto res = mcp_post(*cli_, "/mcp", bad, sid);
    EXPECT_EQ(res["_status"], 400);
    EXPECT_EQ(res["_body"]["id"], 77);
    EXPECT_EQ(res["_body"]["error"]["code"].get<int>(),
              static_cast<int>(error_code::invalid_request));
}

// ===========================================================================
// Tools via Streamable HTTP
// ===========================================================================

TEST_F(ServerTest, ToolsList) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "tools/list"},
                {"params", json::object()}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    auto tools = res["_body"]["result"]["tools"];
    ASSERT_EQ(tools.size(), 1);
    EXPECT_EQ(tools[0]["name"], "echo");
}

TEST_F(ServerTest, ToolsListNoCursorWhenAllFit) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 50}, {"method", "tools/list"},
                {"params", json::object()}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    auto result = res["_body"]["result"];
    EXPECT_TRUE(result.contains("tools"));
    // With only 1 tool (< page size 100), no nextCursor should be present
    EXPECT_FALSE(result.contains("nextCursor"));
}

TEST_F(ServerTest, ToolsListWithCursor) {
    auto [sid, _] = mcp_initialize(*cli_);
    // Request with cursor "0" — should return same as no cursor
    json req = {{"jsonrpc", "2.0"}, {"id", 51}, {"method", "tools/list"},
                {"params", {{"cursor", "0"}}}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    auto tools = res["_body"]["result"]["tools"];
    EXPECT_EQ(tools.size(), 1);
}

TEST_F(ServerTest, ResourcesListNoCursor) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 52}, {"method", "resources/list"},
                {"params", json::object()}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    auto result = res["_body"]["result"];
    EXPECT_TRUE(result.contains("resources"));
    EXPECT_FALSE(result.contains("nextCursor"));
}

TEST_F(ServerTest, TemplatesListNoCursor) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 53}, {"method", "resources/templates/list"},
                {"params", json::object()}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    auto result = res["_body"]["result"];
    EXPECT_TRUE(result.contains("resourceTemplates"));
    EXPECT_FALSE(result.contains("nextCursor"));
}

TEST_F(ServerTest, ToolCall) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 4}, {"method", "tools/call"},
                {"params", {{"name", "echo"}, {"arguments", {{"text", "hello"}}}}}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    auto content = res["_body"]["result"]["content"];
    ASSERT_FALSE(content.empty());
    EXPECT_EQ(content[0]["text"], "hello");
}

// Spec 2025-11-25 (SEP-1303): tools/call validation errors are returned as
// CallToolResult with isError:true, not as JSON-RPC -32602 protocol errors,
// so the model can self-correct on the next attempt.

// A request nested a few thousand levels deep is only a few KB, but nlohmann's
// copy and dump recurse once per level and end a worker thread's stack (a
// release build at about 3,000 levels, ASan at about 100). The server refuses
// it before parsing, with or without a session.

TEST(JsonNesting, CountsObjectsAndArraysButNotBracketsInStrings) {
    EXPECT_FALSE(json_nesting_exceeds(R"({"a":[1,{"b":2}]})", 3));
    EXPECT_TRUE(json_nesting_exceeds(R"({"a":[1,{"b":[2]}]})", 3));
    EXPECT_FALSE(json_nesting_exceeds(R"({"a":"[[[[{{{{"})", 1));
    EXPECT_FALSE(json_nesting_exceeds(R"({"a":"\"[[[[\\"})", 1));
    EXPECT_TRUE(json_nesting_exceeds(R"({"a":"\\",[[]]})", 2));
    EXPECT_FALSE(json_nesting_exceeds(nested_array(64), 64));
    EXPECT_TRUE(json_nesting_exceeds(nested_array(65), 64));
    EXPECT_FALSE(json_nesting_exceeds("]]]]{}", 1));
}

TEST_F(ServerTest, DeeplyNestedInitializeIsRefusedAndTheServerStaysUp) {
    const std::string body =
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":")" +
        std::string(LATEST_MCP_VERSION) +
        R"(","capabilities":{},"clientInfo":{"name":"deep","version":"1"},"x":)" +
        nested_array(3000) + "}}";
    auto res = mcp_post_text(*cli_, "/mcp", body);
    ASSERT_FALSE(res.contains("_http_error")) << "the server ended";
    EXPECT_EQ(res["_status"], 400);
    EXPECT_EQ(res["_body"]["error"]["code"], static_cast<int>(error_code::parse_error));
    auto [sid, init] = mcp_initialize(*cli_);
    EXPECT_FALSE(sid.empty()) << "the server answers the next request";
}

TEST_F(ServerTest, DeeplyNestedToolArgumentsAreRefused) {
    auto [sid, _] = mcp_initialize(*cli_);
    const std::string body =
        R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"echo","arguments":{"text":)" +
        nested_array(3000) + "}}}";
    auto res = mcp_post_text(*cli_, "/mcp", body, sid);
    ASSERT_FALSE(res.contains("_http_error")) << "the server ended";
    EXPECT_EQ(res["_status"], 400);
    json ping = {{"jsonrpc", "2.0"}, {"id", 5}, {"method", "ping"}};
    EXPECT_EQ(mcp_post(*cli_, "/mcp", ping, sid)["_status"], 200);
}

TEST_F(ServerTest, DeeplyNestedArgumentsInAStringAreAToolError) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 4}, {"method", "tools/call"},
                {"params", {{"name", "echo"},
                            {"arguments", R"({"text":)" + nested_array(3000) + "}"}}}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    ASSERT_FALSE(res.contains("_http_error")) << "the server ended";
    ASSERT_EQ(res["_status"], 200);
    EXPECT_EQ(res["_body"]["result"]["isError"], true);
    const std::string text = res["_body"]["result"]["content"][0]["text"];
    EXPECT_NE(text.find("nested deeper than 64 levels"), std::string::npos) << text;
}

TEST_F(ServerTest, DeeplyNestedLegacyMessageIsRefused) {
    auto res = cli_->Post("/message?session_id=missing",
                          R"({"jsonrpc":"2.0","id":1,"method":"ping","params":{"x":)" +
                              nested_array(3000) + "}}",
                          "application/json");
    ASSERT_TRUE(res) << "the server ended";
    EXPECT_EQ(res->status, 400);
    EXPECT_NE(res->body.find("nested deeper than"), std::string::npos) << res->body;
}

TEST_F(ServerTest, NestingWithinTheLimitIsAccepted) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 4}, {"method", "tools/call"},
                {"params", {{"name", "echo"},
                            {"arguments", {{"text", "hello"}}},
                            {"_meta", json::parse(nested_array(50))}}}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    ASSERT_EQ(res["_status"], 200);
    EXPECT_EQ(res["_body"]["result"]["content"][0]["text"], "hello");
}

TEST_F(ServerTest, ToolCallUnknownIsAProtocolError) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 5}, {"method", "tools/call"},
                {"params", {{"name", "nonexistent"}}}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    ASSERT_EQ(res["_status"], 200);
    EXPECT_FALSE(res["_body"].contains("result"));
    EXPECT_EQ(res["_body"]["error"]["code"], -32602);
}

TEST_F(ServerTest, ToolCallMissingNameIsAProtocolError) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 5}, {"method", "tools/call"},
                {"params", json::object()}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    ASSERT_EQ(res["_status"], 200);
    EXPECT_EQ(res["_body"]["error"]["code"], -32602);
}

TEST_F(ServerTest, ToolCallBadJsonStringArgsReturnsToolError) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 5}, {"method", "tools/call"},
                {"params", {{"name", "echo"}, {"arguments", "{not valid json"}}}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    ASSERT_EQ(res["_status"], 200);
    ASSERT_TRUE(res["_body"].contains("result"));
    EXPECT_EQ(res["_body"]["result"]["isError"], true);
}

TEST_F(ServerTest, ToolCallMissingRequiredSchemaParamReturnsToolError) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 5}, {"method", "tools/call"},
                {"params", {{"name", "echo"}, {"arguments", json::object()}}}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    ASSERT_EQ(res["_status"], 200);
    ASSERT_TRUE(res["_body"].contains("result"));
    EXPECT_EQ(res["_body"]["result"]["isError"], true);
    EXPECT_NE(res["_body"]["result"]["content"][0]["text"].get<std::string>().find("text"),
              std::string::npos);
}

TEST_F(ServerTest, ToolCallWrongSchemaTypeReturnsToolError) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 5}, {"method", "tools/call"},
                {"params", {{"name", "echo"}, {"arguments", {{"text", 42}}}}}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    ASSERT_EQ(res["_status"], 200);
    ASSERT_TRUE(res["_body"].contains("result"));
    EXPECT_EQ(res["_body"]["result"]["isError"], true);
    EXPECT_NE(res["_body"]["result"]["content"][0]["text"].get<std::string>().find("string"),
              std::string::npos);
}

TEST_F(ServerTest, ToolCallEnforcesCommonJsonSchemaConstraints) {
    tool constrained;
    constrained.name = "constrained";
    constrained.description = "Constrained input";
    constrained.parameters_schema = {
        {"type", "object"},
        {"properties", {
            {"mode", {{"type", "string"}, {"enum", {"safe", "fast"}}}},
            {"count", {{"type", "integer"}, {"minimum", 1}, {"maximum", 3}}},
            {"code", {{"type", "string"}, {"pattern", "^[A-Z]{2}$"}}}
        }},
        {"required", {"mode", "count", "code"}},
        {"additionalProperties", false}
    };

    std::atomic<int> calls{0};
    srv_->register_tool(constrained,
        [&calls](const json&, const std::string&) -> json {
            ++calls;
            return json::array({{{"type", "text"}, {"text", "ok"}}});
        });

    auto [sid, _] = mcp_initialize(*cli_);
    auto call = [&](const json& arguments, int id) {
        json request = {{"jsonrpc", "2.0"}, {"id", id}, {"method", "tools/call"},
                        {"params", {{"name", "constrained"},
                                    {"arguments", arguments}}}};
        return mcp_post(*cli_, "/mcp", request, sid);
    };

    auto bad_enum = call({{"mode", "admin"}, {"count", 2}, {"code", "AB"}}, 60);
    EXPECT_TRUE(bad_enum["_body"]["result"]["isError"]);

    auto bad_range = call({{"mode", "safe"}, {"count", 9}, {"code", "AB"}}, 61);
    EXPECT_TRUE(bad_range["_body"]["result"]["isError"]);

    auto bad_pattern = call({{"mode", "safe"}, {"count", 2}, {"code", "bad"}}, 62);
    EXPECT_TRUE(bad_pattern["_body"]["result"]["isError"]);

    auto extra = call({{"mode", "safe"}, {"count", 2}, {"code", "AB"},
                       {"unexpected", true}}, 63);
    EXPECT_TRUE(extra["_body"]["result"]["isError"]);
    EXPECT_EQ(calls.load(), 0);

    auto valid = call({{"mode", "safe"}, {"count", 2}, {"code", "AB"}}, 64);
    EXPECT_FALSE(valid["_body"]["result"]["isError"]);
    EXPECT_EQ(calls.load(), 1);
}

TEST_F(ServerTest, NullArgumentsTreatedAsEmptyObject) {
    tool no_args;
    no_args.name = "no_args";
    no_args.description = "Takes no arguments";
    no_args.parameters_schema = {{"type", "object"}};

    std::atomic<int> calls{0};
    srv_->register_tool(no_args,
        [&calls](const json&, const std::string&) -> json {
            ++calls;
            return json::array({{{"type", "text"}, {"text", "ok"}}});
        });

    auto [sid, _] = mcp_initialize(*cli_);

    // "arguments" is optional, so an explicit null means the same as omitting
    // the key. Clients send it that way routinely for no-argument tools - our
    // own sse_client does, since a default constructed json is null - and
    // validating null against {"type":"object"} would reject every such call.
    json explicit_null = {{"jsonrpc", "2.0"}, {"id", 70}, {"method", "tools/call"},
                          {"params", {{"name", "no_args"}, {"arguments", nullptr}}}};
    auto with_null = mcp_post(*cli_, "/mcp", explicit_null, sid);
    EXPECT_FALSE(with_null["_body"]["result"]["isError"]);

    json omitted = {{"jsonrpc", "2.0"}, {"id", 71}, {"method", "tools/call"},
                    {"params", {{"name", "no_args"}}}};
    auto without = mcp_post(*cli_, "/mcp", omitted, sid);
    EXPECT_FALSE(without["_body"]["result"]["isError"]);

    EXPECT_EQ(calls.load(), 2);
}

TEST_F(ServerTest, UnsupportedToolSchemaKeywordFailsClosed) {
    tool referenced;
    referenced.name = "referenced";
    referenced.description = "Unsupported schema";
    referenced.parameters_schema = {
        {"type", "object"},
        {"properties", {{"value", {{"$ref", "#/$defs/value"}}}}},
        {"$defs", {{"value", {{"type", "string"}}}}}
    };

    std::atomic<bool> called{false};
    srv_->register_tool(referenced,
        [&called](const json&, const std::string&) -> json {
            called = true;
            return json::array();
        });

    auto [sid, _] = mcp_initialize(*cli_);
    json request = {{"jsonrpc", "2.0"}, {"id", 65}, {"method", "tools/call"},
                    {"params", {{"name", "referenced"},
                                {"arguments", {{"value", "x"}}}}}};
    auto response = mcp_post(*cli_, "/mcp", request, sid);
    EXPECT_TRUE(response["_body"]["result"]["isError"]);
    EXPECT_NE(response["_body"]["result"]["content"][0]["text"]
                  .get<std::string>().find("unsupported"),
              std::string::npos);
    EXPECT_FALSE(called.load());
}

TEST_F(ServerTest, InternalMcpExceptionDetailsAreSanitized) {
    srv_->register_method("secret/fail",
        [](const json&, const std::string&) -> json {
            throw mcp_exception(error_code::internal_error,
                                "database password is hunter2");
        });

    auto secret_tool = tool_builder("secret_tool").with_description("fails").build();
    srv_->register_tool(secret_tool,
        [](const json&, const std::string&) -> json {
            throw mcp_exception(error_code::internal_error,
                                "private tool implementation detail");
        });

    auto [sid, _] = mcp_initialize(*cli_);
    json method_request = {{"jsonrpc", "2.0"}, {"id", 66},
                           {"method", "secret/fail"}};
    auto method_response = mcp_post(*cli_, "/mcp", method_request, sid);
    EXPECT_EQ(method_response["_body"]["error"]["message"], "Internal error");

    json tool_request = {{"jsonrpc", "2.0"}, {"id", 67}, {"method", "tools/call"},
                         {"params", {{"name", "secret_tool"},
                                     {"arguments", json::object()}}}};
    auto tool_response = mcp_post(*cli_, "/mcp", tool_request, sid);
    EXPECT_EQ(tool_response["_body"]["result"]["content"][0]["text"],
              "Tool execution failed");
}

// ===========================================================================
// Resources via Streamable HTTP
// ===========================================================================

TEST_F(ServerTest, ResourcesList) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 6}, {"method", "resources/list"},
                {"params", json::object()}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    auto resources = res["_body"]["result"]["resources"];
    ASSERT_GE(resources.size(), 1);
    EXPECT_EQ(resources[0]["uri"], "test://hello");
}

TEST_F(ServerTest, ResourceRead) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 7}, {"method", "resources/read"},
                {"params", {{"uri", "test://hello"}}}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    auto contents = res["_body"]["result"]["contents"];
    ASSERT_FALSE(contents.empty());
    EXPECT_EQ(contents[0]["text"], "Hello, world!");
}

TEST_F(ServerTest, ResourceSubscribeAndUnsubscribe) {
    auto [sid, _] = mcp_initialize(*cli_);
    json sub = {{"jsonrpc", "2.0"}, {"id", 20}, {"method", "resources/subscribe"},
                {"params", {{"uri", "test://hello"}}}};
    auto res1 = mcp_post(*cli_, "/mcp", sub, sid);
    EXPECT_EQ(res1["_status"], 200);

    json unsub = {{"jsonrpc", "2.0"}, {"id", 21}, {"method", "resources/unsubscribe"},
                  {"params", {{"uri", "test://hello"}}}};
    auto res2 = mcp_post(*cli_, "/mcp", unsub, sid);
    EXPECT_EQ(res2["_status"], 200);
}

TEST_F(ServerTest, ResourceTemplateRead) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 8}, {"method", "resources/read"},
                {"params", {{"uri", "test://items/42"}}}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    auto contents = res["_body"]["result"]["contents"];
    ASSERT_FALSE(contents.empty());
    EXPECT_EQ(contents[0]["text"], "{\"id\":\"42\"}");
}

TEST_F(ServerTest, ResourceTemplateList) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 9}, {"method", "resources/templates/list"},
                {"params", json::object()}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    auto templates = res["_body"]["result"]["resourceTemplates"];
    ASSERT_GE(templates.size(), 1);
    EXPECT_EQ(templates[0]["uriTemplate"], "test://items/{id}");
}

// ===========================================================================
// Logging Protocol
// ===========================================================================

TEST_F(ServerTest, LoggingSetLevel) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 30}, {"method", "logging/setLevel"},
                {"params", {{"level", "debug"}}}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    EXPECT_EQ(res["_status"], 200);
    EXPECT_EQ(res["_body"]["result"], json::object());
}

TEST_F(ServerTest, BroadcastLog) {
    auto [sid, _] = mcp_initialize(*cli_);
    // Set level to debug so all messages pass
    json req = {{"jsonrpc", "2.0"}, {"id", 31}, {"method", "logging/setLevel"},
                {"params", {{"level", "debug"}}}};
    mcp_post(*cli_, "/mcp", req, sid);

    // broadcast_log shouldn't crash
    EXPECT_NO_THROW(srv_->broadcast_log("info", "test", "Hello from test"));
}

// ===========================================================================
// Prompts via Streamable HTTP
// ===========================================================================

TEST_F(ServerTest, PromptsList) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 40}, {"method", "prompts/list"},
                {"params", json::object()}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    auto prompts = res["_body"]["result"]["prompts"];
    ASSERT_EQ(prompts.size(), 1);
    EXPECT_EQ(prompts[0]["name"], "greet");
    EXPECT_TRUE(prompts[0].contains("arguments"));
}

TEST_F(ServerTest, PromptsGet) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 41}, {"method", "prompts/get"},
                {"params", {{"name", "greet"}, {"arguments", {{"name", "Alice"}}}}}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    auto messages = res["_body"]["result"]["messages"];
    ASSERT_FALSE(messages.empty());
    EXPECT_EQ(messages[0]["role"], "user");
}

TEST_F(ServerTest, PromptsGetNotFound) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 42}, {"method", "prompts/get"},
                {"params", {{"name", "nonexistent"}}}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    EXPECT_TRUE(res["_body"].contains("error"));
}

// ===========================================================================
// CORS Headers
// ===========================================================================

TEST_F(ServerTest, CorsPreflightHeaders) {
    auto res = cli_->Options("/mcp");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 204);
    EXPECT_TRUE(res->has_header("Access-Control-Allow-Origin"));
    EXPECT_TRUE(res->has_header("Access-Control-Allow-Methods"));
    EXPECT_TRUE(res->has_header("Access-Control-Allow-Headers"));
    EXPECT_TRUE(res->has_header("Access-Control-Expose-Headers"));

    std::string expose = res->get_header_value("Access-Control-Expose-Headers");
    EXPECT_NE(expose.find("Mcp-Session-Id"), std::string::npos);
}

TEST_F(ServerTest, StreamableHttpGetSendsInitialBytesImmediately) {
    auto [sid, _] = mcp_initialize(*cli_);
    ASSERT_FALSE(sid.empty());

    std::atomic<bool> got_data{false};
    auto sse_cli = std::make_unique<httplib::Client>("127.0.0.1", port_);
    sse_cli->set_read_timeout(2);

    httplib::Headers headers;
    headers.emplace("Accept", "text/event-stream");
    headers.emplace("Mcp-Session-Id", sid);

    std::thread t([&] {
        sse_cli->Get("/mcp", headers, [&](const char* data, size_t len) {
            if (len > 0) {
                got_data.store(true);
            }
            return false; // close after the initial SSE bytes
        });
    });
    t.join();

    EXPECT_TRUE(got_data.load());
}

// ===========================================================================
// Legacy SSE Transport
// ===========================================================================

TEST_F(ServerTest, SseEndpointReturnsEventStream) {
    // Verify the SSE endpoint accepts connections and sends the endpoint event.
    std::atomic<bool> got_data{false};
    auto sse_cli = std::make_unique<httplib::Client>("127.0.0.1", port_);
    sse_cli->set_read_timeout(2);
    std::thread t([&] {
        sse_cli->Get("/sse", [&](const char* data, size_t len) {
            if (len > 0) got_data.store(true);
            return false; // close after first chunk
        });
    });
    t.join();
    EXPECT_TRUE(got_data.load());
}

TEST(LegacySseTransport, CanBeDisabled) {
    int port = next_port();
    server::configuration conf;
    conf.host = "127.0.0.1";
    conf.port = port;
    conf.enable_legacy_sse_transport = false;
    server srv(conf);
    srv.start(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(2);
    cli.set_read_timeout(2);

    auto sse = cli.Get("/sse");
    ASSERT_TRUE(sse);
    EXPECT_EQ(sse->status, 404);

    auto message = cli.Post("/message?session_id=missing", "{}", "application/json");
    ASSERT_TRUE(message);
    EXPECT_EQ(message->status, 404);

    srv.stop();
}

// ===========================================================================
// Progress & Cancellation
// ===========================================================================

TEST_F(ServerTest, CancellationTracking) {
    auto [sid, _] = mcp_initialize(*cli_);

    // Send a cancellation notification for request ID 42
    json cancel = {{"jsonrpc", "2.0"}, {"method", "notifications/cancelled"},
                   {"params", {{"requestId", 42}, {"reason", "User abort"}}}};
    auto res = mcp_post(*cli_, "/mcp", cancel, sid);
    EXPECT_EQ(res["_status"], 202);

    // Request 42 is not running, so the cancel is ignored. Cancelling a
    // running request: LifecycleTest.CancelMarksOnlyRunningRequests.
    EXPECT_FALSE(srv_->is_cancelled(42, sid));
    EXPECT_FALSE(srv_->is_cancelled(99, sid));
}

TEST_F(ServerTest, SendProgress) {
    auto [sid, _] = mcp_initialize(*cli_);
    // Just verify send_progress doesn't crash — actual delivery requires SSE stream
    EXPECT_NO_THROW(srv_->send_progress(sid, "token-abc", 50, 100, "Half done"));
}

// ===========================================================================
// SSE Client Integration (uses sse_client class)
// More in mcp_sse_client_test.cpp.
// ===========================================================================

class SseClientTest : public ::testing::Test {
protected:
    void SetUp() override {
        port_ = next_port();
        server::configuration conf;
        conf.host = "127.0.0.1";
        conf.port = port_;
        conf.name = "SseTestServer";
        conf.version = "1.0.0";

        srv_ = std::make_unique<server>(conf);
        srv_->set_capabilities({{"tools", {{"listChanged", true}}}});

        auto t = tool_builder("greet")
            .with_description("Greet")
            .with_string_param("name", "Name")
            .build();
        srv_->register_tool(t, [](const json& args, const std::string&) -> json {
            return json::array({{{"type", "text"},
                                 {"text", "Hi " + args.value("name", "world")}}});
        });

        srv_->start(false);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        std::string url = "http://127.0.0.1:" + std::to_string(port_);
        client_ = std::make_unique<sse_client>(url);
    }

    void TearDown() override {
        client_.reset();
        if (srv_) srv_->stop();
        srv_.reset();
    }

    int port_;
    std::unique_ptr<server> srv_;
    std::unique_ptr<sse_client> client_;
};

TEST_F(SseClientTest, InitializeAndPing) {
    ASSERT_TRUE(client_->initialize("TestClient", "1.0.0"));
    EXPECT_TRUE(client_->ping());
}

TEST_F(SseClientTest, GetTools) {
    ASSERT_TRUE(client_->initialize("TestClient", "1.0.0"));
    auto tools = client_->get_tools();
    ASSERT_EQ(tools.size(), 1);
    EXPECT_EQ(tools[0].name, "greet");
}

TEST_F(SseClientTest, CallTool) {
    ASSERT_TRUE(client_->initialize("TestClient", "1.0.0"));
    json result = client_->call_tool("greet", {{"name", "Alice"}});
    EXPECT_EQ(result["content"][0]["text"], "Hi Alice");
}

TEST_F(SseClientTest, SlowCallsDoNotHoldUpOthers) {
    std::promise<void> entered, release;
    srv_->register_tool(tool_builder("slow").with_description("Slow").build(),
                        [&](const json&, const std::string&) -> json {
                            entered.set_value();
                            release.get_future().wait_for(std::chrono::seconds(10));
                            return json::array({{{"type", "text"}, {"text", "done"}}});
                        });
    ASSERT_TRUE(client_->initialize("TestClient", "1.0.0"));
    const auto start = std::chrono::steady_clock::now();
    auto slow = std::async(std::launch::async, [&] { return client_->call_tool("slow", json::object()); });
    entered.get_future().wait();
    EXPECT_TRUE(client_->ping()); // The slow call has not ended yet.
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(9));
    release.set_value();
    EXPECT_EQ("done", slow.get()["content"][0]["text"]);
}

TEST_F(SseClientTest, ServerCapabilities) {
    ASSERT_TRUE(client_->initialize("TestClient", "1.0.0"));
    json caps = client_->get_server_capabilities();
    EXPECT_TRUE(caps.contains("tools"));
}

// ===========================================================================
// Session Limits
// ===========================================================================

TEST_F(ServerTest, SessionLimitEnforced) {
    // Default MCP_MAX_SESSIONS is 10. Fill them up via Streamable HTTP.
    std::vector<std::string> sessions;
    for (int i = 0; i < 10; i++) {
        auto [sid, body] = mcp_initialize(*cli_);
        if (!sid.empty()) sessions.push_back(sid);
    }
    ASSERT_EQ(sessions.size(), 10);

    // 11th should be rejected with 503
    json init_req = {
        {"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
        {"params", {
            {"protocolVersion", MCP_VERSION},
            {"clientInfo", {{"name", "Overflow"}, {"version", "1.0"}}},
            {"capabilities", json::object()}
        }}
    };
    auto res = mcp_post(*cli_, "/mcp", init_req);
    EXPECT_EQ(res["_status"], 503);

    // Clean up: delete sessions so other tests aren't affected
    for (const auto& sid : sessions) {
        httplib::Headers headers;
        headers.emplace("Mcp-Session-Id", sid);
        cli_->Delete("/mcp", headers);
    }
}

// ===========================================================================
// Method Not Found
// ===========================================================================

TEST_F(ServerTest, MethodNotFound) {
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 99}, {"method", "nonexistent/method"},
                {"params", json::object()}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    EXPECT_TRUE(res["_body"].contains("error"));
    EXPECT_EQ(res["_body"]["error"]["code"],
              static_cast<int>(error_code::method_not_found));
}

// ===========================================================================
// Broadcast Notification
// ===========================================================================

TEST_F(ServerTest, BroadcastNotification) {
    auto [sid, _] = mcp_initialize(*cli_);
    ASSERT_FALSE(sid.empty());

    auto sessions = srv_->get_active_sessions();
    EXPECT_GE(sessions.size(), 1);

    // Just verify it doesn't crash — actual delivery requires SSE stream
    auto notif = request::create_notification("test_event", {{"data", "hello"}});
    EXPECT_NO_THROW(srv_->broadcast_notification(notif));
}

// ===========================================================================
// resource_manager: callbacks must not run under the manager's mutex,
// so reentrant subscribe/unsubscribe/notify don't self-deadlock.
// ===========================================================================

// Helper: run `fn` on a background thread. If it doesn't finish within
// `timeout`, detach it (leaking the thread) and return false. Used to test
// for deadlocks without hanging the whole suite. NOTE: detached deadlocked
// threads hold whatever locks they were stuck on, so subsequent tests in
// the same process that touch the same locks may be affected. Acceptable
// here because these regression tests verify the fix is in place; if they
// fail, the suite is already in a degraded state and needs developer
// attention regardless.
static bool run_with_timeout(std::function<void()> fn,
                             std::chrono::milliseconds timeout) {
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread t([fn = std::move(fn), done]() {
        fn();
        done->store(true);
    });
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!done->load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (done->load()) {
        t.join();
        return true;
    }
    t.detach();
    return false;
}

TEST(ResourceManagerReentrancy, CallbackCanUnsubscribeWithoutDeadlocking) {
    // Regression: notify_resource_changed() used to invoke subscriber
    // callbacks while holding g_resource_manager_mutex. Any callback that
    // touched the manager (subscribe/unsubscribe/list_resources/get_resource)
    // would re-lock the same non-recursive mutex and hard-deadlock.
    auto& mgr = resource_manager::instance();

    auto res = std::make_shared<text_resource>(
        "test://reentry-unsub", "reentry-unsub", "text/plain");
    res->set_text("ok");
    mgr.register_resource(res);

    int sub_id = -1;
    std::atomic<bool> called{false};
    sub_id = mgr.subscribe(
        "test://reentry-unsub",
        [&](const std::string&) {
            called.store(true);
            mgr.unsubscribe(sub_id);  // would deadlock without the fix
        });

    bool finished = run_with_timeout(
        [&]() { mgr.notify_resource_changed("test://reentry-unsub"); },
        std::chrono::seconds(2));

    ASSERT_TRUE(finished)
        << "notify_resource_changed deadlocks when callback re-enters manager";
    EXPECT_TRUE(called.load());
    mgr.unregister_resource("test://reentry-unsub");
}

TEST(ResourceManagerReentrancy, CallbackCanListResourcesWithoutDeadlocking) {
    auto& mgr = resource_manager::instance();
    auto res = std::make_shared<text_resource>(
        "test://reentry-list", "reentry-list", "text/plain");
    res->set_text("ok");
    mgr.register_resource(res);

    std::atomic<bool> called{false};
    int sub_id = mgr.subscribe(
        "test://reentry-list",
        [&](const std::string&) {
            called.store(true);
            (void)mgr.list_resources();  // would deadlock without the fix
        });

    bool finished = run_with_timeout(
        [&]() { mgr.notify_resource_changed("test://reentry-list"); },
        std::chrono::seconds(2));

    ASSERT_TRUE(finished)
        << "notify_resource_changed deadlocks when callback calls list_resources";
    EXPECT_TRUE(called.load());

    mgr.unsubscribe(sub_id);
    mgr.unregister_resource("test://reentry-list");
}

// ===========================================================================
// event_dispatcher: queued events are delivered in order
// ===========================================================================
//
// Regression for the lost-event race fixed by the queue-based dispatcher.
// The pre-fix dispatcher had a single std::string slot plus an id_/cid_
// equality predicate: two send_event() calls between consume cycles would
// (a) overwrite the first message in the slot, and (b) skip cid_ past the
// consumer's snapshot, stranding wait_event() until keepalive timeout.
// Practical impact: large/slow tool responses (e.g. 80KB add_stage payload)
// raced with the 5-second heartbeat thread and never reached the client —
// the SSE channel just kept emitting heartbeats forever.

TEST(EventDispatcher, DeliversAllQueuedEventsInOrder) {
    event_dispatcher dispatcher;

    // Enqueue three events before any consumer runs. Pre-fix this would
    // leave only the third in the slot and strand wait_event waiting for
    // a stale id snapshot.
    EXPECT_TRUE(dispatcher.send_event("event-1"));
    EXPECT_TRUE(dispatcher.send_event("event-2"));
    EXPECT_TRUE(dispatcher.send_event("event-3"));

    std::string out;
    httplib::DataSink sink;
    sink.write = [&out](const char* data, size_t len) {
        out.append(data, len);
        return true;
    };
    sink.is_writable = [] { return true; };
    sink.done = [] {};
    sink.done_with_trailer = [](const httplib::Headers&) {};

    EXPECT_TRUE(dispatcher.wait_event(&sink, std::chrono::milliseconds(50)));
    EXPECT_EQ(out, "event-1");
    out.clear();

    EXPECT_TRUE(dispatcher.wait_event(&sink, std::chrono::milliseconds(50)));
    EXPECT_EQ(out, "event-2");
    out.clear();

    EXPECT_TRUE(dispatcher.wait_event(&sink, std::chrono::milliseconds(50)));
    EXPECT_EQ(out, "event-3");
}

TEST(EventDispatcher, ConcurrentSendersDoNotLoseEvents) {
    // Reproduces the heartbeat-vs-tool-response race. Two threads emit
    // distinct messages while a single consumer drains them. Pre-fix the
    // strict cid_ == id predicate stranded the consumer when the second
    // sender ran between the consumer's wakeup and lock acquisition;
    // here we expect EVERY message from both senders to reach the sink.
    event_dispatcher dispatcher;

    constexpr int N = 50;
    std::atomic<int> heartbeats_sent{0};
    std::atomic<int> responses_sent{0};

    std::thread hb([&] {
        for (int i = 0; i < N; ++i) {
            if (dispatcher.send_event("hb-" + std::to_string(i))) {
                ++heartbeats_sent;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    });
    std::thread resp([&] {
        for (int i = 0; i < N; ++i) {
            if (dispatcher.send_event("resp-" + std::to_string(i))) {
                ++responses_sent;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(150));
        }
    });

    hb.join();
    resp.join();

    std::string out;
    httplib::DataSink sink;
    sink.write = [&out](const char* data, size_t len) {
        out.append(data, len);
        return true;
    };
    sink.is_writable = [] { return true; };
    sink.done = [] {};
    sink.done_with_trailer = [](const httplib::Headers&) {};

    int consumed = 0;
    while (consumed < heartbeats_sent + responses_sent) {
        std::string before = out;
        if (!dispatcher.wait_event(&sink, std::chrono::milliseconds(50))) {
            break;
        }
        if (out.size() > before.size()) {
            ++consumed;
        }
    }

    EXPECT_EQ(heartbeats_sent.load(), N);
    EXPECT_EQ(responses_sent.load(), N);
    EXPECT_EQ(consumed, 2 * N);

    // Every message body must appear exactly once in the sink output.
    for (int i = 0; i < N; ++i) {
        EXPECT_NE(out.find("hb-" + std::to_string(i)), std::string::npos)
            << "lost hb-" << i;
        EXPECT_NE(out.find("resp-" + std::to_string(i)), std::string::npos)
            << "lost resp-" << i;
    }
}

TEST(EventDispatcher, OverflowReturnsFalseRatherThanBlocking) {
    // The bounded queue caps memory growth if a consumer stalls. Past the
    // cap, send_event returns false so the caller can detect a wedged
    // connection rather than silently dropping or growing unbounded.
    event_dispatcher dispatcher;

    size_t sent = 0;
    while (dispatcher.send_event("x") && sent < event_dispatcher::MAX_QUEUED_EVENTS + 10) {
        ++sent;
    }
    EXPECT_EQ(sent, event_dispatcher::MAX_QUEUED_EVENTS);

    // After overflow, further sends still fail until the consumer drains.
    EXPECT_FALSE(dispatcher.send_event("y"));

    std::string out;
    httplib::DataSink sink;
    sink.write = [&out](const char* data, size_t len) {
        out.append(data, len);
        return true;
    };
    sink.is_writable = [] { return true; };
    sink.done = [] {};
    sink.done_with_trailer = [](const httplib::Headers&) {};
    EXPECT_TRUE(dispatcher.wait_event(&sink, std::chrono::milliseconds(50)));

    // One slot freed — next send succeeds.
    EXPECT_TRUE(dispatcher.send_event("y"));
}

// Streamable HTTP GET streams are reconnectable: an event whose write failed
// must reach the client's next stream rather than vanish with the dead one.
TEST(EventDispatcher, ReconnectableStreamKeepsEventWhoseWriteFailed) {
    event_dispatcher dispatcher;
    ASSERT_TRUE(dispatcher.send_event("event-1"));

    httplib::DataSink dead;
    dead.write = [](const char*, size_t) { return false; };
    dead.is_writable = [] { return false; };
    EXPECT_FALSE(dispatcher.wait_event(&dead, std::chrono::milliseconds(50),
                                       dispatcher.attach_stream()));
    EXPECT_FALSE(dispatcher.is_closed());

    std::string out;
    httplib::DataSink live;
    live.write = [&out](const char* data, size_t len) {
        out.append(data, len);
        return true;
    };
    live.is_writable = [] { return true; };
    EXPECT_TRUE(dispatcher.wait_event(&live, std::chrono::milliseconds(50),
                                      dispatcher.attach_stream()));
    EXPECT_EQ("event-1", out);
}

// A peer that vanished without a FIN leaves its GET writable for minutes. Once
// the client reconnects, that stale stream must stop taking its events.
TEST(EventDispatcher, NewerStreamSupersedesOlderStream) {
    event_dispatcher dispatcher;
    std::string stale_out;
    httplib::DataSink stale;
    stale.write = [&stale_out](const char* data, size_t len) {
        stale_out.append(data, len);
        return true;
    };
    stale.is_writable = [] { return true; };
    const auto first = dispatcher.attach_stream();
    auto parked = std::async(std::launch::async, [&] {
        return dispatcher.wait_event(&stale, std::chrono::seconds(5), first);
    });
    const auto second = dispatcher.attach_stream();
    ASSERT_EQ(std::future_status::ready, parked.wait_for(std::chrono::seconds(1)));
    EXPECT_FALSE(parked.get());

    ASSERT_TRUE(dispatcher.send_event("event-1"));
    EXPECT_FALSE(dispatcher.wait_event(&stale, std::chrono::milliseconds(50), first));
    std::string out;
    httplib::DataSink live;
    live.write = [&out](const char* data, size_t len) {
        out.append(data, len);
        return true;
    };
    live.is_writable = [] { return true; };
    EXPECT_TRUE(dispatcher.wait_event(&live, std::chrono::milliseconds(50), second));
    EXPECT_EQ("event-1", out);
    EXPECT_TRUE(stale_out.empty());
}

// clientInfo is the only identity a client volunteers, and it arrives once at
// initialize. Discarding it leaves a server operator unable to tell their own
// tooling apart from a client they did not start -- which matters most when the
// transport has no authentication.
TEST_F(ServerTest, InitializeRetainsClientIdentity) {
    auto [sid, _] = mcp_initialize(*cli_);

    auto sessions = srv_->get_sessions();
    ASSERT_EQ(1u, sessions.size());
    EXPECT_EQ(sid, sessions[0].session_id);
    EXPECT_FALSE(sessions[0].client_name.empty()) << "clientInfo.name was discarded";
    EXPECT_FALSE(sessions[0].protocol_version.empty());
    EXPECT_GT(sessions[0].connected_at_unix, 0);
}

// A host tracking who is attached has register_session_cleanup for the way out
// but nothing for the way in, leaving it to poll get_sessions() to notice a
// connection. The handler must fire after the session is recorded, or a host
// that responds by reading get_sessions() would not find the client it was just
// told about.
TEST_F(ServerTest, SessionOpenHandlerFiresAfterTheSessionIsRecorded) {
    std::mutex seen_mutex;
    std::vector<std::string> opened;
    std::vector<size_t> visible_session_counts;

    srv_->register_session_open("test", [&](const std::string& session_id) {
        std::lock_guard<std::mutex> lock(seen_mutex);
        opened.push_back(session_id);
        visible_session_counts.push_back(srv_->get_sessions().size());
    });

    auto [sid, _] = mcp_initialize(*cli_);

    std::lock_guard<std::mutex> lock(seen_mutex);
    ASSERT_EQ(1u, opened.size()) << "handler should fire exactly once per session";
    EXPECT_EQ(sid, opened[0]);
    ASSERT_EQ(1u, visible_session_counts.size());
    EXPECT_EQ(1u, visible_session_counts[0])
        << "get_sessions() must already include the session being announced";
}

// The initialize request is the one request guaranteed to carry the peer
// address before the open hook publishes a client snapshot. Recording the
// address only on later requests leaves that first snapshot incomplete -- and
// legacy SSE sessions never refreshed it at all.
TEST_F(ServerTest, SessionOpenHandlerSeesTheInitializingPeerAddress) {
    std::string remote_at_open;

    srv_->register_session_open("test", [&](const std::string& session_id) {
        for (const auto& session : srv_->get_sessions()) {
            if (session.session_id == session_id) {
                remote_at_open = session.remote_addr;
            }
        }
    });

    mcp_initialize(*cli_);

    EXPECT_FALSE(remote_at_open.empty());
}

// Cleanup hooks are server-wide registrants, not per-session callbacks. Every
// registrant must receive the one session that is actually closing; passing
// each hook's registration key made a host either clean the wrong session or
// register one hook per session and clean every client on any disconnect.
TEST_F(ServerTest, CleanupHandlersReceiveOnlyTheClosingSessionId) {
    auto [sid_a, _a] = mcp_initialize(*cli_);

    httplib::Client second("127.0.0.1", port_);
    auto [sid_b, _b] = mcp_initialize(second);
    ASSERT_NE(sid_a, sid_b);

    std::vector<std::string> first_seen;
    std::vector<std::string> second_seen;
    srv_->register_session_cleanup(
        "first", [&](const std::string& session_id) { first_seen.push_back(session_id); });
    srv_->register_session_cleanup(
        "second", [&](const std::string& session_id) { second_seen.push_back(session_id); });

    httplib::Headers headers;
    headers.emplace("Mcp-Session-Id", sid_a);
    auto deleted = cli_->Delete("/mcp", headers);
    ASSERT_TRUE(deleted);
    ASSERT_EQ(200, deleted->status);

    EXPECT_EQ(std::vector<std::string>{sid_a}, first_seen);
    EXPECT_EQ(std::vector<std::string>{sid_a}, second_seen);

    const auto remaining = srv_->get_sessions();
    ASSERT_EQ(1u, remaining.size());
    EXPECT_EQ(sid_b, remaining.front().session_id);
    auto deleted_b = cli_->Delete("/mcp", {{"Mcp-Session-Id", sid_b}});
    ASSERT_TRUE(deleted_b);
    EXPECT_EQ(200, deleted_b->status);
    EXPECT_EQ((std::vector<std::string>{sid_a, sid_b}), first_seen);
    EXPECT_EQ(first_seen, second_seen);
}

// Re-registering under the same key replaces, matching register_session_cleanup.
// Without this a host that restarts its bookkeeping would stack duplicate
// handlers and emit one event per registration.
TEST_F(ServerTest, SessionOpenHandlerKeyReplacesRatherThanAccumulates) {
    std::mutex seen_mutex;
    int first_calls = 0;
    int second_calls = 0;

    srv_->register_session_open("test", [&](const std::string&) {
        std::lock_guard<std::mutex> lock(seen_mutex);
        ++first_calls;
    });
    srv_->register_session_open("test", [&](const std::string&) {
        std::lock_guard<std::mutex> lock(seen_mutex);
        ++second_calls;
    });

    mcp_initialize(*cli_);

    std::lock_guard<std::mutex> lock(seen_mutex);
    EXPECT_EQ(0, first_calls) << "replaced handler should not still fire";
    EXPECT_EQ(1, second_calls);
}

TEST_F(ServerTest, ToolCallsAreCountedPerSession) {
    tool counted;
    counted.name = "counted";
    counted.description = "Counts";
    counted.parameters_schema = {{"type", "object"}};
    srv_->register_tool(counted, [](const json&, const std::string&) -> json {
        return json::array({{{"type", "text"}, {"text", "ok"}}});
    });

    auto [sid, _] = mcp_initialize(*cli_);
    for (int i = 0; i < 3; ++i) {
        json request = {{"jsonrpc", "2.0"}, {"id", 80 + i}, {"method", "tools/call"},
                        {"params", {{"name", "counted"}, {"arguments", json::object()}}}};
        mcp_post(*cli_, "/mcp", request, sid);
    }

    auto sessions = srv_->get_sessions();
    ASSERT_EQ(1u, sessions.size());
    EXPECT_EQ(3u, sessions[0].tool_call_count);
    EXPECT_GT(sessions[0].last_seen_unix, 0);
}

// Sessions are tracked independently, so a status view can distinguish two
// clients rather than collapsing them.
//
// Not covered here: forgetting a session on disconnect. close_session is
// private and the timeout path is too slow for a unit test; the erase sits
// beside the other per-session cleanup, which is the same path those already
// exercise.
TEST_F(ServerTest, SessionsAreTrackedIndependently) {
    auto [sid_a, _a] = mcp_initialize(*cli_);

    httplib::Client second("localhost", port_);
    auto [sid_b, _b] = mcp_initialize(second);

    ASSERT_NE(sid_a, sid_b);
    auto sessions = srv_->get_sessions();
    ASSERT_EQ(2u, sessions.size());

    std::set<std::string> ids;
    for (const auto& s : sessions) {
        ids.insert(s.session_id);
    }
    EXPECT_EQ(1u, ids.count(sid_a));
    EXPECT_EQ(1u, ids.count(sid_b));
}

// ===========================================================================
// request_context: handlers that take a context instead of a session id
// ===========================================================================

TEST_F(ServerTest, ContextToolSeesSessionIdentityAndMeta) {
    request_context seen;
    auto probe = tool_builder("probe").with_description("Probe").build();
    srv_->register_tool(probe, [&seen](const json&, const request_context& ctx) -> json {
        seen = ctx;
        return json::array({{{"type", "text"}, {"text", "ok"}}});
    });

    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 7}, {"method", "tools/call"},
                {"params", {{"name", "probe"},
                            {"arguments", json::object()},
                            {"_meta", {{"progressToken", "tok-1"}}}}}};
    auto res = mcp_post(*cli_, "/mcp", req, sid);
    ASSERT_FALSE(res["_body"]["result"]["isError"].get<bool>());

    EXPECT_EQ(seen.session_id, sid);
    EXPECT_TRUE(seen.has_session());
    EXPECT_EQ(seen.protocol_version, MCP_VERSION);
    EXPECT_EQ(seen.client_name, "TestClient");
    EXPECT_EQ(seen.client_version, "1.0.0");
    ASSERT_TRUE(seen.client_capabilities);
    EXPECT_TRUE(seen.client_capabilities->is_object());
    // One copy per session, however many requests it makes.
    EXPECT_EQ(seen.client_capabilities, srv_->get_sessions().at(0).client_capabilities);
    EXPECT_TRUE(request_context{}.client_capabilities->is_object());
    EXPECT_EQ(seen.log_level, "warning");
    EXPECT_EQ(seen.request_id, 7);
    EXPECT_EQ(seen.meta["progressToken"], "tok-1");
    EXPECT_FALSE(seen.remote_addr.empty());
}

TEST_F(ServerTest, ContextReflectsPerSessionLogLevel) {
    std::string seen_level;
    auto probe = tool_builder("probe").with_description("Probe").build();
    srv_->register_tool(probe, [&seen_level](const json&, const request_context& ctx) -> json {
        seen_level = ctx.log_level.value_or("");
        return json::array();
    });

    auto [sid, _] = mcp_initialize(*cli_);
    json set_level = {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "logging/setLevel"},
                      {"params", {{"level", "debug"}}}};
    mcp_post(*cli_, "/mcp", set_level, sid);
    json req = {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "tools/call"},
                {"params", {{"name", "probe"}}}};
    mcp_post(*cli_, "/mcp", req, sid);
    EXPECT_EQ(seen_level, "debug");
}

TEST_F(ServerTest, LegacyAndContextHandlersCoexist) {
    auto legacy = tool_builder("legacy").with_description("Legacy").build();
    srv_->register_tool(legacy, [](const json&, const std::string& sid) -> json {
        return json::array({{{"type", "text"}, {"text", sid}}});
    });
    auto modern = tool_builder("modern").with_description("Modern").build();
    srv_->register_tool(modern, [](const json&, const request_context& ctx) -> json {
        return json::array({{{"type", "text"}, {"text", ctx.session_id}}});
    });

    auto [sid, _] = mcp_initialize(*cli_);
    for (const char* name : {"legacy", "modern"}) {
        json req = {{"jsonrpc", "2.0"}, {"id", 4}, {"method", "tools/call"},
                    {"params", {{"name", name}}}};
        auto res = mcp_post(*cli_, "/mcp", req, sid);
        EXPECT_EQ(res["_body"]["result"]["content"][0]["text"], sid) << name;
    }
}

TEST_F(ServerTest, ContextMethodAndPromptHandlers) {
    srv_->register_method("custom/whoami", [](const json&, const request_context& ctx) -> json {
        return {{"client", ctx.client_name}};
    });
    prompt p;
    p.name = "ctx_prompt";
    srv_->register_prompt(p, [](const json&, const request_context& ctx) -> json {
        return {{"messages", json::array({{{"role", "user"},
                 {"content", {{"type", "text"}, {"text", ctx.client_version}}}}})}};
    });

    auto [sid, _] = mcp_initialize(*cli_);
    json who = {{"jsonrpc", "2.0"}, {"id", 5}, {"method", "custom/whoami"}, {"params", json::object()}};
    EXPECT_EQ(mcp_post(*cli_, "/mcp", who, sid)["_body"]["result"]["client"], "TestClient");

    json get = {{"jsonrpc", "2.0"}, {"id", 6}, {"method", "prompts/get"},
                {"params", {{"name", "ctx_prompt"}}}};
    auto res = mcp_post(*cli_, "/mcp", get, sid);
    EXPECT_EQ(res["_body"]["result"]["messages"][0]["content"]["text"], "1.0.0");
}

TEST_F(ServerTest, IsSessionAliveTracksLifecycle) {
    EXPECT_FALSE(srv_->is_session_alive(""));
    EXPECT_FALSE(srv_->is_session_alive("nope"));
    auto [sid, _] = mcp_initialize(*cli_);
    EXPECT_TRUE(srv_->is_session_alive(sid));

    httplib::Headers headers = {{"Mcp-Session-Id", sid}};
    cli_->Delete("/mcp", headers);
    EXPECT_FALSE(srv_->is_session_alive(sid));
}

TEST_F(ServerTest, ContextIsCancelledFollowsRunningRequest) {
    // Only a running request can be cancelled, so ask from inside the handler.
    std::promise<void> entered;
    std::atomic<bool> before{true}, after{false}, same{false};
    srv_->register_method("test/hold", [&](const json&, const request_context& ctx) -> json {
        before = srv_->is_cancelled(ctx);
        // Must not throw for a session with no open stream.
        srv_->send_log(ctx, "error", "test", {{"k", 1}});
        srv_->send_progress(ctx, "tok", 0.5, 1.0);
        entered.set_value();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!srv_->is_cancelled(ctx) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        after = srv_->is_cancelled(ctx);
        same = srv_->is_cancelled(ctx) == srv_->is_cancelled(ctx.request_id, ctx.session_id);
        return json::object();
    });

    auto [sid, _] = mcp_initialize(*cli_);
    ASSERT_FALSE(sid.empty());
    // The future joins on every exit path; the handler's wait is bounded.
    auto call = std::async(std::launch::async, [this, sid = sid] {
        httplib::Client other("127.0.0.1", port_);
        json req = {{"jsonrpc", "2.0"}, {"id", 9}, {"method", "test/hold"}};
        return mcp_post(other, "/mcp", req, sid);
    });
    ASSERT_EQ(std::future_status::ready,
              entered.get_future().wait_for(std::chrono::seconds(5)));
    json cancel = {{"jsonrpc", "2.0"}, {"method", "notifications/cancelled"},
                   {"params", {{"requestId", 9}}}};
    mcp_post(*cli_, "/mcp", cancel, sid);
    EXPECT_EQ(200, call.get()["_status"]);
    EXPECT_TRUE(srv_->is_running()); // A stopped server cancels everything.
    EXPECT_FALSE(before.load());
    EXPECT_TRUE(after.load());
    EXPECT_TRUE(same.load());
}

TEST_F(ServerTest, ContextWithoutLogLevelSendsNoLogs) {
    request_context seen;
    srv_->register_method("test/ctx", [&seen](const json&, const request_context& ctx) -> json {
        seen = ctx;
        return json::object();
    });
    auto [sid, _] = mcp_initialize(*cli_);
    json req = {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "test/ctx"}};
    mcp_post(*cli_, "/mcp", req, sid);
    ASSERT_TRUE(seen.log_level.has_value());
    auto silent = seen;
    silent.log_level.reset();

    // Queue both before the stream opens: the dispatcher keeps them, in order.
    // The sentinel shows that a message on this session does arrive.
    srv_->send_log(silent, "error", "test", "must-not-arrive");
    srv_->send_log(seen, "error", "test", "sentinel");
    std::string received;
    httplib::Client stream("127.0.0.1", port_);
    stream.set_read_timeout(5);
    stream.Get("/mcp", {{"Mcp-Session-Id", sid}, {"Accept", "text/event-stream"}},
               [&received](const char* data, size_t n) {
                   received.append(data, n);
                   return received.find("sentinel") == std::string::npos;
               });
    EXPECT_NE(std::string::npos, received.find("sentinel"));
    EXPECT_EQ(std::string::npos, received.find("must-not-arrive"));
}

TEST_F(ServerTest, InitializeValidatesClientCapabilities) {
    json caps_seen;
    srv_->register_method("test/caps", [&caps_seen](const json&, const request_context& ctx) -> json {
        caps_seen = *ctx.client_capabilities;
        return json::object();
    });
    const auto initialize = [this](const json& extra) {
        json params = {{"protocolVersion", MCP_VERSION},
                       {"clientInfo", {{"name", "TestClient"}, {"version", "1.0.0"}}}};
        params.update(extra);
        json req = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"}, {"params", params}};
        return cli_->Post("/mcp", req.dump(), "application/json");
    };

    for (const json& bad : {json("x"), json::array(), json(1), json(true)}) {
        auto res = initialize({{"capabilities", bad}});
        ASSERT_TRUE(res);
        EXPECT_EQ(-32602, json::parse(res->body)["error"]["code"]) << bad;
        EXPECT_FALSE(res->has_header("Mcp-Session-Id")) << bad;
    }
    EXPECT_TRUE(srv_->get_sessions().empty());

    const json sampling = {{"sampling", json::object()}};
    const std::vector<std::pair<json, json>> good = {
        {json::object(), json::object()},                  // absent
        {{{"capabilities", nullptr}}, json::object()},     // our sse_client's default
        {{{"capabilities", sampling}}, sampling}};
    for (const auto& [extra, expected] : good) {
        auto res = initialize(extra);
        ASSERT_TRUE(res);
        const auto sid = res->get_header_value("Mcp-Session-Id");
        ASSERT_FALSE(sid.empty()) << res->body;
        mcp_post(*cli_, "/mcp", {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}, sid);
        caps_seen = nullptr;
        mcp_post(*cli_, "/mcp", {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "test/caps"}}, sid);
        EXPECT_EQ(expected, caps_seen);
    }
}

namespace {
struct session_dropping_handler {
    json call(const json&) { return {{"form", "bound"}}; }
};
json context_function(const json&, const request_context& ctx) { return {{"form", ctx.client_name}}; }
} // namespace

// Callables that fit both handler forms compiled before the context overloads
// existed. They must still compile, and still get the session id.
TEST_F(ServerTest, AmbiguousCallablesKeepTheLegacyForm) {
    using namespace std::placeholders;
    session_dropping_handler target;
    // No trailing return type: the body must not be instantiated with a context.
    auto generic = [](const auto&, const auto& sid) { return json{{"form", sid + "!"}}; };
    auto dropping = std::bind(&session_dropping_handler::call, &target, _1);
    srv_->register_method("test/generic", generic);
    srv_->register_method("test/bound", dropping);
    srv_->register_method("test/context", context_function);
    srv_->register_method("test/null", nullptr);
    srv_->register_method("test/empty", method_handler{});
    srv_->register_method("test/empty-context", context_method_handler{});
    auto t = tool_builder("t").with_description("T").build();
    srv_->register_tool(t, nullptr);
    srv_->register_tool(t, dropping);
    srv_->register_tool(t, generic);
    prompt p;
    p.name = "p";
    srv_->register_prompt(p, nullptr);
    srv_->register_prompt(p, dropping);
    srv_->register_prompt(p, generic);

    auto [sid, _] = mcp_initialize(*cli_);
    const auto call = [&, sid = sid](const char* method) {
        json req = {{"jsonrpc", "2.0"}, {"id", 5}, {"method", method}, {"params", json::object()}};
        return mcp_post(*cli_, "/mcp", req, sid)["_body"];
    };
    EXPECT_EQ(sid + "!", call("test/generic")["result"]["form"]);
    EXPECT_EQ("bound", call("test/bound")["result"]["form"]);
    EXPECT_EQ("TestClient", call("test/context")["result"]["form"]);
    for (const char* method : {"test/null", "test/empty", "test/empty-context"}) {
        EXPECT_EQ(-32601, call(method)["error"]["code"]) << method;
    }
}

// Without a handler there is nothing to call: the same answer as for an
// unknown name, not an internal error.
TEST_F(ServerTest, EmptyToolAndPromptHandlersAreNotFound) {
    srv_->register_tool(tool_builder("t").with_description("T").build(), nullptr);
    prompt p;
    p.name = "p";
    srv_->register_prompt(p, context_prompt_handler{});
    auto [sid, _] = mcp_initialize(*cli_);
    const auto call = [&, sid = sid](const char* method, const char* name) {
        json req = {{"jsonrpc", "2.0"}, {"id", 5}, {"method", method}, {"params", {{"name", name}}}};
        return mcp_post(*cli_, "/mcp", req, sid)["_body"];
    };
    const auto tool_error = call("tools/call", "t")["error"];
    EXPECT_EQ(-32602, tool_error["code"]);
    EXPECT_EQ("Tool not found: t", tool_error["message"]);
    const auto prompt_error = call("prompts/get", "p")["error"];
    EXPECT_EQ(-32602, prompt_error["code"]);
    EXPECT_EQ("Prompt not found: p", prompt_error["message"]);
}

TEST_F(ServerTest, ProgressNeedsATokenFromTheClient) {
    auto [sid, _] = mcp_initialize(*cli_);
    request_context ctx;
    ctx.session_id = sid;
    for (const json& none : {json(nullptr), json(true), json(1.5), json::object()}) {
        srv_->send_progress(ctx, none, 0.25);
    }
    srv_->send_progress(ctx, "tok", 0.5);
    srv_->send_progress(sid, 7, 0.75);
    srv_->send_log(sid, "error", "test", "end-marker");
    std::string received;
    httplib::Client stream("127.0.0.1", port_);
    stream.set_read_timeout(5);
    stream.Get("/mcp", {{"Mcp-Session-Id", sid}, {"Accept", "text/event-stream"}},
               [&received](const char* data, size_t n) {
                   received.append(data, n);
                   return received.find("end-marker") == std::string::npos;
               });
    EXPECT_EQ(std::string::npos, received.find("0.25"));
    EXPECT_NE(std::string::npos, received.find("\"progressToken\":\"tok\""));
    EXPECT_NE(std::string::npos, received.find("\"progressToken\":7"));
}

// ===========================================================================
// Registering, replacing and removing while the server runs
// ===========================================================================

class LiveRegistrationTest : public ServerTest {
protected:
    static constexpr const char* TOOLS_CHANGED = "notifications/tools/list_changed";

    static json text_handler(const json&, const std::string&) { return json::array(); }

    json call(httplib::Client& cli, const std::string& sid, const std::string& method,
              const json& params = json::object()) {
        json req = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", method}, {"params", params}};
        return mcp_post(cli, "/mcp", req, sid)["_body"];
    }
    json call(const std::string& sid, const std::string& method, const json& params = json::object()) {
        return call(*cli_, sid, method, params);
    }
    // Everything queued for the session, read from a GET stream up to `until`.
    std::string read_stream(const std::string& sid, const std::string& until) {
        std::string received;
        httplib::Client stream("127.0.0.1", port_);
        stream.set_read_timeout(5);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        stream.Get("/mcp", {{"Mcp-Session-Id", sid}, {"Accept", "text/event-stream"}},
                   [&](const char* data, size_t n) {
                       received.append(data, n);
                       return received.find(until) == std::string::npos &&
                              std::chrono::steady_clock::now() < deadline;
                   });
        return received;
    }
    // Call once per session: the server may not have noticed yet that an earlier
    // stream is gone, and could still hand it an event.
    std::string queued(const std::string& sid) {
        srv_->send_log(sid, "error", "test", "end-marker");
        const auto received = read_stream(sid, "end-marker");
        EXPECT_NE(std::string::npos, received.find("end-marker"));
        return received;
    }
    static size_t count(const std::string& text, const std::string& part) {
        size_t n = 0;
        for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) ++n;
        return n;
    }
};

// Run under TSan: the built-in handlers used to read the registries unlocked.
TEST_F(LiveRegistrationTest, RequestsRaceWithRegistration) {
    auto [sid, _] = mcp_initialize(*cli_);
    const std::string path = ::testing::TempDir() + "mcp_live_" + std::to_string(port_) + ".txt";
    { std::ofstream(path) << "file content"; }
    srv_->register_resource("file://live", std::make_shared<file_resource>(path));
    auto text = std::make_shared<text_resource>("test://text", "text", "text/plain");
    srv_->register_resource("test://text", text);

    std::atomic<bool> done{false};
    std::vector<std::thread> clients;
    std::atomic<int> bad{0};
    for (int t = 0; t < 4; ++t) {
        clients.emplace_back([&, sid = sid] {
            httplib::Client cli("127.0.0.1", port_);
            while (!done) {
                call(cli, sid, "tools/list");
                call(cli, sid, "tools/call", {{"name", "live"}, {"arguments", json::object()}});
                call(cli, sid, "prompts/list");
                call(cli, sid, "prompts/get", {{"name", "live"}});
                call(cli, sid, "resources/list");
                call(cli, sid, "resources/templates/list");
                call(cli, sid, "resources/read", {{"uri", "live://x"}});
                call(cli, sid, "resources/read", {{"uri", "test://text"}});
                call(cli, sid, "resources/subscribe", {{"uri", "test://live"}});
                call(cli, sid, "resources/unsubscribe", {{"uri", "test://live"}});
                const auto file = call(cli, sid, "resources/read", {{"uri", "file://live"}});
                if (file["result"]["contents"][0]["text"] != "file content") ++bad;
            }
        });
    }
    const auto live = tool_builder("live").with_description("Live").build();
    prompt p;
    p.name = "live";
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    for (int i = 0; std::chrono::steady_clock::now() < until; ++i) {
        srv_->register_tool(live, text_handler);
        srv_->register_prompt(p, [](const json&, const std::string&) -> json {
            return {{"messages", json::array()}};
        });
        srv_->register_resource("test://live", std::make_shared<text_resource>("test://live", "l", "text/plain"));
        srv_->register_resource_template("live://{id}", "l", "text/plain", "",
            [](const std::string& uri, const std::map<std::string, std::string>&, const std::string&) -> json {
                return {{"uri", uri}, {"text", ""}};
            });
        text->set_text(std::to_string(i));
        srv_->notify_resource_updated("test://live");
        srv_->set_capabilities({{"tools", {{"listChanged", true}}}});
        EXPECT_TRUE(srv_->unregister_tool("live"));
        EXPECT_TRUE(srv_->unregister_prompt("live"));
        EXPECT_TRUE(srv_->unregister_resource("test://live"));
        EXPECT_TRUE(srv_->unregister_resource_template("live://{id}"));
    }
    done = true;
    for (auto& client : clients) client.join();
    std::remove(path.c_str());
    EXPECT_EQ(0, bad.load());
}

TEST_F(LiveRegistrationTest, UnregisterRemovesAndReports) {
    auto [sid, _] = mcp_initialize(*cli_);
    EXPECT_TRUE(srv_->unregister_tool("echo"));
    EXPECT_FALSE(srv_->unregister_tool("echo"));
    EXPECT_TRUE(srv_->unregister_prompt("greet"));
    EXPECT_FALSE(srv_->unregister_prompt("greet"));
    EXPECT_TRUE(srv_->unregister_resource("test://hello"));
    EXPECT_FALSE(srv_->unregister_resource("test://hello"));
    EXPECT_TRUE(srv_->unregister_resource_template("test://items/{id}"));
    EXPECT_FALSE(srv_->unregister_resource_template("test://items/{id}"));

    // The lists still answer once they are empty.
    EXPECT_EQ(json::array(), call(sid, "tools/list")["result"]["tools"]);
    EXPECT_EQ(json::array(), call(sid, "prompts/list")["result"]["prompts"]);
    EXPECT_EQ(json::array(), call(sid, "resources/list")["result"]["resources"]);
    EXPECT_EQ(json::array(), call(sid, "resources/templates/list")["result"]["resourceTemplates"]);
    EXPECT_EQ(-32602, call(sid, "tools/call", {{"name", "echo"}})["error"]["code"]);
    EXPECT_EQ(-32602, call(sid, "resources/read", {{"uri", "test://items/1"}})["error"]["code"]);
}

// Clients learn what a server offers from its capabilities, so an advertised
// feature must not answer "Method not found" before the first registration.
TEST(LiveRegistration, AdvertisedFeaturesAnswerWhileEmpty) {
    server::configuration conf;
    conf.host = "127.0.0.1";
    conf.port = next_port();
    server srv(conf);
    srv.register_method("prompts/list", [](const json&, const std::string&) -> json {
        return {{"prompts", "from the host"}};
    });
    srv.set_capabilities({{"tools", json::object()}, {"prompts", json::object()}, {"resources", false}});
    ASSERT_TRUE(srv.start(false));
    httplib::Client cli("127.0.0.1", conf.port);
    auto [sid, _] = mcp_initialize(cli);
    const auto list = [&, sid = sid](const char* method) {
        return mcp_post(cli, "/mcp", {{"jsonrpc", "2.0"}, {"id", 1}, {"method", method}}, sid)["_body"];
    };
    EXPECT_EQ(json::array(), list("tools/list")["result"]["tools"]);
    EXPECT_EQ("from the host", list("prompts/list")["result"]["prompts"]);
    EXPECT_EQ(-32601, list("resources/list")["error"]["code"]); // Not advertised.
    srv.stop();
}

// A handler's captures are host objects. Destroying them under the server's
// lock would deadlock as soon as one of them called the server.
TEST_F(LiveRegistrationTest, ReplacedHandlersAreDestroyedOutsideTheLock) {
    struct calls_server {
        server& srv;
        std::atomic<int>& destroyed;
        ~calls_server() { srv.get_tools(); ++destroyed; }
    };
    std::atomic<int> destroyed{0};
    const auto handler = [&] {
        return [held = std::make_shared<calls_server>(calls_server{*srv_, destroyed})](
                   const json&, const std::string&) -> json { return json::array(); };
    };
    destroyed = 0;
    const auto t = tool_builder("held").with_description("Held").build();
    prompt p;
    p.name = "held";
    srv_->register_tool(t, handler());
    srv_->register_prompt(p, handler());
    srv_->register_method("test/held", handler());
    const int before = destroyed; // Temporaries of the aggregate above.
    srv_->register_tool(t, handler());
    srv_->unregister_tool("held");
    srv_->register_prompt(p, handler());
    srv_->unregister_prompt("held");
    srv_->register_method("test/held", nullptr);
    EXPECT_GE(destroyed - before, 5);
}

TEST_F(LiveRegistrationTest, ListChangedIsSentOnceAndOnlyIfAdvertised) {
    // The fixture registered a tool before start(): nobody to tell then.
    EXPECT_EQ(0u, count(queued(mcp_initialize(*cli_).first), "list_changed"));

    auto [sid, _] = mcp_initialize(*cli_);
    // Resources do not advertise listChanged in the fixture.
    srv_->unregister_resource("test://hello");
    for (int i = 0; i < 300; ++i) {
        srv_->register_tool(tool_builder("t" + std::to_string(i)).with_description("T").build(), text_handler);
    }
    const auto received = queued(sid);
    EXPECT_EQ(1u, count(received, TOOLS_CHANGED));
    EXPECT_EQ(1u, count(received, "list_changed"));
}

TEST_F(LiveRegistrationTest, ListChangedSurvivesAFullQueue) {
    auto [sid, _] = mcp_initialize(*cli_);
    for (size_t i = 0; i < event_dispatcher::MAX_QUEUED_EVENTS + 10; ++i) {
        srv_->send_log(sid, "error", "test", i);
    }
    EXPECT_TRUE(srv_->unregister_tool("echo"));
    EXPECT_NE(std::string::npos, read_stream(sid, TOOLS_CHANGED).find(TOOLS_CHANGED));
}

TEST_F(LiveRegistrationTest, SubscribersAreToldAboutUpdates) {
    const json hello = {{"uri", "test://hello"}};
    const std::string updated = "notifications/resources/updated";
    auto [sid, _] = mcp_initialize(*cli_);
    auto [other, __] = mcp_initialize(*cli_);

    const auto subscribe = [&](const std::string& session) {
        EXPECT_TRUE(call(session, "resources/subscribe", hello).contains("result"));
    };

    EXPECT_EQ(-32602, call(sid, "resources/subscribe", {{"uri", "test://nope"}})["error"]["code"]);
    subscribe(sid);
    srv_->notify_resource_updated("test://hello");
    srv_->notify_resource_updated("test://hello");
    srv_->notify_resource_updated("test://nope");
    const auto received = queued(sid);
    EXPECT_EQ(1u, count(received, updated));
    EXPECT_NE(std::string::npos, received.find("\"uri\":\"test://hello\""));
    EXPECT_EQ(0u, count(queued(other), updated));

    const auto unsubscribed = mcp_initialize(*cli_).first;
    subscribe(unsubscribed);
    EXPECT_TRUE(call(unsubscribed, "resources/unsubscribe", hello).contains("result"));
    srv_->notify_resource_updated("test://hello");
    EXPECT_EQ(0u, count(queued(unsubscribed), updated));

    const auto closed = mcp_initialize(*cli_).first;
    subscribe(closed);
    cli_->Delete("/mcp", {{"Mcp-Session-Id", closed}});
    srv_->notify_resource_updated("test://hello"); // Must not touch the closed session.

    // Removing the resource ends its subscriptions, also for a later namesake.
    const auto removed = mcp_initialize(*cli_).first;
    subscribe(removed);
    EXPECT_TRUE(srv_->unregister_resource("test://hello"));
    srv_->register_resource("test://hello", std::make_shared<text_resource>("test://hello", "h", "text/plain"));
    srv_->notify_resource_updated("test://hello");
    EXPECT_EQ(0u, count(queued(removed), updated));
}

TEST_F(LiveRegistrationTest, UnusableEntriesAreRefused) {
    EXPECT_THROW(srv_->register_resource("test://null", nullptr), mcp_exception);
    EXPECT_THROW(srv_->register_resource_template("null://{id}", "n", "text/plain", "", nullptr), mcp_exception);
    srv_->register_tool(tool_builder("empty").build(), nullptr);
    auto [sid, _] = mcp_initialize(*cli_);
    EXPECT_EQ(1u, call(sid, "resources/list")["result"]["resources"].size());
    EXPECT_EQ(-32602, call(sid, "resources/read", {{"uri", "null://1"}})["error"]["code"]);
    call(sid, "tools/call", {{"name", "empty"}});
    EXPECT_EQ(0u, srv_->get_sessions().at(0).tool_call_count);
}

TEST(EventDispatcher, SendOnceSkipsOnlyWhatIsStillQueued) {
    event_dispatcher events;
    std::string sent;
    httplib::DataSink sink;
    sink.write = [&sent](const char* data, size_t n) { sent.append(data, n); return true; };
    const auto next = [&] {
        sent.clear();
        events.wait_event(&sink, std::chrono::milliseconds(0));
        return sent;
    };
    EXPECT_TRUE(events.send_event_once("a"));
    EXPECT_TRUE(events.send_event_once("a"));
    EXPECT_TRUE(events.send_event("b"));
    EXPECT_EQ("a", next());
    EXPECT_TRUE(events.send_event_once("a")); // The first was delivered.
    EXPECT_EQ("b", next());
    EXPECT_EQ("a", next());

    for (size_t i = 0; i < event_dispatcher::MAX_QUEUED_EVENTS; ++i) {
        EXPECT_TRUE(events.send_event("x"));
    }
    EXPECT_FALSE(events.send_event_once("a"));
    EXPECT_TRUE(events.send_event_once("a", true));
    EXPECT_TRUE(events.send_event_once("a"));
}

TEST_F(LiveRegistrationTest, PagesStayInPlaceWhenEntriesChange) {
    auto [sid, _] = mcp_initialize(*cli_);
    srv_->unregister_tool("echo");
    const auto name = [](int i) { return "t" + std::to_string(10000 + i); };
    for (int i = 0; i < 1005; ++i) {
        srv_->register_tool(tool_builder(name(i)).with_description("T").build(), text_handler);
    }
    const auto first = call(sid, "tools/list")["result"];
    ASSERT_EQ(1000u, first["tools"].size());
    ASSERT_TRUE(first.contains("nextCursor"));
    // Neither removing a sent entry (even the one at the cursor) nor adding one
    // before it may shift the second page.
    EXPECT_TRUE(srv_->unregister_tool(name(0)));
    EXPECT_TRUE(srv_->unregister_tool(name(999)));
    srv_->register_tool(tool_builder("a").with_description("A").build(), text_handler);
    const auto second = call(sid, "tools/list", {{"cursor", first["nextCursor"]}})["result"];
    ASSERT_EQ(5u, second["tools"].size());
    EXPECT_EQ(name(1000), second["tools"][0]["name"]);
    EXPECT_FALSE(second.contains("nextCursor"));

    for (const json& bad : {json("x"), json("1x"), json(""), json("99999999999999999999"), json(5)}) {
        EXPECT_EQ(-32602, call(sid, "resources/templates/list", {{"cursor", bad}})["error"]["code"]) << bad;
    }
    EXPECT_EQ(-32602, call(sid, "tools/list", {{"cursor", 5}})["error"]["code"]);
    EXPECT_TRUE(call(sid, "tools/list", {{"cursor", nullptr}}).contains("result"));
}

// ===========================================================================
// tool_result: everything a tools/call result can hold
// ===========================================================================

namespace {
tool_result result_function(const json&, const request_context& ctx) {
    tool_result result;
    result.structured_content = {{"client", ctx.client_name}};
    return result;
}
} // namespace

class ToolResultTest : public LiveRegistrationTest {
protected:
    // Registers a tool that returns `result`, calls it, and gives its answer.
    json answer(const tool_result& result, const json& output_schema = nullptr) {
        auto t = tool_builder("r").with_description("R").with_output_schema(output_schema).build();
        srv_->register_tool(t, [result](const json&, const request_context&) { return result; });
        if (sid_.empty()) sid_ = mcp_initialize(*cli_).first;
        return call(sid_, "tools/call", {{"name", "r"}})["result"];
    }
    static json text(const std::string& value) {
        return json::array({{{"type", "text"}, {"text", value}}});
    }
    std::string sid_;
    const json schema_ = {{"type", "object"},
                          {"properties", {{"n", {{"type", "integer"}}}}},
                          {"required", {"n"}}};
};

TEST_F(ToolResultTest, EveryFieldReachesTheClient) {
    tool_result full;
    full.content = text("for people");
    full.structured_content = {{"n", 1}};
    full.meta = {{"trace", "abc"}};
    const auto result = answer(full);
    EXPECT_FALSE(result["isError"].get<bool>());
    EXPECT_EQ(text("for people"), result["content"]);
    EXPECT_EQ(json({{"n", 1}}), result["structuredContent"]);
    EXPECT_EQ(json({{"trace", "abc"}}), result["_meta"]);

    // Absent fields stay absent.
    EXPECT_EQ(json({{"isError", false}, {"content", json::array()}}), answer(tool_result{}));

    tool_result failed;
    failed.is_error = true;
    failed.content = text("Unknown city");
    EXPECT_EQ(json({{"isError", true}, {"content", text("Unknown city")}}), answer(failed));
}

TEST_F(ToolResultTest, StructuredContentIsRepeatedAsText) {
    tool_result result;
    result.structured_content = {{"s", "a\xff"}}; // Invalid UTF-8 must not lose the reply.
    const auto got = answer(result);
    ASSERT_EQ(1u, got["content"].size());
    EXPECT_EQ("{\"s\":\"a\xEF\xBF\xBD\"}", got["content"][0]["text"]);
}

TEST_F(ToolResultTest, HandlerFormsAreToldApart) {
    const auto t = tool_builder("f").with_description("F").build();
    const std::string sid = mcp_initialize(*cli_).first;
    const auto run = [&] { return call(sid, "tools/call", {{"name", "f"}})["result"]; };

    srv_->register_tool(t, result_function);
    EXPECT_EQ("TestClient", run()["structuredContent"]["client"]);
    srv_->register_tool(t, [](const json&, const request_context& ctx) -> json { return text(ctx.client_name); });
    EXPECT_EQ(text("TestClient"), run()["content"]);
    srv_->register_tool(t, [](const json&, const std::string& s) -> json { return text(s); });
    EXPECT_EQ(text(sid), run()["content"]);
    srv_->register_tool(t, [](const auto&, const auto& s) { return text(s + "!"); });
    EXPECT_EQ(text(sid + "!"), run()["content"]);
    for (int form = 0; form < 2; ++form) {
        form ? srv_->register_tool(t, result_tool_handler{}) : srv_->register_tool(t, nullptr);
        EXPECT_EQ("Tool not found: f", call(sid, "tools/call", {{"name", "f"}})["error"]["message"]);
    }
}

TEST_F(ToolResultTest, OutputSchemaIsEnforced) {
    tool_result good, wrong, failed;
    good.structured_content = {{"n", 1}};
    wrong.structured_content = {{"n", "one"}};
    failed.is_error = true;
    failed.content = text("no luck");

    EXPECT_EQ(good.structured_content, answer(good, schema_)["structuredContent"]);
    EXPECT_EQ(text("no luck"), answer(failed, schema_)["content"]); // Errors need no match.

    tool_result list, bad_meta;
    list.structured_content = json::array({1});
    bad_meta.meta = "x";
    tool_result bad_content, no_content;
    bad_content.content = "oops";
    no_content.content = nullptr;
    EXPECT_EQ(json::array(), answer(no_content)["content"]);
    for (const auto& got : {answer(wrong, schema_), answer(tool_result{}, schema_), // Missing.
                            answer(list), answer(bad_meta), answer(bad_content)}) {
        EXPECT_TRUE(got["isError"].get<bool>());
        EXPECT_FALSE(got.contains("structuredContent"));
        const auto message = got["content"][0]["text"].get<std::string>();
        EXPECT_EQ(0u, message.find("Tool returned an invalid result")) << message;
    }
}

// Finding out on the first call would be after the tool did its work.
TEST_F(ToolResultTest, UncheckableOutputSchemaIsRefusedAtRegistration) {
    const json nested = {{"$ref", "#/x"}};
    for (const json& bad : {
             json("x"), json::object(), json({{"type", "array"}}), json({{"type", {"object"}}}),
             json({{"type", "object"}, {"$ref", "#/x"}}),
             json({{"type", "object"}, {"properties", {{"a", nested}}}}),
             json({{"type", "object"}, {"properties", {{"a", {{"items", nested}}}}}}),
             json({{"type", "object"}, {"additionalProperties", nested}}),
             json({{"type", "object"}, {"anyOf", json::array({nested})}}),
             json({{"type", "object"}, {"allOf", 1}}),
             json({{"type", "object"}, {"allOf", {{"a", {{"type", "object"}}}}}}),
             json({{"type", "object"}, {"anyOf", json::array()}}),
             json({{"type", "object"}, {"oneOf", json::array()}}),
             json({{"type", "object"}, {"properties", json::array({{{"type", "string"}}})}}),
             json({{"type", "object"}, {"required", "a"}}),
             json({{"type", "object"}, {"required", json::array({1})}}),
             json({{"type", "object"}, {"minProperties", -1}}),
             json({{"type", "object"}, {"dependentRequired", json::object()}}),
             json({{"type", "object"}, {"properties", {{"a", {{"minimum", "1"}}}}}}),
             json({{"type", "object"}, {"properties", {{"a", {{"multipleOf", 0}}}}}}),
             json({{"type", "object"}, {"properties", {{"a", {{"type", "text"}}}}}}),
             json({{"type", "object"}, {"properties", {{"a", {{"enum", json::array()}}}}}}),
             json({{"type", "object"}, {"properties", {{"a", {{"uniqueItems", 1}}}}}}),
             json({{"type", "object"}, {"properties", {{"a", {{"pattern", "("}}}}}}),
             json({{"type", "object"}, {"properties", {{"a", 1}}}})}) {
        const auto t = tool_builder("bad").with_output_schema(bad).build();
        EXPECT_THROW(srv_->register_tool(t, result_function), mcp_exception) << bad;
    }
    // A handler that returns only content could never satisfy a schema.
    const auto content_only = tool_builder("bad").with_output_schema(schema_).build();
    EXPECT_THROW(srv_->register_tool(content_only, [](const json&, const std::string&) { return json::array(); }),
                 mcp_exception);
    EXPECT_THROW(srv_->register_tool(content_only,
                                     [](const json&, const request_context&) -> json { return json::array(); }),
                 mcp_exception);
    for (const auto& t : srv_->get_tools()) EXPECT_NE("bad", t.name);
}

TEST_F(ToolResultTest, ToolsRoundTripThroughTheList) {
    const auto t = tool_builder("rt").with_description("RT").with_annotations({{"readOnlyHint", true}})
                       .with_output_schema(schema_).build();
    srv_->register_tool(t, result_function);
    const std::string sid = mcp_initialize(*cli_).first;
    const json tools = call(sid, "tools/list")["result"]["tools"];
    for (const auto& listed : tools) {
        if (listed["name"] == "rt") {
            EXPECT_EQ(schema_, listed["outputSchema"]);
            EXPECT_EQ(t.to_json(), tool::from_json(listed).to_json());
        } else {
            EXPECT_FALSE(listed.contains("outputSchema"));
        }
    }
    // Only the name is required. A missing description used to throw.
    EXPECT_EQ("", tool::from_json({{"name", "n"}}).description);
}

class SchemaValidatorTest : public LiveRegistrationTest {
protected:
    // Whether a tool whose argument "v" has this schema accepts the value.
    bool accepts(const json& schema, const json& value) {
        tool t;
        t.name = "v";
        t.parameters_schema = {{"type", "object"}, {"properties", {{"v", schema}}}};
        srv_->register_tool(t, [this](const json& args, const std::string&) {
            seen_ = args["v"];
            return json::array();
        });
        if (sid_.empty()) sid_ = mcp_initialize(*cli_).first;
        const auto result = call(sid_, "tools/call", {{"name", "v"}, {"arguments", {{"v", value}}}})["result"];
        message_ = result["content"].empty() ? "" : result["content"][0]["text"].get<std::string>();
        return !result["isError"].get<bool>();
    }
    static json array(std::initializer_list<const char*> items) {
        json result = json::array();
        for (const char* item : items) result.push_back(json::parse(item));
        return result;
    }
    std::string sid_, message_;
    json seen_;
};

TEST_F(SchemaValidatorTest, EqualityIsByValue) {
    const json ab = json::parse(R"({"a":1,"b":[2]})"), ba = json::parse(R"({"b":[2.0],"a":1.0})");
    EXPECT_TRUE(accepts({{"const", ab}}, ba));
    EXPECT_TRUE(accepts({{"enum", json::array({1, ab})}}, ba));
    EXPECT_FALSE(accepts({{"const", ab}}, json::parse(R"({"a":1,"b":[3]})")));
    EXPECT_FALSE(accepts({{"const", ab}}, json::parse(R"({"a":1,"c":[2]})")));
    EXPECT_TRUE(accepts({{"const", 1.0}}, 1));
    EXPECT_FALSE(accepts({{"const", 1}}, true));
    EXPECT_FALSE(accepts({{"const", 0}}, nullptr));
    EXPECT_FALSE(accepts({{"const", 0}}, ""));
    EXPECT_FALSE(accepts({{"const", -1}}, UINT64_MAX));
    EXPECT_FALSE(accepts({{"const", 9007199254740993}}, 9007199254740992.0)); // 2^53 + 1

    const json unique = {{"uniqueItems", true}};
    EXPECT_FALSE(accepts(unique, json::array({ab, 1, ba})));
    EXPECT_FALSE(accepts(unique, array({"1", "2", "1.0"})));
    EXPECT_TRUE(accepts(unique, array({"1", "true", "\"1\"", "[1]", "{\"1\":1}", "null", "[]", "{}", "0", "false"})));
    EXPECT_TRUE(accepts(unique, array({"9223372036854775813", "-1", "1", "18446744073709551615", "9007199254740993",
                                       "9007199254740992.0", "1e300", "-1e300"})));
    EXPECT_FALSE(accepts(unique, array({"9223372036854775808", "-1", "1", "9223372036854775808.0"})));
}

// Comparing every pair would be 450 million comparisons.
TEST_F(SchemaValidatorTest, UniqueItemsIsFastForLargeArrays) {
    json items = json::array();
    for (int i = 0; i < 30000; ++i) items.push_back(i);
    cli_->set_read_timeout(60); // For sanitizer builds on a busy machine.
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(accepts({{"uniqueItems", true}}, items));
    items.push_back(5000.0);
    EXPECT_FALSE(accepts({{"uniqueItems", true}}, items));
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(30));
}

TEST_F(SchemaValidatorTest, IntegersMayBeWrittenAsDoubles) {
    const json integer = {{"type", "integer"}};
    EXPECT_TRUE(accepts(integer, 5.0));
    EXPECT_TRUE(seen_.is_number_integer()) << seen_; // The handler gets a real one.
    EXPECT_FALSE(accepts(integer, 5.5));
    EXPECT_FALSE(accepts(integer, 1e300)); // Beyond what a handler could read.
    EXPECT_TRUE(accepts({{"type", {"integer", "null"}}}, 3e9));
    EXPECT_TRUE(seen_.is_number_integer());
    EXPECT_TRUE(accepts({{"items", integer}}, json::array({1.0})));
    EXPECT_TRUE(seen_[0].is_number_integer());
    for (const char* keyword : {"anyOf", "oneOf"}) { // How generators write a nullable integer.
        const json nullable = {{keyword, json::array({integer, {{"type", "null"}}})}};
        EXPECT_TRUE(accepts(nullable, 5.0));
        EXPECT_TRUE(seen_.is_number_integer()) << seen_;
        EXPECT_TRUE(accepts(nullable, nullptr));
        const json object = {{keyword, json::array({{{"type", "null"}}, {{"properties", {{"n", nullable}}}, {"type", "object"}}})}};
        EXPECT_TRUE(accepts(object, {{"n", 7.0}}));
        EXPECT_TRUE(seen_["n"].is_number_integer()) << seen_;
    }
    EXPECT_TRUE(accepts({{"type", "number"}}, 5.0));
    EXPECT_TRUE(seen_.is_number_float()); // Nobody asked for an integer.
}

TEST_F(SchemaValidatorTest, BoundsAreExactAndNeverIgnored) {
    EXPECT_TRUE(accepts({{"minimum", 0}}, UINT64_MAX)); // Not negative.
    EXPECT_FALSE(accepts({{"minimum", 0}}, -1));
    EXPECT_FALSE(accepts({{"maximum", 9007199254740992}}, 9007199254740993));
    EXPECT_FALSE(accepts({{"maximum", 9007199254740992.0}}, 9007199254740993));
    EXPECT_TRUE(accepts({{"maximum", 1e300}}, UINT64_MAX));
    EXPECT_TRUE(accepts({{"minimum", -1.5}}, -1));
    EXPECT_FALSE(accepts({{"minimum", -1.5}}, -2));
    EXPECT_FALSE(accepts({{"exclusiveMinimum", 1.0}}, 1));
    EXPECT_FALSE(accepts({{"exclusiveMaximum", 1}}, 1.0));
    EXPECT_TRUE(accepts({{"exclusiveMaximum", 1}}, 0.5));
    for (const char* keyword : {"minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum", "multipleOf"}) {
        EXPECT_FALSE(accepts({{keyword, "1"}}, 1)) << keyword;
    }
}

TEST_F(SchemaValidatorTest, MultipleOf) {
    const auto multiple = [this](const json& value, const json& of) { return accepts({{"multipleOf", of}}, value); };
    EXPECT_FALSE(multiple(10000000001, 2));
    EXPECT_TRUE(multiple(10000000002, 2));
    EXPECT_FALSE(multiple(UINT64_MAX, 2));
    EXPECT_TRUE(multiple(INT64_MIN, 2));
    EXPECT_FALSE(multiple(-3, 2.0));
    EXPECT_TRUE(multiple(19.99, 0.01));
    EXPECT_TRUE(multiple(123456789.12, 0.01));
    EXPECT_FALSE(multiple(19.995, 0.01));
    EXPECT_TRUE(multiple(4.5, 1.5));
    EXPECT_FALSE(multiple(0.0000000001, 1));
    EXPECT_FALSE(multiple(1000000000000000.5, 1));
    EXPECT_FALSE(multiple(100000000000000.0625, 1));
    EXPECT_FALSE(multiple(200000000000000.09375, 1));
    EXPECT_TRUE(multiple(1e308, 0.5));
    EXPECT_FALSE(multiple(1e308, 0.123456789));
    EXPECT_TRUE(multiple(0, 3));
    for (const json& bad : {json(0), json(-1)}) EXPECT_FALSE(multiple(4, bad));
}

// Failing to check is not the same as "does not match".
TEST_F(SchemaValidatorTest, NotAnyOfAndOneOfDoNotHideWhatCannotBeChecked) {
    for (const json& bad : {json({{"$ref", "#/x"}}), json({{"minimum", "x"}}), json({{"pattern", "["}}),
                            json({{"type", "text"}}), json({{"multipleOf", 0}}), json({{"items", {{"$ref", "#"}}}}),
                            json(5)}) {
        EXPECT_FALSE(accepts({{"not", bad}}, "x")) << bad;
        EXPECT_FALSE(accepts({{"anyOf", json::array({true, bad})}}, "x")) << bad;
        EXPECT_FALSE(accepts({{"oneOf", json::array({true, bad})}}, "x")) << bad;
        EXPECT_FALSE(accepts({{"items", {{"not", bad}}}}, json::array())) << bad;
        EXPECT_NE(std::string::npos, message_.find("unusable input schema")) << message_;
    }
    const json string_type = {{"type", "string"}};
    for (const json& bad : {json::array(), json::array({string_type}), json(5), json(nullptr)}) {
        EXPECT_FALSE(accepts({{"not", bad}}, "x")) << bad;
        EXPECT_NE(std::string::npos, message_.find("unusable input schema")) << message_;
    }
    for (const char* keyword : {"anyOf", "oneOf"}) {
        for (const json& bad : {json::array(), string_type}) {
            EXPECT_FALSE(accepts({{keyword, bad}}, "x")) << keyword << bad;
            EXPECT_FALSE(accepts({{"not", {{keyword, bad}}}}, "x")) << keyword << bad;
        }
    }
    EXPECT_TRUE(accepts({{"not", {{"type", "string"}}}}, 1));
    EXPECT_FALSE(accepts({{"not", {{"type", "string"}}}}, "x"));

    // Elsewhere only the values that reach a bad subschema fail, as before.
    EXPECT_TRUE(accepts({{"properties", {{"unused", {{"$ref", "#/x"}}}}}}, json::object()));
    EXPECT_FALSE(accepts({{"properties", {{"used", {{"$ref", "#/x"}}}}}}, {{"used", 1}}));
    // These were always ignored.
    EXPECT_TRUE(accepts({{"dependentRequired", {{"a", {"b"}}}}}, {{"a", 1}}));
}

// On Linux this overflowed the stack and ended the process.
TEST_F(SchemaValidatorTest, LongStringsDoNotReachThePattern) {
    const json letters = {{"pattern", "^((((a)|b)|c)|d)*$"}};
    EXPECT_TRUE(accepts(letters, std::string(2048, 'a')));
    EXPECT_FALSE(accepts(letters, std::string(2049, 'a')));
    EXPECT_FALSE(accepts({{"pattern", "^[a-z]+$"}}, std::string(200000, 'a')));
    EXPECT_NE(std::string::npos, message_.find("too long to check")) << message_;
    EXPECT_FALSE(accepts({{"not", letters}}, std::string(200000, 'x')));
    EXPECT_TRUE(accepts({{"type", "string"}}, std::string(200000, 'a')));
}

class ServerCorrectnessTest : public LiveRegistrationTest {
protected:
    // Connects over the legacy transport and gives the session's message path.
    // Everything the stream receives goes to received_.
    std::string legacy_connect() {
        reader_ = std::thread([this] {
            stream_.Get("/sse", [this](const char* data, size_t n) {
                std::lock_guard<std::mutex> lock(received_mutex_);
                received_.append(data, n);
                received_cv_.notify_all();
                return true;
            });
        });
        const auto text = wait_for_text("session_id=");
        const auto start = text.find("/message");
        return text.substr(start, text.find('\r', start) - start);
    }
    std::string wait_for_text(const std::string& part) {
        std::unique_lock<std::mutex> lock(received_mutex_);
        EXPECT_TRUE(received_cv_.wait_for(lock, std::chrono::seconds(5), [&] {
            const auto at = received_.find(part);
            return at != std::string::npos && received_.find("\r\n\r\n", at) != std::string::npos;
        })) << part;
        return received_;
    }
    int post(const std::string& path, const std::string& body) {
        const auto res = cli_->Post(path, body, "application/json");
        return res ? res->status : -1;
    }
    void TearDown() override {
        stream_.stop();
        if (reader_.joinable()) reader_.join();
        LiveRegistrationTest::TearDown();
    }

    // The parameters a template takes from a URI, or null if it does not match.
    json params_of(const std::string& uri_template, const std::string& uri) {
        srv_->register_resource_template(uri_template, "t", "text/plain", "",
            [](const std::string& uri, const std::map<std::string, std::string>& params, const std::string&) -> json {
                return {{"uri", uri}, {"params", params}};
            });
        if (sid_.empty()) sid_ = mcp_initialize(*cli_).first;
        const auto reply = call(sid_, "resources/read", {{"uri", uri}});
        srv_->unregister_resource_template(uri_template);
        return reply.contains("result") ? reply["result"]["contents"][0]["params"] : json();
    }

    std::string sid_;
    httplib::Client stream_{"127.0.0.1", 0};
    std::thread reader_;
    std::string received_;
    std::mutex received_mutex_;
    std::condition_variable received_cv_;

    void SetUp() override {
        LiveRegistrationTest::SetUp();
        stream_ = httplib::Client("127.0.0.1", port_);
    }
};

TEST_F(ServerCorrectnessTest, TemplatesTakeTheRightValues) {
    const auto p = [this](const char* t, const char* u) { return params_of(t, u); };
    EXPECT_EQ(json({{"id", "foo.bar"}}), p("t://{id}.json", "t://foo.bar.json"));
    EXPECT_EQ(json({{"id", "a"}, {"part", "b"}}), p("t://{id}/x/{part}", "t://a/x/b"));
    EXPECT_EQ(json({{"a", "x"}, {"b", "y.z"}}), p("t://{a}.{b}", "t://x.y.z"));
    EXPECT_EQ(json({{"path", "src/main.rs"}}), p("t:///{path}", "t:///src/main.rs"));
    EXPECT_EQ(json({{"path", "src/main"}}), p("t:///{path}.rs", "t:///src/main.rs"));
    EXPECT_EQ(json({{"dir", "a/b"}, {"name", "c"}}), p("t:///{+dir}/x/{name}", "t:///a/b/x/c"));
    EXPECT_EQ(json({{"q", "a b/c%"}}), p("t://{q}", "t://a%20b%2Fc%25"));

    EXPECT_EQ(json(), p("t://{id}/raw", "t://a/b/raw"));   // A '/' in the value.
    EXPECT_EQ(json(), p("t://{a}-{b}", "t://x/y-z"));
    EXPECT_EQ(json(), p("t://{id}/raw", "t:///raw"));      // An empty value.
    EXPECT_EQ(json(), p("t://{id}", "t://"));
    EXPECT_EQ(json(), p("t://{id}", "t://a%2"));           // Broken escapes, and a NUL.
    EXPECT_EQ(json(), p("t://{id}", "t://a%zz"));
    EXPECT_EQ(json(), p("t://{id}", "t://a%00"));
    EXPECT_EQ(json(), p("t://{id}.json", "t://a.jsonx"));
    EXPECT_EQ(json(), p("t://{id", "t://a"));
}

// Backtracking would take exponential time here.
TEST_F(ServerCorrectnessTest, TemplateMatchingTimeIsBounded) {
    std::string uri_template = "t://";
    for (int i = 0; i < 12; ++i) uri_template += "{+v" + std::to_string(i) + "}a";
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(json(), params_of(uri_template + "b", "t://" + std::string(8000, 'a')));
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));
    EXPECT_EQ(json(), params_of("t://{id}", "t://" + std::string(9000, 'a'))); // Too long.
}

TEST_F(ServerCorrectnessTest, BinaryFilesAreSentAsBlobs) {
    auto [sid, _] = mcp_initialize(*cli_);
    const std::string path = ::testing::TempDir() + "mcp_blob_" + std::to_string(port_);
    std::ofstream(path) << "";
    srv_->register_resource("file://f", std::make_shared<file_resource>(path));
    const auto read = [&, sid = sid](const std::string& bytes) {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
        return call(sid, "resources/read", {{"uri", "file://f"}})["result"]["contents"][0];
    };
    for (const std::string text : {"", "plain\n", "h\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80"}) {
        const auto got = read(text);
        EXPECT_EQ(text, got["text"]);
        EXPECT_FALSE(got.contains("blob"));
    }
    for (const std::string& bytes : {std::string("a\0b", 3), std::string("\x89PNG\xff"), std::string("\xC0\xAF"),
                                     std::string("\xED\xA0\x80"), std::string("\xF4\x90\x80\x80"), std::string("\xE2\x82")}) {
        const auto got = read(bytes);
        EXPECT_FALSE(got.contains("text"));
        EXPECT_EQ(bytes, base64::decode(got["blob"].get<std::string>()));
    }
    std::remove(path.c_str());
}

TEST_F(ServerCorrectnessTest, PromptArgumentsAreChecked) {
    auto [sid, _] = mcp_initialize(*cli_);
    int calls = 0;
    srv_->register_prompt({"p", "P", {{"must", "", true}, {"may", "", false}}},
                          [&](const json&, const std::string&) -> json { ++calls; return {{"messages", json::array()}}; });
    for (const json& bad : {json(), json::object(), json({{"may", "x"}}), json({{"must", 1}}), json("must"),
                            json({"must"}), json({{"must", "x"}, {"other", nullptr}})}) {
        EXPECT_EQ(-32602, call(sid, "prompts/get", {{"name", "p"}, {"arguments", bad}})["error"]["code"]) << bad;
    }
    EXPECT_EQ(0, calls);
    EXPECT_TRUE(call(sid, "prompts/get", {{"name", "p"}, {"arguments", {{"must", "x"}, {"extra", "y"}}}}).contains("result"));

    srv_->register_prompt({"none", "", {}}, [&](const json& args, const std::string&) -> json {
        EXPECT_TRUE(args.is_object());
        return {{"messages", json::array()}};
    });
    EXPECT_TRUE(call(sid, "prompts/get", {{"name", "none"}, {"arguments", nullptr}}).contains("result"));
}

TEST_F(ServerCorrectnessTest, InitializeNeedsAnId) {
    json init = {{"jsonrpc", "2.0"}, {"method", "initialize"},
                 {"params", {{"protocolVersion", MCP_VERSION}, {"capabilities", json::object()}}}};
    const auto res = mcp_post(*cli_, "/mcp", init);
    EXPECT_EQ(400, res["_status"]);
    EXPECT_EQ(-32600, res["_body"]["error"]["code"]);
}

TEST(ServerCapabilities, AreAnObjectWhenTheHostSetsNone) {
    for (const bool set_null : {false, true}) {
        server::configuration conf;
        conf.host = "127.0.0.1";
        conf.port = next_port();
        server srv(conf);
        if (set_null) srv.set_capabilities(nullptr);
        ASSERT_TRUE(srv.start(false));
        httplib::Client cli("127.0.0.1", conf.port);
        EXPECT_EQ(json::object(), mcp_initialize(cli).second["result"]["capabilities"]);
        srv.stop();
    }
}

TEST_F(ServerCorrectnessTest, LegacyTransportKeepsItsVersionAndRefusesNonObjects) {
    const auto path = legacy_connect();
    for (const char* body : {"[]", "1", "\"x\"", "null"}) EXPECT_EQ(400, post(path, body)) << body;
    json init = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
                 {"params", {{"protocolVersion", "2024-11-05"}, {"capabilities", json::object()}}}};
    json no_id = init;
    no_id.erase("id");
    EXPECT_EQ(400, post(path, no_id.dump()));
    EXPECT_EQ(202, post(path, init.dump()));
    EXPECT_NE(std::string::npos, wait_for_text("protocolVersion").find(R"("protocolVersion":"2024-11-05")"));
    // The session is usable as soon as this returns.
    EXPECT_EQ(202, post(path, R"({"jsonrpc":"2.0","method":"notifications/initialized"})"));
    EXPECT_EQ(202, post(path, R"({"jsonrpc":"2.0","id":"next","method":"tools/list"})"));
    EXPECT_NE(std::string::npos, wait_for_text(R"("id":"next")").find(R"("tools":[)"));

    // The newer transport never spoke it.
    EXPECT_EQ(LATEST_MCP_VERSION, mcp_post(*cli_, "/mcp", init)["_body"]["result"]["protocolVersion"]);
}

// Anyone can name a session; only its owner may change what is known about it.
TEST(Authentication, RefusedRequestsLeaveTheSessionAlone) {
    AuthServer s([](const std::string& token, const std::string&) { return token == "good"; });
    auto [sid, _] = mcp_initialize(*s.cli, "/mcp", {{"Authorization", "Bearer good"}});
    ASSERT_FALSE(sid.empty());
    const auto before = s.srv->get_sessions().at(0).last_seen_unix;
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    const httplib::Headers headers = {{"Mcp-Session-Id", sid}};
    EXPECT_EQ(401, s.cli->Post("/mcp", headers, "{}", "application/json")->status);
    EXPECT_EQ(401, s.cli->Get("/mcp", headers)->status);
    EXPECT_EQ(401, s.cli->Delete("/mcp", headers)->status);
    EXPECT_EQ(401, s.cli->Post("/message?session_id=" + sid, "{}", "application/json")->status);
    EXPECT_EQ(before, s.srv->get_sessions().at(0).last_seen_unix);
}

// A client that does not read must not hold up those who send to it.
TEST(EventDispatcher, KeepalivesAreWrittenWithoutTheLock) {
    event_dispatcher dispatcher;
    std::promise<void> writing, release;
    httplib::DataSink sink;
    sink.is_writable = [] { return true; };
    sink.write = [&](const char*, size_t) {
        writing.set_value();
        release.get_future().wait_for(std::chrono::seconds(10));
        return true;
    };
    auto stream = std::async(std::launch::async, [&] { return dispatcher.wait_event(&sink, std::chrono::milliseconds(1)); });
    writing.get_future().wait();
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(dispatcher.send_event("x"));
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));
    release.set_value();
    EXPECT_TRUE(stream.get());
}
