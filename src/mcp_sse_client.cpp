/**
 * @file mcp_sse_client.cpp
 * @brief Implementation of the MCP SSE client
 * 
 * This file implements the client-side functionality for the Model Context Protocol using SSE.
 * Follows the 2024-11-05 basic protocol specification.
 */

#include "mcp_sse_client.h"
#include "mcp_sse_parser.h"

#include <algorithm>
#include <stdexcept>

namespace mcp {

namespace {

constexpr int max_failures = 5; // The next one in a row is the last.
constexpr std::chrono::milliseconds connect_limit{5000};

// A stream may be silent for long, so requests' timeout is not for it. This only
// notices a server that is gone without a word.
constexpr int stream_silence_seconds = 300;

// Bounds on what a broken server can make the client do.
constexpr size_t max_event_bytes = 256 * 1024 * 1024;
constexpr size_t max_json_depth = 512;

void set_timeouts(httplib::Client& client, int seconds, int read_seconds) {
    client.set_connection_timeout(seconds, 0);
    client.set_read_timeout(read_seconds, 0);
    client.set_write_timeout(seconds, 0);
}

} // namespace

sse_client::sse_client(const std::string& scheme_host_port, const std::string& sse_endpoint, bool validate_certificates,
    const std::string& ca_cert_path)
    : scheme_host_port_(scheme_host_port), sse_endpoint_(sse_endpoint) {
    init_client(scheme_host_port, validate_certificates, ca_cert_path);
}

sse_client::~sse_client() {
    close_sse_connection();
}


void sse_client::init_client(const std::string& scheme_host_port, bool validate_certificates, const std::string& ca_cert_path) {
    http_client_ = std::make_unique<httplib::Client>(scheme_host_port.c_str());
    sse_client_ = std::make_unique<httplib::Client>(scheme_host_port.c_str());

    #ifdef MCP_SSL
    http_client_->enable_server_certificate_verification(validate_certificates);
    sse_client_->enable_server_certificate_verification(validate_certificates);
    if (!ca_cert_path.empty()) {
        http_client_->set_ca_cert_path(ca_cert_path.c_str());
        sse_client_->set_ca_cert_path(ca_cert_path.c_str());
    }
    #endif
}

bool sse_client::initialize(const std::string& client_name, const std::string& client_version) {
    LOG_INFO("Initializing MCP client...");
    std::lock_guard<std::mutex> init_lock(init_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        client_name_ = client_name;
        client_version_ = client_version;
    }
    try {
        open_sse_connection();
        handshake(wait_for_connection(connect_limit));
        return true;
    } catch (const std::exception& e) {
        LOG_ERROR("Initialization failed: ", e.what());
        close_sse_connection();
        return false;
    }
}

bool sse_client::ping() {
    request req = request::create("ping", {});
    
    try {
        json result = send_jsonrpc(req);
        return result.empty();
    } catch (...) {
        return false;
    }
}

void sse_client::set_auth_token(const std::string& token) {
    set_header("Authorization", "Bearer " + token);
}

void sse_client::set_header(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lock(mutex_);
    default_headers_.erase(key); // Whatever its case.
    default_headers_.emplace(key, value);
}

void sse_client::set_timeout(int timeout_seconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    timeout_seconds_ = timeout_seconds;
}

int sse_client::timeout_seconds() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return timeout_seconds_;
}

httplib::Headers sse_client::request_headers() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return default_headers_;
}

void sse_client::set_capabilities(const json& capabilities) {
    std::lock_guard<std::mutex> lock(mutex_);
    capabilities_ = capabilities;
}

response sse_client::send_request(const std::string& method, const json& params) {
    request req = request::create(method, params);
    json result = send_jsonrpc(req);
    
    response res;
    res.jsonrpc = "2.0";
    res.id = req.id;
    res.result = result;
    
    return res;
}

void sse_client::send_notification(const std::string& method, const json& params) {
    request req = request::create_notification(method, params);
    send_jsonrpc(req);
}

