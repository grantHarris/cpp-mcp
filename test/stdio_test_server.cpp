// A stdio MCP server that misbehaves on request, for mcp_stdio_client_test.cpp.
// Usage: stdio_test_server [mode] [more arguments, reported by "info"]
#include "json.hpp"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#if defined(_WIN32)
#include <io.h>
#define STDIN_FILENO 0
#else
#include <unistd.h>
#endif

using json = nlohmann::ordered_json;

static void send_message(const json& message) { std::cout << message.dump() << "\n" << std::flush; }

static json next() {
    std::string line;
    if (!std::getline(std::cin, line)) std::exit(0);
    return json::parse(line);
}

int main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "stubborn") std::signal(SIGTERM, SIG_IGN);
    std::cout << "not json\n[1]\n" << std::flush; // Every client must survive this.

    std::string line;
    while (std::getline(std::cin, line)) {
        const json message = json::parse(line);
        const auto method = message.value("method", std::string());
        const json id = message.value("id", json());
        const json params = message.value("params", json::object());
        const auto answer = [&](const json& result) { send_message({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}); };
        const auto fail = [&](const json& error) { send_message({{"jsonrpc", "2.0"}, {"id", id}, {"error", error}}); };

        if (method == "initialize") {
            answer({{"protocolVersion", mode == "future" ? "2999-01-01" : mode == "old" ? "2024-11-05" : "2025-11-25"},
                    {"capabilities", {{"tools", json::object()}}}});
            if (mode == "close_stdin") {
                close(STDIN_FILENO);
                std::this_thread::sleep_for(std::chrono::minutes(5));
            }
            if (mode == "deaf") std::this_thread::sleep_for(std::chrono::minutes(5));
        } else if (method == "ping") {
            answer(json::object());
        } else if (method == "echo") {
            answer(params);
        } else if (method == "exit") {
            return 3;
        } else if (method == "silent") {
        } else if (method == "bad_error") {
            fail({{"code", "x"}, {"message", 5}});
        } else if (method == "error") {
            fail({{"code", -32602}, {"message", "no"}});
        } else if (method == "ask") {
            // Requests of our own, with the id that the client is waiting on.
            json replies = json::array();
            for (const char* ours : {"ping", "sampling/createMessage"}) {
                send_message({{"jsonrpc", "2.0"}, {"id", id}, {"method", ours}});
                replies.push_back(next());
            }
            answer(replies);
        } else if (method == "info") {
            json args = json::array();
            for (int i = 2; i < argc; ++i) args.push_back(argv[i]);
            const char* value = std::getenv("STDIO_TEST");
            answer({{"args", args}, {"env", value ? value : ""}});
        } else if (method == "notifications/save") {
            std::ofstream(params["path"].get<std::string>(), std::ios::app) << params["text"].get<std::string>() << "\n";
        }
    }
    if (mode == "mark_end") std::ofstream(argv[2]) << "ended\n";
    if (mode == "stubborn") std::this_thread::sleep_for(std::chrono::minutes(5));
}
