// Tests for mcp::server::start_stdio() (server-side stdio transport).
#include "mcp_server.h"
#include "mcp_stdio_client.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <iostream>
#include <mutex>
#include <sstream>
#include <streambuf>
#include <string>
#include <thread>
#include <vector>
#if !defined(_WIN32)
#include <unistd.h>
#endif

using namespace mcp;

namespace {

// Thread-safe in-memory pipe streambuf so tests can feed lines to start_stdio()
// incrementally and read responses as they are flushed.
class memory_pipe_buf : public std::streambuf {
public:
    void push(const std::string& data) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) return;
        for (char c : data) buffer_.push_back(c);
        cv_.notify_all();
    }

    void close() {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
        cv_.notify_all();
    }

    std::string read_line(std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
        std::unique_lock<std::mutex> lock(mutex_);
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::string line;
        while (true) {
            auto nl = std::find(buffer_.begin(), buffer_.end(), '\n');
            if (nl != buffer_.end()) {
                line.assign(buffer_.begin(), nl);
                buffer_.erase(buffer_.begin(), nl + 1);
                return line;
            }
            if (closed_) {
                line.assign(buffer_.begin(), buffer_.end());
                buffer_.clear();
                return line;
            }
            if (cv_.wait_until(lock, deadline) == std::cv_status::timeout) {
                return {};
            }
        }
    }

protected:
    int_type underflow() override {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return !buffer_.empty() || closed_; });
        if (buffer_.empty()) {
            return traits_type::eof();
        }
        current_ = buffer_.front();
        buffer_.pop_front();
        setg(&current_, &current_, &current_ + 1);
        return traits_type::to_int_type(current_);
    }

    int_type overflow(int_type ch) override {
        if (traits_type::eq_int_type(ch, traits_type::eof())) {
            return traits_type::not_eof(ch);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) return traits_type::eof();
        buffer_.push_back(traits_type::to_char_type(ch));
        cv_.notify_all();
        return ch;
    }

    std::streamsize xsputn(const char* s, std::streamsize count) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) return 0;
        for (std::streamsize i = 0; i < count; ++i) {
            buffer_.push_back(s[i]);
        }
        cv_.notify_all();
        return count;
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<char> buffer_;
    bool closed_ = false;
    char current_ = 0;
};

json init_request(const json& id = 0, const std::string& version = MCP_VERSION) {
    return {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"method", "initialize"},
        {"params", {
            {"protocolVersion", version},
            {"capabilities", json::object()},
            {"clientInfo", {{"name", "StdioTestClient"}, {"version", "1.0"}}}
        }}
    };
}

std::string initialized_notification() {
    return json({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}).dump() + "\n";
}

std::vector<json> parse_lines(const std::string& text) {
    std::istringstream iss(text);
    std::vector<json> messages;
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty()) {
            messages.push_back(json::parse(line));
        }
    }
    return messages;
}

std::vector<json> run_stdio(server& srv, const std::string& input) {
    std::istringstream in(input);
    std::ostringstream out;
    srv.start_stdio(in, out);
    return parse_lines(out.str());
}

} // namespace

TEST(StdioServerTest, DefaultOverloadUsesCinAndCout) {
    server::configuration conf;
    server srv(conf);
    srv.set_server_info("CinCoutServer", "1.0");
    srv.set_capabilities({{"tools", json::object()}});
    srv.register_tool(
        tool_builder("echo").with_description("Echo").with_string_param("text", "Text", true).build(),
        [](const json& args, const request_context& ctx) -> json {
            return json::array({{{"type", "text"}, {"text", ctx.client_name + ":" + args["text"].get<std::string>()}}});
        });

    const std::string input =
        init_request(0).dump() + "\n" +
        initialized_notification() +
        json({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
              {"params", {{"name", "echo"}, {"arguments", {{"text", "hi"}}}}}}).dump() + "\n";

    std::istringstream in(input);
    std::ostringstream out;
    auto* orig_cin = std::cin.rdbuf(in.rdbuf());
    auto* orig_cout = std::cout.rdbuf(out.rdbuf());
    struct restore_guard {
        std::streambuf* in_buf;
        std::streambuf* out_buf;
        ~restore_guard() {
            std::cin.rdbuf(in_buf);
            std::cout.rdbuf(out_buf);
        }
    } restore{orig_cin, orig_cout};

    srv.start_stdio();
    const auto replies = parse_lines(out.str());
    ASSERT_EQ(2u, replies.size());
    EXPECT_EQ(0, replies[0]["id"]);
    EXPECT_EQ("CinCoutServer", replies[0]["result"]["serverInfo"]["name"]);
    EXPECT_EQ(1, replies[1]["id"]);
    EXPECT_EQ("StdioTestClient:hi", replies[1]["result"]["content"][0]["text"]);
    EXPECT_FALSE(srv.is_running());
}

