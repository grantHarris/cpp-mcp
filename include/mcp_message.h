/**
 * @file mcp_message.h
 * @brief Core definitions for the Model Context Protocol (MCP) framework
 *
 * This file contains the core structures and definitions for the MCP protocol.
 * Implements the 2025-03-26 protocol specification.
 */

#ifndef MCP_MESSAGE_H
#define MCP_MESSAGE_H

#include <atomic>
#include <algorithm>
#include <string>
#include <vector>
#include <map>
#include <functional>
#include <memory>
#include <stdexcept>

// Include the JSON library for parsing and generating JSON
#include "json.hpp"

namespace mcp {

// Use the nlohmann json library
using json = nlohmann::ordered_json;

// Latest MCP protocol version this implementation supports.
constexpr const char* LATEST_MCP_VERSION = "2025-11-25";

// All MCP protocol versions accepted during initialize negotiation,
// newest-first. Order is significant for negotiation logging only.
inline const std::vector<std::string>& supported_mcp_versions() {
    static const std::vector<std::string> versions = {
        "2025-11-25",
        "2025-06-18",
        "2025-03-26",
    };
    return versions;
}

inline bool is_supported_version(const std::string& version) {
    if (version.empty()) return false;
    const auto& v = supported_mcp_versions();
    return std::find(v.begin(), v.end(), version) != v.end();
}

// Whether a client can go on after this answer to its initialize request. It
// takes 2024-11-05 too, which differs in nothing the clients use, and a server
// that leaves the version out.
inline bool is_usable_server_version(const json& initialize_result) {
    const auto version = initialize_result.find("protocolVersion");
    return version == initialize_result.end() || !version->is_string() ||
           *version == "2024-11-05" || is_supported_version(version->get<std::string>());
}

// True when JSON text nests objects and arrays deeper than `limit` levels.
// It scans the bytes once and parses nothing, so a server can refuse such text
// before json::parse: nlohmann's copy and dump recurse once per level, and a
// few KB nested a few thousand deep end a worker thread's stack. Brackets
// inside strings do not count; malformed text is left for the parser to
// refuse.
inline bool json_nesting_exceeds(const std::string& text, size_t limit) {
    size_t depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (const char c : text) {
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_string = false;
            }
        } else if (c == '"') {
            in_string = true;
        } else if (c == '[' || c == '{') {
            if (++depth > limit) return true;
        } else if ((c == ']' || c == '}') && depth > 0) {
            --depth;
        }
    }
    return false;
}

// Backward-compat alias. Prefer LATEST_MCP_VERSION in new code.
constexpr const char* MCP_VERSION = LATEST_MCP_VERSION;

// MCP error codes (JSON-RPC 2.0 standard codes)
enum class error_code {
    parse_error = -32700,           // Invalid JSON
    invalid_request = -32600,       // Invalid Request object
    method_not_found = -32601,      // Method not found
    invalid_params = -32602,        // Invalid method parameters
    internal_error = -32603,        // Internal JSON-RPC error
    server_error_start = -32000,    // Server error start
    server_error_end = -32099       // Server error end
};

// MCP exception class
class mcp_exception : public std::runtime_error {
public:
    mcp_exception(error_code code, const std::string& message)
        : std::runtime_error(message), code_(code) {}

    error_code code() const { return code_; }

private:
    error_code code_;
};

// JSON-RPC 2.0 Request
struct request {
    std::string jsonrpc = "2.0";
    json id;
    std::string method;
    json params;
    
    // Create a request
    static request create(const std::string& method, const json& params = json::object()) {
        request req;
        req.jsonrpc = "2.0";
        req.id = generate_id();
        req.method = method;
        req.params = params;
        return req;
    }
    
    // Create a request with a specific ID
    static request create_with_id(const json& id, const std::string& method, const json& params = json::object()) {
        request req;
        req.jsonrpc = "2.0";
        req.id = id;
        req.method = method;
        req.params = params;
        return req;
    }
    
    // Create a notification (no response expected)
    static request create_notification(const std::string& method, const json& params = json::object()) {
        request req;
        req.jsonrpc = "2.0";
        req.id = nullptr;
        const std::string prefix = "notifications/";
        req.method = method.compare(0, prefix.size(), prefix) == 0 ? method : prefix + method;
        req.params = params;
        return req;
    }
    
    // Check if this is a notification
    bool is_notification() const {
        return id.is_null();
    }
    
    // Convert to JSON
    json to_json() const {
        json j = {
            {"jsonrpc", jsonrpc},
            {"method", method}
        };
        
        if (!params.empty()) {
            j["params"] = params;
        }
        
        if (!is_notification()) {
            j["id"] = id;
        }
        
        return j;
    }

    static request from_json(const json& j) {
        request req;
        req.jsonrpc = j.value("jsonrpc", "2.0");
        req.id = j.contains("id") ? j["id"] : json(nullptr);
        req.method = j.value("method", "");
        req.params = j.contains("params") ? j["params"] : json::object();
        return req;
    }
    
private:
    // Generate a unique ID
    static json generate_id() {
        static std::atomic<int> next_id{1};
        return next_id++;
    }
};

// JSON-RPC 2.0 Response
struct response {
    std::string jsonrpc = "2.0";
    json id;
    json result;
    json error;
    
    // Create a success response
    static response create_success(const json& req_id, const json& result_data = json::object()) {
        response res;
        res.jsonrpc = "2.0";
        res.id = req_id;
        res.result = result_data;
        return res;
    }
    
    // Create an error response
    static response create_error(const json& req_id, error_code code, const std::string& message, const json& data = json::object()) {
        response res;
        res.jsonrpc = "2.0";
        res.id = req_id;
        res.error = {
            {"code", static_cast<int>(code)},
            {"message", message}
        };
        
        if (!data.empty()) {
            res.error["data"] = data;
        }
        
        return res;
    }
    
    // Check if this is an error response
    bool is_error() const {
        return !error.empty();
    }
    
    // Convert to JSON
    json to_json() const {
        json j = {
            {"jsonrpc", jsonrpc},
            {"id", id}
        };
        
        if (is_error()) {
            j["error"] = error;
        } else {
            j["result"] = result;
        }
        
        return j;
    }

    static response from_json(const json& j) {
        response res;
        res.jsonrpc = j.value("jsonrpc", "2.0");
        res.id = j.contains("id") ? j["id"] : json(nullptr);
        if (j.contains("result")) res.result = j["result"];
        if (j.contains("error")) res.error = j["error"];
        return res;
    }
};

} // namespace mcp

#endif // MCP_MESSAGE_H