json sse_client::get_server_capabilities() {
    std::lock_guard<std::mutex> lock(mutex_);
    return server_capabilities_;
}

json sse_client::call_tool(const std::string& tool_name, const json& arguments) {
    return send_request("tools/call", {
        {"name", tool_name},
        {"arguments", arguments}
    }).result;
}

std::vector<tool> sse_client::get_tools() {
    std::vector<tool> tools;
    std::string cursor;

    // Follow nextCursor pagination until exhausted
    while (true) {
        json params = json::object();
        if (!cursor.empty()) {
            params["cursor"] = cursor;
        }
        json response_json = send_request("tools/list", params).result;

        json tools_json;
        if (response_json.contains("tools") && response_json["tools"].is_array()) {
            tools_json = response_json["tools"];
        } else if (response_json.is_array()) {
            tools_json = response_json;
        } else {
            break;
        }

        for (const auto& tool_json : tools_json) {
            tool t;
            t.name = tool_json["name"];
            t.description = tool_json["description"];

            if (tool_json.contains("inputSchema")) {
                t.parameters_schema = tool_json["inputSchema"];
            }

            tools.push_back(t);
        }

        // Check for more pages
        if (response_json.contains("nextCursor") && response_json["nextCursor"].is_string()) {
            cursor = response_json["nextCursor"].get<std::string>();
            if (cursor.empty()) break;
        } else {
            break;
        }
    }

    return tools;
}

json sse_client::get_capabilities() {
    std::lock_guard<std::mutex> lock(mutex_);
    return capabilities_;
}

json sse_client::list_resources(const std::string& cursor) {
    json params = json::object();
    if (!cursor.empty()) {
        params["cursor"] = cursor;
    }
    return send_request("resources/list", params).result;
}

json sse_client::read_resource(const std::string& resource_uri) {
    return send_request("resources/read", {
        {"uri", resource_uri}
    }).result;
}

json sse_client::subscribe_to_resource(const std::string& resource_uri) {
    return send_request("resources/subscribe", {
        {"uri", resource_uri}
    }).result;
}

json sse_client::list_resource_templates() {
    return send_request("resources/templates/list").result;
}

void sse_client::open_sse_connection() {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    close_locked(); // Also cleans up after a stream that gave up by itself.

    LOG_INFO("Opening SSE connection to ", scheme_host_port_, sse_endpoint_);
    sse_running_ = true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stream_thread_done_ = false;
    }
    try {
        sse_thread_ = std::make_unique<std::thread>(&sse_client::stream_thread_func, this);
    } catch (...) {
        sse_running_ = false;
        std::lock_guard<std::mutex> lock(mutex_);
        stream_thread_done_ = true;
        throw;
    }
}

void sse_client::close_sse_connection() {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    close_locked();
}

void sse_client::close_locked() {
    sse_running_ = false;
    if (!sse_thread_) {
        return;
    }
    {
        std::unique_lock<std::mutex> lock(mutex_);
        state_cv_.notify_all();
        while (!stream_thread_done_) {
            // Ends a read that is under way. The thread may be about to start
            // one instead, which would not notice, so repeat.
            lock.unlock();
            sse_client_->stop();
            lock.lock();
            state_cv_.wait_for(lock, std::chrono::milliseconds(20), [this] { return stream_thread_done_; });
        }
    }
    sse_thread_->join();
    sse_thread_.reset();
    LOG_INFO("SSE connection closed");
}