TEST(StdioServerTest, NotificationsProduceNoOutput) {
    for (const std::string& method : {"ping", "unknown_method", "notifications/initialized"}) {
        server::configuration conf;
        server srv(conf);
        const std::string input = json({{"jsonrpc", "2.0"}, {"method", method}}).dump() + "\n";
        std::istringstream in(input);
        std::ostringstream out;
        srv.start_stdio(in, out);
        EXPECT_TRUE(out.str().empty()) << "method=" << method;
    }
}

TEST(StdioServerTest, IdentifiedPingAndOptionalParamsWork) {
    for (const json& id : std::vector<json>{-7, 0, "ping-id"}) {
        for (bool include_params : {false, true}) {
            server::configuration conf;
            server srv(conf);
            json ping = {{"jsonrpc", "2.0"}, {"id", id}, {"method", "ping"}};
            if (include_params) ping["params"] = json::object();
            const auto replies = run_stdio(srv, ping.dump() + "\n");
            ASSERT_EQ(1u, replies.size());
            EXPECT_EQ((json{{"jsonrpc", "2.0"}, {"id", id}, {"result", json::object()}}), replies[0]);
        }
    }
}

TEST(StdioServerTest, InvalidEnvelopesPreserveSafeIdsAndRecover) {
    const json ping = {{"jsonrpc", "2.0"}, {"id", 7}, {"method", "ping"}};
    std::vector<json> invalid_requests;

    json missing_method = ping;
    missing_method.erase("method");
    invalid_requests.push_back(missing_method);

    for (const json& method : std::vector<json>{"", nullptr, true, 1, 1.5, json::array(), json::object()}) {
        json req = ping;
        req["method"] = method;
        invalid_requests.push_back(req);
    }
    for (const json& id : std::vector<json>{nullptr, true, 1.5, 1.0, json::array(), json::object()}) {
        json req = ping;
        req["id"] = id;
        invalid_requests.push_back(req);
        req["jsonrpc"] = "1.0";
        invalid_requests.push_back(req);
    }
    for (const json& params : std::vector<json>{nullptr, false, 1, "params", json::array()}) {
        json req = ping;
        req["params"] = params;
        invalid_requests.push_back(req);
    }
    json missing_jsonrpc = ping;
    missing_jsonrpc.erase("jsonrpc");
    invalid_requests.push_back(missing_jsonrpc);
    for (const json& jsonrpc : std::vector<json>{"1.0", nullptr, 2, true, json::array(), json::object()}) {
        json req = ping;
        req["jsonrpc"] = jsonrpc;
        invalid_requests.push_back(req);
    }
    invalid_requests.push_back({{"jsonrpc", "2.0"}, {"id", "request-id"}});
    invalid_requests.push_back({{"jsonrpc", "2.0"}, {"method", false}});
    for (const json& root : std::vector<json>{nullptr, true, 1, "request", json::array()}) {
        invalid_requests.push_back(root);
    }

    for (const json& bad : invalid_requests) {
        SCOPED_TRACE(bad.dump());
        server::configuration conf;
        server srv(conf);
        const auto replies = run_stdio(srv, bad.dump() + "\n" + ping.dump() + "\n");
        ASSERT_EQ(2u, replies.size());
        EXPECT_EQ("2.0", replies[0]["jsonrpc"]);
        ASSERT_TRUE(replies[0].contains("error"));
        EXPECT_EQ(-32600, replies[0]["error"]["code"]);
        EXPECT_TRUE(replies[0]["error"]["message"].is_string());
        json expected_id = nullptr;
        if (bad.is_object() && bad.contains("id") &&
            (bad["id"].is_string() || bad["id"].is_number_integer())) {
            expected_id = bad["id"];
        }
        EXPECT_EQ(expected_id, replies[0]["id"]);
        EXPECT_FALSE(replies[0].contains("result"));
        EXPECT_EQ((json{{"jsonrpc", "2.0"}, {"id", 7}, {"result", json::object()}}), replies[1]);
    }
}

