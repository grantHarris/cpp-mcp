// Tests of stdio_client against stdio_test_server.
#include "mcp_stdio_client.h"

#include <gtest/gtest.h>

#if !defined(_WIN32)

#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

using namespace mcp;
using clock_type = std::chrono::steady_clock;

namespace {

std::string server_command(const std::string& arguments = "") {
    return std::string("\"") + STDIO_TEST_SERVER + "\" " + arguments;
}

double seconds_since(clock_type::time_point start) {
    return std::chrono::duration<double>(clock_type::now() - start).count();
}

std::string temp_path(const std::string& name) {
    return ::testing::TempDir() + "mcp_stdio_" + std::to_string(getpid()) + "_" + name;
}

} // namespace

TEST(StdioClientTest, ConcurrentLargeCallsStayWhole) {
    stdio_client client(server_command());
    ASSERT_TRUE(client.initialize("Test", "1"));
    EXPECT_TRUE(client.get_server_capabilities().contains("tools"));
    // Far more than a pipe holds, so that writes are partial.
    std::vector<std::thread> threads;
    std::atomic<int> good{0};
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 5; ++i) {
                const json params = {{"t", t}, {"i", i}, {"text", std::string(100000, char('a' + t))}};
                if (client.send_request("echo", params).result == params) ++good;
            }
        });
    }
    for (auto& thread : threads) thread.join();
    EXPECT_EQ(40, good);
    EXPECT_TRUE(client.ping());
}

// An answer must find its caller however fast it comes.
TEST(StdioClientTest, FastAnswersAreNotLost) {
    stdio_client client(server_command());
    ASSERT_TRUE(client.initialize("Test", "1"));
    const auto start = clock_type::now();
    for (int i = 0; i < 2000; ++i) ASSERT_EQ(i, client.send_request("echo", {{"i", i}}).result["i"]);
    EXPECT_LT(seconds_since(start), 30);
}

TEST(StdioClientTest, BadCommandsFailAtOnce) {
    const auto start = clock_type::now();
    for (const std::string command : {"no-such-mcp-server --x", "/no/such/server", "", "  ", "\"open", "/tmp"}) {
        stdio_client client(command);
        EXPECT_FALSE(client.initialize("Test", "1")) << command;
        EXPECT_FALSE(client.is_running());
        EXPECT_THROW(client.send_request("ping"), mcp_exception);
    }
    stdio_client gone("true"); // Runs, and exits without a word.
    EXPECT_FALSE(gone.initialize("Test", "1"));
    stdio_client bad_env(server_command(), {{"X", json::array()}});
    EXPECT_FALSE(bad_env.initialize("Test", "1"));
    EXPECT_LT(seconds_since(start), 5);
}

