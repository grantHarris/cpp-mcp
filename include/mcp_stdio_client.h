/**
 * @file mcp_stdio_client.h
 * @brief MCP Stdio Client implementation
 * 
 * This file implements the client-side functionality for the Model Context Protocol
 * using standard input/output (stdio) as the transport mechanism.
 * Follows the 2025-03-26 protocol specification.
 */

#ifndef MCP_STDIO_CLIENT_H
#define MCP_STDIO_CLIENT_H

#include "mcp_client.h"
#include "mcp_message.h"
#include "mcp_tool.h"
#include "mcp_logger.h"
#include "mcp_pending_calls.h"

#include <chrono>
#include <deque>
#include <optional>
#include <string>
#include <map>
#include <vector>
#include <memory>
#include <mutex>
#include <functional>
#include <atomic>
#include <condition_variable>
#include <future>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace mcp {

/**
 * @class stdio_client
 * @brief Client for connecting to MCP servers using stdio transport
 * 
 * The stdio_client class provides functionality to connect to MCP servers
 * by spawning a separate process and communicating via standard input/output.
 */
class stdio_client : public client {
public:
    /**
     * @brief Constructor
     * @param command The command to execute to start the server. Quote a word
     *                that contains spaces with "..." or '...'. No shell runs,
     *                except cmd.exe on Windows, which gets the command as it is.
     * @param env_vars Optional environment variables to set for the server process
     * @param capabilities The capabilities of the client
     */
    stdio_client(const std::string& command, 
                 const json& env_vars = json::object(),
                 const json& capabilities = json::object());

    /**
     * @brief Destructor
     */
    ~stdio_client() override;
    
    /**
     * @brief Set environment variables for the server process
     * @param env_vars JSON object containing environment variables (key: variable name, value: variable value)
     * @note This must be called before initialize()
     */
    void set_environment_variables(const json& env_vars);
    
    /**
     * @brief Initialize the connection with the server
     * @param client_name The name of the client
     * @param client_version The version of the client
     * @return True if initialization was successful
     */
    bool initialize(const std::string& client_name, const std::string& client_version) override;

    /**
     * @brief Ping request
     * @return True if the server is alive
     */
    bool ping() override;
    
    /**
     * @brief Set client capabilities
     * @param capabilities The capabilities of the client
     */
    void set_capabilities(const json& capabilities) override;
    
    /**
     * @brief Send a request and wait for a response
     * @param method The method to call
     * @param params The parameters to pass
     * @return The response
     * @throws mcp_exception on error
     */
    response send_request(const std::string& method, const json& params = json::object()) override;
    
    /**
     * @brief Send a notification (no response expected)
     * @param method The method to call
     * @param params The parameters to pass
     * @throws mcp_exception on error
     */
    void send_notification(const std::string& method, const json& params = json::object()) override;
    
    /**
     * @brief Get server capabilities
     * @return The server capabilities
     * @throws mcp_exception on error
     */
    json get_server_capabilities() override;
    
    /**
     * @brief Call a tool
     * @param tool_name The name of the tool to call
     * @param arguments The arguments to pass to the tool
     * @return The result of the tool call
     * @throws mcp_exception on error
     */
    json call_tool(const std::string& tool_name, const json& arguments = json::object()) override;
    
    /**
     * @brief Get available tools
     * @return List of available tools
     * @throws mcp_exception on error
     */
    std::vector<tool> get_tools() override;
    
    /**
     * @brief Get client capabilities
     * @return The client capabilities
     */
    json get_capabilities() override;

    /**
     * @brief List available resources
     * @param cursor Optional cursor for pagination
     * @return List of resources
     */
    json list_resources(const std::string& cursor = "") override;

    /**
     * @brief Read a resource
     * @param resource_uri The URI of the resource
     * @return The resource content
     */
    json read_resource(const std::string& resource_uri) override;

    /**
     * @brief Subscribe to resource changes
     * @param resource_uri The URI of the resource
     * @return Subscription result
     */
    json subscribe_to_resource(const std::string& resource_uri) override;

    /**
     * @brief List resource templates
     * @return List of resource templates
     */
    json list_resource_templates() override;

    /**
     * @brief Check if the server process is running
     * @return True if the server process is running
     */
    bool is_running() const override;

private:
    // One message for the server's stdin. The id is null unless a caller waits.
    struct outgoing {
        std::string text;
        json id;
    };

    // Start the server process and the two threads that serve its pipes.
    bool start_server_process();

    // The platform's part of that: sets the process and pipe members.
    bool spawn_server_process();

    // Stop the process, or clean up after one that exited. Safe to repeat.
    void stop_server_process();
    void stop_locked();

    // Wait for the process to exit, ending it if it does not. Reaps it.
    void end_process();

    // Queue a message for the writer thread. Never blocks on the pipe.
    void send_message(const json& message, const json& id = nullptr);

    // Sole user of the server's stdin, which it closes when it ends.
    void write_thread_func();
    bool write_to_server(const std::string& text);
    bool should_stop_writing();

    // Sole user of the server's stdout.
    void read_thread_func();
    void handle_line(const std::string& line);

    // Send JSON-RPC request
    json send_jsonrpc(const request& req);

    // Server command
    std::string command_;

    // One initialize() at a time; taken before lifecycle_mutex_
    std::mutex init_mutex_;

    // Serializes starting and stopping
    std::mutex lifecycle_mutex_;

#if defined(_WIN32)
    HANDLE process_handle_ = NULL;
    HANDLE process_job_ = NULL;
    HANDLE server_stdin_ = NULL;
    HANDLE server_stdout_ = NULL;
    std::atomic<DWORD> write_thread_id_{0};
#else
    int process_id_ = -1;
    int server_stdin_ = -1;
    int server_stdout_ = -1;
#endif

    std::unique_ptr<std::thread> read_thread_;
    std::unique_ptr<std::thread> write_thread_;

    // True while requests can be sent and answered
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_reading_{false};

    // Everything the writer thread shares, under write_mutex_
    std::mutex write_mutex_;
    std::condition_variable write_cv_;
    std::deque<outgoing> outbox_;
    size_t outbox_bytes_ = 0;
    bool accept_writes_ = false;
    bool write_thread_done_ = true;
    // When set, the writer sends what is queued until then, and ends.
    std::optional<std::chrono::steady_clock::time_point> write_deadline_;

    pending_calls pending_;

    // Client capabilities
    json capabilities_;

    // Server capabilities
    json server_capabilities_;

    // Guards the two above and env_vars_
    mutable std::mutex mutex_;

    // Environment variables
    json env_vars_;
};

} // namespace mcp

#endif // MCP_STDIO_CLIENT_H 