TEST(StdioServerTest, InitializeValidationAndClientResponses) {
    server::configuration conf;
    server srv(conf);
    srv.set_capabilities({{"tools", json::object()}});
    std::atomic<int> tool_calls{0};
    srv.register_tool(
        tool_builder("probe").with_description("Probe").build(),
        [&](const json&, const request_context&) -> json {
            ++tool_calls;
            return json::array({{{"type", "text"}, {"text", "ran"}}});
        });

    const std::string input =
        // notifications/initialized before initialize must NOT open the session
        initialized_notification() +
        json({{"jsonrpc", "2.0"}, {"id", 0}, {"method", "tools/call"},
              {"params", {{"name", "probe"}}}}).dump() + "\n" +
        // initialize without id must be rejected
        json({{"jsonrpc", "2.0"}, {"method", "initialize"},
              {"params", {{"protocolVersion", MCP_VERSION}}}}).dump() + "\n" +
        // tools/list before initialization must be rejected
        json({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}}).dump() + "\n" +
        // valid initialize
        init_request(2).dump() + "\r\n" +
        // duplicate initialize must be rejected
        init_request(3).dump() + "\n" +
        // client response to a server-initiated request is silently ignored
        json({{"jsonrpc", "2.0"}, {"id", 99}, {"result", json::object()}}).dump() + "\n" +
        // empty lines and CRLF ignored
        "\n\r\n" +
        initialized_notification() +
        json({{"jsonrpc", "2.0"}, {"id", 4}, {"method", "tools/list"}}).dump() + "\n";

    const auto replies = run_stdio(srv, input);
    EXPECT_EQ(0, tool_calls.load());
    ASSERT_EQ(6u, replies.size());
    EXPECT_EQ(0, replies[0]["id"]);
    EXPECT_EQ(-32600, replies[0]["error"]["code"]);
    EXPECT_TRUE(replies[1]["id"].is_null());
    EXPECT_EQ(-32600, replies[1]["error"]["code"]);
    EXPECT_EQ(1, replies[2]["id"]);
    EXPECT_EQ(-32600, replies[2]["error"]["code"]);
    EXPECT_EQ(2, replies[3]["id"]);
    EXPECT_TRUE(replies[3].contains("result"));
    EXPECT_EQ(3, replies[4]["id"]);
    EXPECT_EQ(-32600, replies[4]["error"]["code"]);
    EXPECT_EQ(4, replies[5]["id"]);
    ASSERT_EQ(1u, replies[5]["result"]["tools"].size());
    EXPECT_EQ("probe", replies[5]["result"]["tools"][0]["name"]);
}

TEST(StdioServerTest, ParseErrorSizeLimitAndDepthLimitRecover) {
    server::configuration conf;
    conf.max_request_body_size = 256;
    conf.max_json_depth = 8;
    server srv(conf);

    const std::string bad_json = "{not json\n";
    const std::string too_large =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\",\"params\":{\"x\":\"" +
        std::string(6000, 'a') + "\"}}\n";
    const std::string too_deep =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\",\"params\":{\"a\":" +
        std::string(12, '[') + std::string(12, ']') + "}}\n";
    const std::string ok_ping = "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"ping\"}\n";

    const auto replies = run_stdio(srv, bad_json + too_large + too_deep + ok_ping);
    ASSERT_EQ(4u, replies.size());
    EXPECT_EQ(-32700, replies[0]["error"]["code"]);
    EXPECT_TRUE(replies[0]["id"].is_null());
    EXPECT_EQ(-32600, replies[1]["error"]["code"]);
    EXPECT_TRUE(replies[1]["id"].is_null());
    EXPECT_EQ(-32600, replies[2]["error"]["code"]);
    EXPECT_TRUE(replies[2]["id"].is_null());
    EXPECT_EQ((json{{"jsonrpc", "2.0"}, {"id", 3}, {"result", json::object()}}), replies[3]);
}