void sse_client::stream_thread_func() {
    int failures = 0;
    bool ever_connected = false;
    while (sse_running_) {
        int status = 0;
        try {
            status = run_stream();
        } catch (const std::exception& e) {
            LOG_ERROR("SSE stream failed: ", e.what());
        }

        // The session went with the stream, so its answers can no longer come.
        bool connected;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            connected = connection_.generation != 0;
            connection_ = {};
        }
        pending_.close("SSE connection closed");
        if (!sse_running_) {
            break;
        }

        ever_connected = ever_connected || connected;
        failures = connected ? 1 : failures + 1;
        const bool refused = status / 100 == 4 && status != 408 && status != 429;
        if (failures > max_failures || (refused && !ever_connected)) {
            LOG_ERROR("Giving up on the SSE connection", status ? ", HTTP status " + std::to_string(status) : "");
            break;
        }
        const auto delay = retry_delay_ * (1 << (failures - 1));
        LOG_WARNING("SSE connection ended, will retry in ", delay.count(), " ms");
        std::unique_lock<std::mutex> lock(mutex_);
        state_cv_.wait_for(lock, delay, [this] { return !sse_running_; });
    }

    std::lock_guard<std::mutex> lock(mutex_);
    sse_running_ = false;
    stream_thread_done_ = true;
    state_cv_.notify_all();
}

int sse_client::run_stream() {
    set_timeouts(*sse_client_, timeout_seconds(), stream_silence_seconds);
    auto headers = request_headers();
    if (headers.find("Accept") == headers.end()) {
        headers.emplace("Accept", "text/event-stream");
    }

    int status = 0;
    sse_parser parser(max_event_bytes);
    sse_client_->Get(sse_endpoint_, headers,
        [&](const httplib::Response& res) {
            status = res.status;
            return status / 100 == 2; // Otherwise the body holds no events.
        },
        [&](const char* data, size_t length) {
            const bool fits = parser.feed(data, length, [this](const std::string& type, const std::string& event) {
                handle_event(type, event);
            });
            if (!fits) LOG_ERROR("Closing: the server sent an event that is too large");
            return fits && sse_running_.load();
        });
    return status;
}

void sse_client::handle_event(const std::string& type, const std::string& data) {
    if (type == "endpoint") {
        const auto endpoint = resolve_endpoint(data, sse_endpoint_);
        if (endpoint.empty()) {
            LOG_ERROR("Ignoring an invalid message endpoint");
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        connection_.endpoint = endpoint;
        if (connection_.generation == 0) {
            connection_.generation = pending_.open();
        }
        state_cv_.notify_all();
        return;
    }
    if (type != "message") {
        return; // Such as our server's "heartbeat".
    }
    try {
        if (json_nesting_exceeds(data, max_json_depth)) {
            LOG_WARNING("Ignoring a message nested too deeply");
            return;
        }
        const json message = json::parse(data);
        if (!message.is_object()) {
            LOG_WARNING("Ignoring a message that is not an object");
        } else if (message.contains("method")) {
            // A request's id is the server's own, and may equal one of ours.
            LOG_INFO("Received request/notification: ", message["method"]);
        } else if (!message.contains("id") || !pending_.complete(message)) {
            LOG_WARNING("Received a response that no request is waiting for");
        }
    } catch (const std::exception& e) {
        LOG_ERROR("Failed to handle a message from the server: ", e.what());
    }
}

std::string sse_client::resolve_endpoint(const std::string& value, const std::string& sse_endpoint) {
    if (value.empty() || std::any_of(value.begin(), value.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; })) {
        return {};
    }
    std::string path = value.substr(0, value.find('#'));

    // Drop "scheme://host" or "//host".
    const auto authority = path.find("//");
    if (authority == 0 || (authority != std::string::npos && authority > 0 && path[authority - 1] == ':' &&
                           path.find_first_of("/?") == authority)) {
        const auto rest = path.find_first_of("/?", authority + 2);
        path = rest == std::string::npos ? "/" : path.substr(rest);
        return path[0] == '?' ? "/" + path : path;
    }
    if (!path.empty() && path[0] == '/') {
        return path;
    }
    const std::string base = sse_endpoint.substr(0, sse_endpoint.find('?'));
    if (path.empty() || path[0] == '?') {
        return base + path;
    }
    // Relative to the directory of the SSE endpoint.
    std::string directory = base.substr(0, base.rfind('/') + 1);
    while (true) {
        if (path.compare(0, 2, "./") == 0) {
            path.erase(0, 2);
        } else if (path.compare(0, 3, "../") == 0) {
            path.erase(0, 3);
            if (directory.size() > 1) directory.erase(directory.rfind('/', directory.size() - 2) + 1);
        } else {
            break;
        }
    }
    return (directory.empty() ? "/" : directory) + path;
}

