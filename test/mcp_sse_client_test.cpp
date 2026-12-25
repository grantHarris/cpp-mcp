// Tests of sse_client against a scripted server. SseClientTest uses ours.
#include "../src/mcp_sse_parser.h"
#include "mcp_sse_client.h"

#include <gtest/gtest.h>

using namespace mcp;
using clock_type = std::chrono::steady_clock;
using std::chrono::milliseconds;

namespace mcp {
struct sse_client_test_access {
    static std::string resolve(const std::string& value, const std::string& base = "/api/sse") {
        return sse_client::resolve_endpoint(value, base);
    }
    static void set_retry_delay(sse_client& client, milliseconds delay) { client.retry_delay_ = delay; }
};
} // namespace mcp

namespace {

double seconds_since(clock_type::time_point start) {
    return std::chrono::duration<double>(clock_type::now() - start).count();
}

// A legacy SSE server whose answers the tests choose.
class scripted_server {
public:
    scripted_server() {
        http_.Get("/sse", [this](const httplib::Request& req, httplib::Response& res) {
            std::lock_guard<std::mutex> lock(mutex_);
            stream_headers_ = req.headers;
            ++attempts_;
            if (stream_status_ != 200) {
                res.status = stream_status_;
                res.set_content("event: endpoint\ndata: /wrong\n\n", "text/plain");
                return;
            }
            const int stream = ++streams_;
            changed_.notify_all();
            output_ = "event: endpoint\ndata: /message?s=" + std::to_string(stream) + "\n\n";
            res.set_chunked_content_provider("text/event-stream", [this, stream](size_t, httplib::DataSink& sink) {
                std::unique_lock<std::mutex> lock(mutex_);
                changed_.wait(lock, [&] {
                    return !output_.empty() || dropped_ >= stream || streams_ != stream || stopping_;
                });
                if (streams_ != stream) return false; // The output is for a newer stream.
                std::string text;
                text.swap(output_);
                lock.unlock();
                if (!text.empty()) return sink.write(text.data(), text.size());
                return false;
            });
        });
        http_.Post("/message", [this](const httplib::Request& req, httplib::Response& res) {
            const json message = json::parse(req.body);
            std::lock_guard<std::mutex> lock(mutex_);
            post_headers_ = req.headers;
            res.status = post_status_;
            if (post_status_ / 100 != 2) {
                res.set_content(post_body_, "application/json");
                return;
            }
            const auto method = message["method"].get<std::string>();
            log_.push_back(req.get_param_value("s") + " " + method);
            if (method == "initialize") {
                send(message["id"], {{"protocolVersion", version_}, {"capabilities", {{"n", streams_}}}});
            } else if (method == "ping") {
                send(message["id"], json::object());
            } else if (method == "echo") {
                // First a request of our own with the same id.
                write({{"jsonrpc", "2.0"}, {"id", message["id"]}, {"method", "ping"}});
                send(message["id"], message.value("params", json::object()));
            }
        });
        port_ = http_.bind_to_any_port("127.0.0.1");
        thread_ = std::thread([this] { http_.listen_after_bind(); });
        http_.wait_until_ready();
    }
    ~scripted_server() {
        set([this] { stopping_ = true; });
        http_.stop();
        thread_.join();
    }

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_); }
    void drop_stream() { set([this] { dropped_ = streams_; }); }
    template <typename F> void set(F&& f) {
        std::lock_guard<std::mutex> lock(mutex_);
        f();
        changed_.notify_all();
    }
    template <typename T> T get(T scripted_server::*member) {
        std::lock_guard<std::mutex> lock(mutex_);
        return this->*member;
    }

    int stream_status_ = 200, post_status_ = 202, streams_ = 0, attempts_ = 0;
    std::string post_body_ = "Unauthorized", version_ = "2025-11-25";
    httplib::Headers stream_headers_, post_headers_;
    std::vector<std::string> log_;

private:
    void send(const json& id, const json& result) { write({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}); }
    void write(const json& message) {
        output_ += "data:" + message.dump() + "\n\n"; // No space, which is allowed.
        changed_.notify_all();
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    std::string output_;
    int dropped_ = 0, port_ = 0;
    bool stopping_ = false;
    httplib::Server http_;
    std::thread thread_;
};

using sse = sse_client_test_access;

} // namespace