TEST(StdioServerTest, MultiChunkLineAndInvalidUtf8Reply) {
    server::configuration conf;
    server srv(conf);
    srv.set_capabilities({{"tools", json::object()}});
    srv.register_tool(
        tool_builder("echo").with_description("Echo").with_string_param("text", "Text", true).build(),
        [](const json& args, const request_context&) -> tool_result {
            tool_result r;
            r.structured_content = {{"len", args["text"].get<std::string>().size()}, {"bad", "a\xff"}};
            return r;
        });

    // Crosses the 4096-byte internal chunk boundary of read_stdio_line().
    const std::string big(5000, 'z');
    const std::string input =
        init_request(0).dump() + "\n" +
        initialized_notification() +
        json({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
              {"params", {{"name", "echo"}, {"arguments", {{"text", big}}}}}}).dump(); // No trailing \n.

    const auto replies = run_stdio(srv, input);
    ASSERT_EQ(2u, replies.size());
    EXPECT_EQ(1, replies[1]["id"]);
    EXPECT_EQ(5000u, replies[1]["result"]["structuredContent"]["len"]);
    EXPECT_EQ("a\xEF\xBF\xBD", replies[1]["result"]["structuredContent"]["bad"]);
}

TEST(StdioServerTest, ConcurrentRequestsLiveCancellationAndDuplicateId) {
    server::configuration conf;
    server srv(conf);
    srv.set_capabilities({{"tools", json::object()}});

    std::promise<void> entered;
    auto entered_future = entered.get_future();
    std::atomic<bool> saw_cancel{false};

    srv.register_tool(
        tool_builder("slow").with_description("Slow tool").build(),
        [&](const json&, const request_context& ctx) -> json {
            entered.set_value();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline) {
                if (srv.is_cancelled(ctx)) {
                    saw_cancel = true;
                    return json::array({{{"type", "text"}, {"text", "cancelled"}}});
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return json::array({{{"type", "text"}, {"text", "timed_out"}}});
        });

    memory_pipe_buf in_buf, out_buf;
    std::istream in(&in_buf);
    std::ostream out(&out_buf);
    std::thread server_thread([&] { srv.start_stdio(in, out); });
    struct thread_guard {
        memory_pipe_buf& in_buf;
        std::thread& t;
        ~thread_guard() {
            in_buf.close();
            if (t.joinable()) t.join();
        }
    } joiner{in_buf, server_thread};

    in_buf.push(init_request(0).dump() + "\n");
    ASSERT_EQ(0, json::parse(out_buf.read_line())["id"]);
    in_buf.push(initialized_notification());

    // Start slow call with id=10.
    in_buf.push(json({{"jsonrpc", "2.0"}, {"id", 10}, {"method", "tools/call"},
                      {"params", {{"name", "slow"}}}}).dump() + "\n");
    ASSERT_EQ(std::future_status::ready, entered_future.wait_for(std::chrono::seconds(5)));

    // Duplicate in-flight id=10 must be rejected immediately.
    in_buf.push(json({{"jsonrpc", "2.0"}, {"id", 10}, {"method", "ping"}}).dump() + "\n");
    const json dup_reply = json::parse(out_buf.read_line());
    EXPECT_EQ(10, dup_reply["id"]);
    EXPECT_EQ(-32600, dup_reply["error"]["code"]);

    // Concurrent ping (id=11) must answer while slow call is still running.
    in_buf.push(json({{"jsonrpc", "2.0"}, {"id", 11}, {"method", "ping"}}).dump() + "\n");
    const json ping_reply = json::parse(out_buf.read_line());
    EXPECT_EQ((json{{"jsonrpc", "2.0"}, {"id", 11}, {"result", json::object()}}), ping_reply);

    // Cancel id=10 and verify it finishes promptly.
    in_buf.push(json({{"jsonrpc", "2.0"}, {"method", "notifications/cancelled"},
                      {"params", {{"requestId", 10}}}}).dump() + "\n");
    const json slow_reply = json::parse(out_buf.read_line());
    EXPECT_EQ(10, slow_reply["id"]);
    EXPECT_EQ("cancelled", slow_reply["result"]["content"][0]["text"]);
    EXPECT_TRUE(saw_cancel.load());

    in_buf.close();
    server_thread.join();
}

TEST(StdioServerTest, ProgressLogsListChangedAndResourceUpdates) {
    server::configuration conf;
    server srv(conf);
    srv.set_capabilities({
        {"tools", {{"listChanged", true}}},
        {"resources", {{"subscribe", true}, {"listChanged", true}}},
        {"logging", json::object()}
    });
    auto res = std::make_shared<text_resource>("app://status", "status", "text/plain");
    res->set_text("ok");
    srv.register_resource("app://status", res);

    srv.register_tool(
        tool_builder("work").with_description("Work").build(),
        [&](const json&, const request_context& ctx) -> json {
            srv.send_progress(ctx, ctx.meta.value("progressToken", json()), 1, 2, "half");
            srv.send_log(ctx, "debug", "worker", "ignored-at-info");
            srv.send_log(ctx, "info", "worker", "visible");
            res->set_text("updated");
            srv.notify_resource_updated("app://status");
            srv.register_tool(tool_builder("extra").with_description("Extra").build(),
                              [](const json&, const std::string&) { return json::array(); });
            return json::array({{{"type", "text"}, {"text", "done"}}});
        });

    const std::string input =
        init_request(0).dump() + "\n" +
        initialized_notification() +
        json({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "logging/setLevel"},
              {"params", {{"level", "info"}}}}).dump() + "\n" +
        json({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "resources/subscribe"},
              {"params", {{"uri", "app://status"}}}}).dump() + "\n" +
        json({{"jsonrpc", "2.0"}, {"id", 3}, {"method", "tools/call"},
              {"params", {{"name", "work"}, {"_meta", {{"progressToken", "p1"}}}}}}).dump() + "\n";

    const auto messages = run_stdio(srv, input);
    bool saw_progress = false, saw_info_log = false, saw_debug_log = false;
    bool saw_resource_updated = false, saw_tools_changed = false, saw_tool_done = false;
    for (const auto& m : messages) {
        const std::string method = m.value("method", "");
        if (method == "notifications/progress") {
            EXPECT_EQ("p1", m["params"]["progressToken"]);
            EXPECT_EQ("half", m["params"]["message"]);
            saw_progress = true;
        } else if (method == "notifications/message") {
            if (m["params"]["data"] == "visible") saw_info_log = true;
            if (m["params"]["data"] == "ignored-at-info") saw_debug_log = true;
        } else if (method == "notifications/resources/updated") {
            EXPECT_EQ("app://status", m["params"]["uri"]);
            saw_resource_updated = true;
        } else if (method == "notifications/tools/list_changed") {
            saw_tools_changed = true;
        } else if (m.value("id", json()) == 3) {
            EXPECT_EQ("done", m["result"]["content"][0]["text"]);
            saw_tool_done = true;
        }
    }
    EXPECT_TRUE(saw_progress);
    EXPECT_TRUE(saw_info_log);
    EXPECT_FALSE(saw_debug_log);
    EXPECT_TRUE(saw_resource_updated);
    EXPECT_TRUE(saw_tools_changed);
    EXPECT_TRUE(saw_tool_done);
}