TEST(StdioClientTest, ServerExitFailsCallsAndAllowsARestart) {
    stdio_client client(server_command());
    ASSERT_TRUE(client.initialize("Test", "1"));
    const auto start = clock_type::now();
    auto waiting = std::async(std::launch::async, [&] { client.send_request("silent"); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_THROW(client.send_request("exit"), mcp_exception);
    EXPECT_THROW(waiting.get(), mcp_exception);
    EXPECT_FALSE(client.is_running());
    // Would raise SIGPIPE.
    for (int i = 0; i < 5; ++i) EXPECT_THROW(client.send_notification("x"), mcp_exception);
    EXPECT_LT(seconds_since(start), 5);

    ASSERT_TRUE(client.initialize("Test", "1"));
    EXPECT_TRUE(client.ping());
}

TEST(StdioClientTest, InitializeAgainStartsANewServer) {
    stdio_client client(server_command());
    ASSERT_TRUE(client.initialize("Test", "1"));
    auto waiting = std::async(std::launch::async, [&] { client.send_request("silent"); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ASSERT_TRUE(client.initialize("Test", "1"));
    EXPECT_THROW(waiting.get(), mcp_exception); // The old server had it.
    EXPECT_TRUE(client.ping());

    std::vector<std::future<bool>> several;
    for (int i = 0; i < 4; ++i) {
        several.push_back(std::async(std::launch::async, [&] { return client.initialize("Test", "1"); }));
    }
    for (auto& one : several) EXPECT_TRUE(one.get());
    EXPECT_TRUE(client.ping());
}

// It still holds its output open, so only writing shows that it is no use.
TEST(StdioClientTest, AServerThatClosesItsInputIsNotRunning) {
    stdio_client client(server_command("close_stdin"));
    for (int round = 0; round < 2; ++round) {
        ASSERT_TRUE(client.initialize("Test", "1"));
        const auto start = clock_type::now();
        while (client.is_running() && seconds_since(start) < 10) {
            try {
                client.send_notification("x");
            } catch (const mcp_exception&) {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        EXPECT_FALSE(client.is_running());
        EXPECT_THROW(client.send_request("echo"), mcp_exception);
    }
}

// The server has gone, but the client has not noticed when it writes.
TEST(StdioClientTest, WritingToAnExitedServerIsHarmless) {
    for (int i = 0; i < 20; ++i) {
        stdio_client client(server_command());
        ASSERT_TRUE(client.initialize("Test", "1"));
        auto exits = std::async(std::launch::async, [&] {
            EXPECT_THROW(client.send_request("exit"), mcp_exception);
        });
        try {
            while (true) client.send_notification("x", {{"text", std::string(1000, 'x')}});
        } catch (const mcp_exception&) {
        }
        exits.get();
    }
}

TEST(StdioClientTest, ServerRequestsAreAnsweredAndNotTakenForResponses) {
    stdio_client client(server_command());
    ASSERT_TRUE(client.initialize("Test", "1"));
    const auto replies = client.send_request("ask").result;
    ASSERT_EQ(2u, replies.size());
    EXPECT_EQ(json::object(), replies[0]["result"]);
    EXPECT_EQ(-32601, replies[1]["error"]["code"]);
}

TEST(StdioClientTest, ErrorsAndResultsAreToldApart) {
    stdio_client client(server_command());
    ASSERT_TRUE(client.initialize("Test", "1"));
    const json result = {{"isError", true}, {"error", {{"code", 1}, {"message", "data"}}}};
    EXPECT_EQ(result, client.send_request("echo", result).result);
    try {
        client.send_request("error");
        FAIL();
    } catch (const mcp_exception& e) {
        EXPECT_EQ(error_code::invalid_params, e.code());
        EXPECT_STREQ("no", e.what());
    }
    EXPECT_THROW(client.send_request("bad_error"), mcp_exception);
}

TEST(StdioClientTest, OnlyKnownProtocolVersionsAreAccepted) {
    EXPECT_TRUE(stdio_client(server_command("old")).initialize("Test", "1"));
    EXPECT_FALSE(stdio_client(server_command("future")).initialize("Test", "1"));
}

TEST(StdioClientTest, QuotesPathAndEnvironment) {
    const std::string directory = temp_path("dir");
    const std::string script = directory + "/mcp-stdio-script";
    ASSERT_EQ(0, mkdir(directory.c_str(), 0700));
    // No "#!" line, and found through the PATH that the server gets.
    std::ofstream(script) << "exec '" << STDIO_TEST_SERVER << "' \"$@\"\n";
    chmod(script.c_str(), 0700);

    stdio_client client(R"(mcp-stdio-script mode "a b" 'c "d' e"f g"h "" "i\"j\\k" l\m)",
                        {{"PATH", directory + ":/usr/bin:/bin"}, {"STDIO_TEST", 5000000000}});
    EXPECT_TRUE(client.initialize("Test", "1"));
    if (client.is_running()) {
        const auto info = client.send_request("info").result;
        EXPECT_EQ(json({"a b", "c \"d", "ef gh", "", "i\"j\\k", "l\\m"}), info["args"]);
        EXPECT_EQ("5000000000", info["env"]);
    }
    std::remove(script.c_str());
    rmdir(directory.c_str());
}

TEST(StdioClientTest, QueuedNotificationsArriveBeforeTheClientStops) {
    const std::string path = temp_path("saved");
    {
        stdio_client client(server_command());
        ASSERT_TRUE(client.initialize("Test", "1"));
        for (int i = 0; i < 200; ++i) {
            client.send_notification("notifications/save", {{"path", path}, {"text", std::to_string(i)}});
        }
    }
    std::ifstream file(path);
    std::string line;
    int lines = 0;
    while (std::getline(file, line)) EXPECT_EQ(std::to_string(lines++), line);
    EXPECT_EQ(200, lines);
    std::remove(path.c_str());
}

TEST(StdioClientTest, StoppingIsPromptAndAlwaysEnds) {
    {
        // A later server must not hold an earlier one's pipe open, or that one
        // would never see the end of its input.
        const std::string path = temp_path("ended");
        auto first = std::make_unique<stdio_client>(server_command("mark_end \"" + path + "\""));
        ASSERT_TRUE(first->initialize("Test", "1"));
        stdio_client second(server_command());
        ASSERT_TRUE(second.initialize("Test", "1"));
        first.reset();
        EXPECT_TRUE(std::ifstream(path).good());
        std::remove(path.c_str());
        EXPECT_TRUE(second.ping());
    }
    clock_type::time_point start;
    {
        // Does not read, with more queued than the pipe holds.
        stdio_client client(server_command("deaf"));
        ASSERT_TRUE(client.initialize("Test", "1"));
        client.send_notification("x", {{"text", std::string(1000000, 'x')}});
        start = clock_type::now();
    }
    EXPECT_LT(seconds_since(start), 3);
    {
        stdio_client client(server_command("stubborn"));
        ASSERT_TRUE(client.initialize("Test", "1"));
        start = clock_type::now();
    }
    EXPECT_LT(seconds_since(start), 5);
}

// An application without standard input gets pipes with those numbers.
TEST(StdioClientTest, WorksWithStandardInputClosed) {
    const int saved = dup(STDIN_FILENO);
    close(STDIN_FILENO);
    bool worked = false;
    {
        stdio_client client(server_command());
        worked = client.initialize("Test", "1") && client.ping();
    }
    if (saved != -1) {
        dup2(saved, STDIN_FILENO);
        close(saved);
    }
    EXPECT_TRUE(worked);
}

#endif
