/**
 * @file stdio_server_example.cpp
 * @brief Example MCP server using the stdio transport
 *
 * Communicates via newline-delimited JSON-RPC on stdin/stdout so it can be
 * launched directly by MCP hosts (Claude Desktop, Cursor, mcp::stdio_client).
 * All diagnostic logging goes to stderr so stdout stays pure JSON-RPC.
 */

#include "mcp_server.h"
#include "mcp_tool.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace {

mcp::json get_time_handler(const mcp::json&, const mcp::request_context&) {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &t);
#else
    localtime_r(&t, &tm_buf);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm_buf, "%Y-%m-%d %H:%M:%S");
    return mcp::json::array({{{"type", "text"}, {"text", oss.str()}}});
}

mcp::json echo_handler(const mcp::json& params, const mcp::request_context&) {
    std::string text = params.at("text").get<std::string>();
    if (params.value("uppercase", false)) {
        std::transform(text.begin(), text.end(), text.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    }
    if (params.value("reverse", false)) {
        std::reverse(text.begin(), text.end());
    }
    return mcp::json::array({{{"type", "text"}, {"text", text}}});
}

mcp::tool_result calculator_handler(const mcp::json& params, const mcp::request_context&) {
    const std::string op = params.at("operation").get<std::string>();
    const double a = params.at("a").get<double>();
    const double b = params.at("b").get<double>();

    mcp::tool_result res;
    double value = 0.0;
    if (op == "add") {
        value = a + b;
    } else if (op == "subtract") {
        value = a - b;
    } else if (op == "multiply") {
        value = a * b;
    } else if (op == "divide") {
        if (b == 0.0) {
            res.is_error = true;
            res.content = mcp::json::array({{{"type", "text"}, {"text", "Division by zero"}}});
            return res;
        }
        value = a / b;
    } else {
        res.is_error = true;
        res.content = mcp::json::array({{{"type", "text"}, {"text", "Unknown operation: " + op}}});
        return res;
    }
    res.structured_content = {{"result", value}};
    return res;
}

} // namespace

int main() {
    mcp::server::configuration conf;
    mcp::server server(conf);
    server.set_server_info("StdioExampleServer", "1.0.0");
    server.set_capabilities({
        {"tools", mcp::json::object()},
        {"prompts", mcp::json::object()},
        {"logging", mcp::json::object()}
    });

    server.register_tool(
        mcp::tool_builder("get_time").with_description("Get the current local time").build(),
        get_time_handler);

    server.register_tool(
        mcp::tool_builder("echo")
            .with_description("Echo input with optional transformations")
            .with_string_param("text", "Text to echo", true)
            .with_boolean_param("uppercase", "Convert to uppercase", false)
            .with_boolean_param("reverse", "Reverse the text", false)
            .build(),
        echo_handler);

    server.register_tool(
        mcp::tool_builder("calculator")
            .with_description("Perform basic arithmetic")
            .with_string_param("operation", "One of: add, subtract, multiply, divide", true)
            .with_number_param("a", "First operand", true)
            .with_number_param("b", "Second operand", true)
            .with_output_schema({
                {"type", "object"},
                {"properties", {{"result", {{"type", "number"}}}}},
                {"required", {"result"}}
            })
            .build(),
        calculator_handler);

    mcp::prompt greet;
    greet.name = "greet";
    greet.description = "Generate a greeting prompt";
    greet.arguments = {{"name", "Who to greet", true}};
    server.register_prompt(greet, [](const mcp::json& args, const mcp::request_context&) -> mcp::json {
        const std::string name = args.value("name", "World");
        return {
            {"description", "Greeting for " + name},
            {"messages", mcp::json::array({
                {{"role", "user"}, {"content", {{"type", "text"}, {"text", "Please greet " + name + "."}}}}
            })}
        };
    });

    // Always write diagnostics to stderr — stdout carries JSON-RPC only.
    std::cerr << "Starting StdioExampleServer over stdio..." << std::endl;
    server.start_stdio();
    return 0;
}