TEST(StdioServerTest, SessionHooksAndStopFromHandlerDoNotDeadlock) {
    server::configuration conf;
    server srv(conf);
    srv.set_capabilities({{"tools", json::object()}});

    std::atomic<int> opened{0}, closed{0};
    std::string opened_sid, closed_sid;
    srv.register_session_open("test", [&](const std::string& sid) {
        opened_sid = sid;
        ++opened;
    });
    srv.register_session_cleanup("test", [&](const std::string& sid) {
        closed_sid = sid;
        ++closed;
    });
    srv.register_tool(
        tool_builder("shutdown").with_description("Stop server").build(),
        [&](const json&, const request_context&) -> json {
            srv.stop();
            return json::array({{{"type", "text"}, {"text", "bye"}}});
        });

    const std::string input =
        init_request(0).dump() + "\n" +
        initialized_notification() +
        json({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
              {"params", {{"name", "shutdown"}}}}).dump() + "\n" +
        json({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "ping"}}).dump() + "\n";

    const auto replies = run_stdio(srv, input);
    EXPECT_EQ(1, opened.load());
    EXPECT_EQ(1, closed.load());
    EXPECT_FALSE(opened_sid.empty());
    EXPECT_EQ(opened_sid, closed_sid);
    EXPECT_FALSE(srv.is_running());
    bool saw_bye = false;
    for (const auto& r : replies) {
        if (r.value("id", json()) == 1) {
            EXPECT_EQ("bye", r["result"]["content"][0]["text"]);
            saw_bye = true;
        }
    }
    EXPECT_TRUE(saw_bye);
}