sse_client::connection sse_client::wait_for_connection(std::chrono::milliseconds limit) {
    std::unique_lock<std::mutex> lock(mutex_);
    state_cv_.wait_for(lock, limit, [this] { return !sse_running_ || connection_.generation != 0; });
    if (connection_.generation == 0) {
        throw mcp_exception(error_code::internal_error, sse_running_ ? "Timeout waiting for the SSE connection"
                                                                     : "SSE connection closed");
    }
    return connection_;
}

sse_client::connection sse_client::ready_connection() {
    const std::chrono::seconds limit(timeout_seconds());
    const auto is_ready = [this](const connection& c) {
        std::lock_guard<std::mutex> lock(mutex_);
        return c.generation == initialized_generation_;
    };
    auto current = wait_for_connection(limit);
    if (is_ready(current)) {
        return current;
    }
    std::lock_guard<std::mutex> init_lock(init_mutex_);
    current = wait_for_connection(limit);
    if (!is_ready(current)) {
        LOG_INFO("Initializing a new session after reconnecting");
        handshake(current);
    }
    return current;
}

void sse_client::handshake(const connection& to) {
    json client_info;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        client_info = {{"name", client_name_}, {"version", client_version_}};
    }
    json result = exchange(to, request::create("initialize", {
        {"protocolVersion", MCP_VERSION},
        {"capabilities", get_capabilities()},
        {"clientInfo", client_info}
    }));
    if (!is_usable_server_version(result)) {
        throw mcp_exception(error_code::internal_error,
                            "Unsupported protocol version " + result["protocolVersion"].dump());
    }
    exchange(to, request::create_notification("initialized"));

    std::lock_guard<std::mutex> lock(mutex_);
    server_capabilities_ = result.value("capabilities", json::object());
    initialized_generation_ = to.generation;
}

json sse_client::send_jsonrpc(const request& req) {
    return exchange(ready_connection(), req);
}

json sse_client::exchange(const connection& to, const request& req) {
    const std::string body = req.to_json().dump();
    if (req.is_notification()) {
        post(to, body);
        return json::object();
    }

    // Before sending: the answer can arrive before the POST returns.
    auto answer = pending_.add(req.id, to.generation);
    try {
        post(to, body);
    } catch (...) {
        pending_.forget(req.id);
        throw;
    }
    if (answer.wait_for(std::chrono::seconds(timeout_seconds())) != std::future_status::ready) {
        pending_.forget(req.id);
        throw mcp_exception(error_code::internal_error, "Timeout waiting for SSE response");
    }
    return answer.get();
}

void sse_client::post(const connection& to, const std::string& body) {
    auto headers = request_headers();
    if (headers.find("Accept") == headers.end()) {
        headers.emplace("Accept", "application/json, text/event-stream");
    }
    const int timeout = timeout_seconds();

    std::unique_lock<std::mutex> lock(post_mutex_);
    set_timeouts(*http_client_, timeout, timeout);
    const auto result = http_client_->Post(to.endpoint, headers, body, "application/json");
    lock.unlock();

    if (!result) {
        throw mcp_exception(error_code::internal_error, httplib::to_string(result.error()));
    }
    if (result->status / 100 == 2) {
        return;
    }
    // The body may say more, but the call has failed whatever it holds.
    if (!json_nesting_exceeds(result->body, max_json_depth)) {
        const json reply = json::parse(result->body, nullptr, false);
        const json error = reply.is_object() ? reply.value("error", json()) : json();
        if (error.is_object() && error.contains("code") && error["code"].is_number_integer() &&
            error.contains("message") && error["message"].is_string()) {
            throw mcp_exception(static_cast<error_code>(error["code"].get<int>()), error["message"].get<std::string>());
        }
    }
    throw mcp_exception(error_code::internal_error, "HTTP status " + std::to_string(result->status));
}

bool sse_client::is_running() const {
    return sse_running_;
}

} // namespace mcp