TEST(SseParserTest, EveryLineEndingAndSplitGivesTheSameEvents) {
    const std::string lf = ": note\nevent: a\ndata: 1\ndata:2\ndata\nid: 7\n\n\ndata:  x: y\n\nevent: none\n\ndata: cut";
    for (const std::string ending : {"\n", "\r\n", "\r"}) {
        std::string text;
        for (char c : lf) text += c == '\n' ? ending : std::string(1, c);
        for (size_t chunk = 1; chunk <= text.size(); ++chunk) {
            sse_parser parser(1000);
            std::vector<std::string> events;
            for (size_t i = 0; i < text.size(); i += chunk) {
                ASSERT_TRUE(parser.feed(text.data() + i, std::min(chunk, text.size() - i),
                    [&](const std::string& type, const std::string& data) { events.push_back(type + "|" + data); }));
            }
            ASSERT_EQ((std::vector<std::string>{"a|1\n2\n", "message| x: y"}), events) << chunk;
        }
    }
    sse_parser small(10);
    EXPECT_FALSE(small.feed("data: 1234567890", 16, [](const std::string&, const std::string&) {}));
}

TEST(SseClientTransport, EndpointsStayOnOurServer) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"/message?s=1", "/message?s=1"}, {"message", "/api/message"}, {"./m", "/api/m"},
        {"../m?x=../y", "/m?x=../y"}, {"../../../m", "/m"}, {"?s=1", "/api/sse?s=1"},
        {"http://other.example:80/m?s=1#f", "/m?s=1"}, {"https://h", "/"}, {"https://h?s=1", "/?s=1"},
        {"//other.example/m", "/m"}, {"/m?next=http://x/y", "/m?next=http://x/y"},
        {"m?u=http://x/y", "/api/m?u=http://x/y"}, {"", ""}, {"/m\x01", ""}};
    for (const auto& [value, expected] : cases) EXPECT_EQ(expected, sse::resolve(value)) << value;
    EXPECT_EQ("/m", sse::resolve("m", "/sse?token=a/b"));
}

TEST(SseClientTransport, RefusedRequestsAreFailures) {
    scripted_server server;
    server.post_status_ = 401;
    {
        sse_client client(server.url());
        EXPECT_FALSE(client.initialize("Test", "1"));
        EXPECT_FALSE(client.is_running());
    }
    server.set([&] { server.post_status_ = 202; });
    sse_client client(server.url());
    ASSERT_TRUE(client.initialize("Test", "1"));
    server.set([&] { server.post_status_ = 500; });
    EXPECT_THROW(client.send_request("echo"), mcp_exception);
    EXPECT_THROW(client.send_notification("x"), mcp_exception);
    EXPECT_FALSE(client.ping());
    server.set([&] { server.post_body_ = R"({"error":{"code":-32602,"message":"no"}})"; });
    try {
        client.send_request("echo");
        FAIL();
    } catch (const mcp_exception& e) {
        EXPECT_EQ(error_code::invalid_params, e.code());
    }
}

TEST(SseClientTransport, RefusedStreamFailsAtOnce) {
    scripted_server server;
    server.stream_status_ = 401;
    const auto start = clock_type::now();
    sse_client client(server.url());
    EXPECT_FALSE(client.initialize("Test", "1"));
    EXPECT_LT(seconds_since(start), 4); // Not the 5 s that a silent server gets.
    EXPECT_EQ(1, server.get(&scripted_server::attempts_));
}

TEST(SseClientTransport, AllHeadersAreSentOnBothConnections) {
    scripted_server server;
    sse_client client(server.url());
    client.set_header("authorization", "old");
    client.set_auth_token("secret");
    client.set_header("X-One", "1");
    client.set_header("X-Two", "2");
    ASSERT_TRUE(client.initialize("Test", "1"));
    for (auto headers : {server.get(&scripted_server::stream_headers_), server.get(&scripted_server::post_headers_)}) {
        EXPECT_EQ("Bearer secret", headers.find("Authorization")->second);
        EXPECT_EQ(1u, headers.count("Authorization"));
        EXPECT_EQ("1", headers.find("X-One")->second);
        EXPECT_EQ("2", headers.find("X-Two")->second);
        EXPECT_EQ(1u, headers.count("Accept"));
    }
}

TEST(SseClientTransport, ErrorShapedResultsAndServerRequestsAreNotConfused) {
    scripted_server server;
    sse_client client(server.url());
    ASSERT_TRUE(client.initialize("Test", "1"));
    const json result = {{"isError", true}, {"error", {{"code", 1}, {"message", "data"}}}};
    EXPECT_EQ(result, client.send_request("echo", result).result);
}