TEST(StdioServerTest, ThrowingSessionOpenHookRepliesErrorAndCleansUp) {
    server::configuration conf;
    server srv(conf);
    srv.set_capabilities({{"tools", json::object()}});
    std::atomic<bool> should_throw{true};
    std::atomic<int> cleaned{0};
    srv.register_session_open("boom", [&](const std::string&) {
        if (should_throw.load()) {
            throw std::runtime_error("open hook failed");
        }
    });
    srv.register_session_cleanup("boom", [&](const std::string&) { ++cleaned; });

    const auto first = run_stdio(srv, init_request(1).dump() + "\n");
    ASSERT_EQ(1u, first.size());
    EXPECT_EQ(1, first[0]["id"]);
    EXPECT_EQ(-32603, first[0]["error"]["code"]);
    EXPECT_FALSE(srv.is_running());
    EXPECT_EQ(1, cleaned.load());
    EXPECT_TRUE(srv.get_sessions().empty());

    // A second start_stdio() must succeed once the hook stops throwing.
    should_throw = false;
    const auto second = run_stdio(srv, init_request(2).dump() + "\n");
    ASSERT_EQ(1u, second.size());
    EXPECT_EQ(2, second[0]["id"]);
    EXPECT_TRUE(second[0].contains("result"));
    EXPECT_FALSE(srv.is_running());
}

TEST(StdioServerTest, StreamReadErrorDoesNotBusyLoop) {
    struct throwing_buf : std::streambuf {
        int calls = 0;
        int_type underflow() override {
            ++calls;
            throw std::runtime_error("read failure");
        }
    } bad_buf;
    std::istream in(&bad_buf);
    std::ostringstream out;
    server::configuration conf;
    server srv(conf);

    const auto start = std::chrono::steady_clock::now();
    srv.start_stdio(in, out);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
    EXPECT_LE(bad_buf.calls, 2);
    EXPECT_FALSE(srv.is_running());
}

TEST(StdioServerTest, EofGracePeriodCancelsWaitingHandlers) {
    server::configuration conf;
    conf.stdio_eof_grace_ms = 50;
    server srv(conf);
    srv.set_capabilities({{"tools", json::object()}});

    std::atomic<bool> saw_cancel{false};
    srv.register_tool(
        tool_builder("wait_cancel").with_description("Wait for cancel").build(),
        [&](const json&, const request_context& ctx) -> json {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline) {
                if (srv.is_cancelled(ctx)) {
                    saw_cancel = true;
                    return json::array({{{"type", "text"}, {"text", "cancelled"}}});
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return json::array({{{"type", "text"}, {"text", "timed_out"}}});
        });

    const std::string input =
        init_request(0).dump() + "\n" +
        initialized_notification() +
        json({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
              {"params", {{"name", "wait_cancel"}}}}).dump() + "\n";

    const auto start = std::chrono::steady_clock::now();
    const auto replies = run_stdio(srv, input);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
    EXPECT_TRUE(saw_cancel.load());
    ASSERT_EQ(2u, replies.size());
    EXPECT_EQ("cancelled", replies[1]["result"]["content"][0]["text"]);
}

TEST(StdioServerTest, DefaultOverloadUntiesCinAndCerr) {
    server::configuration conf;
    server srv(conf);
    srv.set_capabilities({{"tools", json::object()}});

    std::ostream* cin_tie_inside = reinterpret_cast<std::ostream*>(1);
    std::ostream* cerr_tie_inside = reinterpret_cast<std::ostream*>(1);
    srv.register_tool(
        tool_builder("check_ties").with_description("Check ties").build(),
        [&](const json&, const request_context&) -> json {
            cin_tie_inside = std::cin.tie();
            cerr_tie_inside = std::cerr.tie();
            return json::array({{{"type", "text"}, {"text", "ok"}}});
        });

    const std::string input =
        init_request(0).dump() + "\n" +
        initialized_notification() +
        json({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
              {"params", {{"name", "check_ties"}}}}).dump() + "\n";

    std::ostream* const orig_cin_tie = std::cin.tie(&std::cout);
    std::ostream* const orig_cerr_tie = std::cerr.tie(&std::cout);
    std::istringstream in(input);
    std::ostringstream out;
    auto* orig_cin = std::cin.rdbuf(in.rdbuf());
    auto* orig_cout = std::cout.rdbuf(out.rdbuf());
    struct restore_guard {
        std::streambuf* in_buf;
        std::streambuf* out_buf;
        std::ostream* cin_t;
        std::ostream* cerr_t;
        ~restore_guard() {
            std::cin.rdbuf(in_buf);
            std::cout.rdbuf(out_buf);
            std::cin.tie(cin_t);
            std::cerr.tie(cerr_t);
        }
    } restore{orig_cin, orig_cout, orig_cin_tie, orig_cerr_tie};

    srv.start_stdio();
    EXPECT_EQ(nullptr, cin_tie_inside);
    EXPECT_EQ(nullptr, cerr_tie_inside);
    EXPECT_EQ(&std::cout, std::cin.tie());
    EXPECT_EQ(&std::cout, std::cerr.tie());
}

#if !defined(_WIN32)
namespace {
struct stdin_pipe_redirect {
    int saved_stdin = -1;
    int pipe_fds[2] = {-1, -1};
    stdin_pipe_redirect() {
        saved_stdin = ::dup(STDIN_FILENO);
        if (::pipe(pipe_fds) == 0) {
            ::dup2(pipe_fds[0], STDIN_FILENO);
            ::close(pipe_fds[0]);
            pipe_fds[0] = -1;
        }
    }
    ~stdin_pipe_redirect() {
        if (pipe_fds[1] != -1) ::close(pipe_fds[1]);
        if (pipe_fds[0] != -1) ::close(pipe_fds[0]);
        if (saved_stdin != -1) {
            ::dup2(saved_stdin, STDIN_FILENO);
            ::close(saved_stdin);
        }
    }
    void write_all(const std::string& text) {
        size_t sent = 0;
        while (sent < text.size()) {
            const ssize_t n = ::write(pipe_fds[1], text.data() + sent, text.size() - sent);
            if (n <= 0) break;
            sent += static_cast<size_t>(n);
        }
    }
};
} // namespace

TEST(StdioServerTest, StopFromAnotherThreadUnblocksIdleStdinPipe) {
    stdin_pipe_redirect pipe_in;
    ASSERT_NE(-1, pipe_in.pipe_fds[1]);

    std::ostringstream out;
    auto* orig_cout = std::cout.rdbuf(out.rdbuf());
    struct restore_cout {
        std::streambuf* buf;
        ~restore_cout() { std::cout.rdbuf(buf); }
    } restore{orig_cout};

    auto srv = std::make_unique<server>(server::configuration{});
    std::thread reader([&] { srv->start_stdio(); });

    const auto wait_start = std::chrono::steady_clock::now();
    while (!srv->is_running() &&
           std::chrono::steady_clock::now() - wait_start < std::chrono::seconds(2)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(srv->is_running());

    // Pipe write end remains open and idle; stop() must unblock start_stdio()
    // and wait for it to leave so destroying srv immediately is safe.
    const auto stop_start = std::chrono::steady_clock::now();
    srv->stop();
    srv.reset();
    reader.join();
    EXPECT_LT(std::chrono::steady_clock::now() - stop_start, std::chrono::seconds(2));
}

TEST(StdioServerTest, StopFromHandlerUnblocksIdleStdinPipe) {
    stdin_pipe_redirect pipe_in;
    ASSERT_NE(-1, pipe_in.pipe_fds[1]);

    memory_pipe_buf out_buf;
    std::ostream out(&out_buf);
    auto* orig_cout = std::cout.rdbuf(out.rdbuf());
    struct restore_cout {
        std::streambuf* buf;
        ~restore_cout() { std::cout.rdbuf(buf); }
    } restore{orig_cout};

    server::configuration conf;
    server srv(conf);
    srv.set_capabilities({{"tools", json::object()}});
    srv.register_tool(
        tool_builder("shutdown").with_description("Stop").build(),
        [&](const json&, const request_context&) -> json {
            srv.stop();
            return json::array({{{"type", "text"}, {"text", "bye"}}});
        });

    std::thread reader([&] { srv.start_stdio(); });
    pipe_in.write_all(init_request(0).dump() + "\n");
    ASSERT_EQ(0, json::parse(out_buf.read_line())["id"]);
    pipe_in.write_all(initialized_notification());

    const auto start = std::chrono::steady_clock::now();
    pipe_in.write_all(json({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                            {"params", {{"name", "shutdown"}}}}).dump() + "\n");
    // Pipe write end stays open — start_stdio() must still return promptly.
    reader.join();
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
    EXPECT_FALSE(srv.is_running());
}

TEST(StdioServerTest, StdoutFailureUnblocksIdleStdinPipe) {
    stdin_pipe_redirect pipe_in;
    ASSERT_NE(-1, pipe_in.pipe_fds[1]);

    // Succeeds for the initialize reply, then fails on the worker's tools/call reply.
    struct fail_on_worker_buf : std::streambuf {
        std::atomic<bool> fail{false};
        memory_pipe_buf inner;
        int_type overflow(int_type ch) override {
            return fail.load() ? traits_type::eof() : inner.sputc(traits_type::to_char_type(ch));
        }
        std::streamsize xsputn(const char* s, std::streamsize n) override {
            return fail.load() ? 0 : inner.sputn(s, n);
        }
    } out_buf;
    auto* orig_cout = std::cout.rdbuf(&out_buf);
    struct restore_cout {
        std::streambuf* buf;
        ~restore_cout() {
            std::cout.clear();
            std::cout.rdbuf(buf);
        }
    } restore{orig_cout};

    server::configuration conf;
    server srv(conf);
    srv.set_capabilities({{"tools", json::object()}});
    srv.register_tool(
        tool_builder("echo").with_description("Echo").build(),
        [](const json&, const request_context&) -> json {
            return json::array({{{"type", "text"}, {"text", "hi"}}});
        });

    std::thread reader([&] { srv.start_stdio(); });
    pipe_in.write_all(init_request(0).dump() + "\n");
    ASSERT_EQ(0, json::parse(out_buf.inner.read_line())["id"]);
    pipe_in.write_all(initialized_notification());

    out_buf.fail = true;
    const auto start = std::chrono::steady_clock::now();
    pipe_in.write_all(json({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                            {"params", {{"name", "echo"}}}}).dump() + "\n");
    // Worker hits broken stdout while pipe_in remains open and idle.
    reader.join();
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
    EXPECT_FALSE(srv.is_running());
}

TEST(StdioServerTest, EndToEndWithStdioClient) {
    stdio_client client(std::string("\"") + STDIO_REAL_SERVER + "\"");
    ASSERT_TRUE(client.initialize("EndToEndClient", "1.0"));
    EXPECT_TRUE(client.ping());

    const auto tools = client.get_tools();
    ASSERT_EQ(3u, tools.size());

    const json echoed = client.call_tool("echo", {{"text", "hello"}, {"uppercase", true}, {"reverse", true}});
    EXPECT_EQ("OLLEH", echoed["content"][0]["text"]);

    const json sum = client.call_tool("calculator", {{"operation", "add"}, {"a", 19}, {"b", 23}});
    EXPECT_EQ(42.0, sum["structuredContent"]["result"]);

    // Concurrent calls through the real stdio pipe.
    std::vector<std::future<json>> calls;
    for (int i = 0; i < 8; ++i) {
        calls.push_back(std::async(std::launch::async, [&client, i] {
            return client.call_tool("calculator", {{"operation", "multiply"}, {"a", i}, {"b", 3}});
        }));
    }
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(static_cast<double>(i * 3), calls[i].get()["structuredContent"]["result"]);
    }
}
#endif