TEST(SseClientTransport, UnknownProtocolVersionIsRefused) {
    scripted_server server;
    server.version_ = "2999-01-01";
    sse_client client(server.url());
    EXPECT_FALSE(client.initialize("Test", "1"));
    server.set([&] { server.version_ = "2024-11-05"; });
    EXPECT_TRUE(client.initialize("Test", "1"));
}

TEST(SseClientTransport, DroppedStreamFailsCallsAndTheNextOneGetsANewSession) {
    scripted_server server;
    sse_client client(server.url());
    sse::set_retry_delay(client, milliseconds(20));
    ASSERT_TRUE(client.initialize("Test", "1"));

    // More drops than the client allows failures in a row.
    for (int i = 2; i <= 9; ++i) {
        const auto start = clock_type::now();
        auto waiting = std::async(std::launch::async, [&] { client.send_request("silent"); });
        const std::string entry = std::to_string(i - 1) + " silent";
        while (server.get(&scripted_server::log_).back() != entry && seconds_since(start) < 5) {
            std::this_thread::sleep_for(milliseconds(1));
        }
        server.drop_stream();
        EXPECT_THROW(waiting.get(), mcp_exception);
        ASSERT_TRUE(client.ping());
        EXPECT_LT(seconds_since(start), 10);

        const auto log = server.get(&scripted_server::log_);
        const std::string session = std::to_string(i);
        ASSERT_GE(log.size(), 3u);
        EXPECT_EQ((std::vector<std::string>{session + " initialize", session + " notifications/initialized",
                                            session + " ping"}),
                  std::vector<std::string>(log.end() - 3, log.end()));
        EXPECT_EQ(i, client.get_server_capabilities()["n"]);
    }
}

TEST(SseClientTransport, ReconnectingToAnUnknownVersionThrowsLikeOtherFailures) {
    scripted_server server;
    sse_client client(server.url());
    sse::set_retry_delay(client, milliseconds(20));
    ASSERT_TRUE(client.initialize("Test", "1"));
    server.set([&] { server.version_ = "2999-01-01"; });
    server.drop_stream();
    while (server.get(&scripted_server::streams_) < 2) std::this_thread::sleep_for(milliseconds(1));
    EXPECT_THROW(client.send_request("echo"), mcp_exception);
}

// Several calls that find a new session must initialize it once.
TEST(SseClientTransport, ConcurrentCallsShareTheNewSession) {
    scripted_server server;
    sse_client client(server.url());
    sse::set_retry_delay(client, milliseconds(20));
    ASSERT_TRUE(client.initialize("Test", "1"));
    server.drop_stream();
    while (server.get(&scripted_server::streams_) < 2) std::this_thread::sleep_for(milliseconds(1));

    std::vector<std::future<bool>> pings;
    for (int i = 0; i < 8; ++i) pings.push_back(std::async(std::launch::async, [&] { return client.ping(); }));
    for (auto& ping : pings) EXPECT_TRUE(ping.get());
    const auto log = server.get(&scripted_server::log_);
    EXPECT_EQ(1, std::count(log.begin(), log.end(), "2 initialize"));
}

TEST(SseClientTransport, GivesUpAndCanStartAgain) {
    scripted_server server;
    sse_client client(server.url());
    sse::set_retry_delay(client, milliseconds(5));
    ASSERT_TRUE(client.initialize("Test", "1"));
    server.set([&] { server.stream_status_ = 503; });
    server.drop_stream();
    const auto start = clock_type::now();
    EXPECT_THROW(client.send_request("echo"), mcp_exception); // Waits, until the client gives up.
    while (client.is_running() && seconds_since(start) < 10) std::this_thread::sleep_for(milliseconds(5));
    EXPECT_FALSE(client.is_running());
    EXPECT_EQ(6, server.get(&scripted_server::attempts_));
    EXPECT_THROW(client.send_request("echo"), mcp_exception);

    server.set([&] { server.stream_status_ = 200; });
    ASSERT_TRUE(client.initialize("Test", "1"));
    ASSERT_TRUE(client.initialize("Test", "1")); // While running.
    EXPECT_TRUE(client.ping());
}

TEST(SseClientTransport, ClosingIsPromptWhateverTheStreamDoes) {
    scripted_server server;
    for (int i = 0; i < 30; ++i) {
        auto client = std::make_unique<sse_client>(server.url());
        ASSERT_TRUE(client->initialize("Test", "1"));
        if (i % 3 == 1) server.drop_stream();
        if (i % 3 == 2) std::this_thread::sleep_for(milliseconds(5));
        const auto start = clock_type::now();
        client.reset();
        EXPECT_LT(seconds_since(start), 2);
    }
}
