/**
 * @file mcp_server.h
 * @brief MCP Server implementation
 *
 * This file implements the server-side functionality for the Model Context Protocol.
 * Supports both 2025-03-26 Streamable HTTP and 2024-11-05 HTTP+SSE transports.
 */

#ifndef MCP_SERVER_H
#define MCP_SERVER_H

#include "mcp_message.h"
#include "mcp_resource.h"
#include "mcp_tool.h"
#include "mcp_thread_pool.h"
#include "mcp_logger.h"

// Include the HTTP library
#include "httplib.h"

#include <algorithm>
#include <iosfwd>
#include <string>
#include <map>
#include <set>
#include <vector>
#include <memory>
#include <mutex>
#include <thread>
#include <functional>
#include <chrono>
#include <condition_variable>
#include <future>
#include <atomic>
#include <deque>
#include <optional>
#include <utility>

// How often a waiting SSE stream checks whether its client has gone away.
#ifndef MCP_SSE_PEER_CHECK_MS
#define MCP_SSE_PEER_CHECK_MS 250
#endif


namespace mcp {

// One shared empty object, so that a default costs no allocation per request.
inline const std::shared_ptr<const json>& no_capabilities() {
    static const auto empty = std::make_shared<const json>(json::object());
    return empty;
}

/**
 * @brief Everything a handler may want to know about the request it is serving.
 *
 * Today all of it is derived from the transport session that initialize() set
 * up. MCP 2026-07-28 removes sessions and moves the same facts into each
 * request's params._meta; handlers written against request_context keep working
 * unchanged when that path is added, because nothing here promises a session.
 *
 * session_id is the legacy transport handle and is empty when a request arrives
 * without one. Treat it as an opaque key for correlating later pushes (send_log,
 * send_progress) with the request that asked for them, not as an identity.
 */
struct request_context {
    std::string session_id;
    std::string protocol_version;
    std::string client_name;
    std::string client_version;
    // Never null. Shared with the session, because the client chooses its size:
    // copying it for each request would let one client slow down all others.
    std::shared_ptr<const json> client_capabilities = no_capabilities();
    // The level in effect when the request arrived. Empty means the client asked
    // for no log messages, and send_log(ctx, ...) then sends nothing.
    std::optional<std::string> log_level;
    std::string remote_addr;
    json request_id;
    json meta = json::object();

    bool has_session() const { return !session_id.empty(); }
};

// Context-aware handler signatures. Prefer these for new code.
using context_method_handler = std::function<json(const json&, const request_context&)>;
using context_tool_handler = context_method_handler;
using context_prompt_handler = context_method_handler;

// Legacy (params, session_id) signatures. Still accepted everywhere; they are
// adapted onto the context form at registration.
using method_handler = std::function<json(const json&, const std::string&)>;
using tool_handler = method_handler;

// Selects the request_context overloads of register_*. A callable that fits
// both forms (a generic lambda, a std::bind that drops the argument, nullptr)
// keeps its legacy meaning, so spell out const request_context& to get a
// context. The legacy test comes first and short-circuits: a generic lambda's
// body is never instantiated with a type it was not written for.
template <typename F>
using enable_if_context_handler = std::enable_if_t<
    std::conjunction_v<std::negation<std::is_convertible<F, method_handler>>,
                       std::is_convertible<F, context_method_handler>>,
    int>;

// A tool handler that returns a whole tool_result instead of just its content.
using result_tool_handler = std::function<tool_result(const json&, const request_context&)>;

template <typename F>
using enable_if_result_handler = std::enable_if_t<
    std::conjunction_v<std::negation<std::is_convertible<F, tool_handler>>,
                       std::negation<std::is_convertible<F, context_tool_handler>>,
                       std::is_convertible<F, result_tool_handler>>,
    int>;
using notification_handler = std::function<void(const json&, const std::string&)>;
using auth_handler = std::function<bool(const std::string&, const std::string&)>;

enum class auth_status {
    authorized,
    unauthorized,
    forbidden
};

struct auth_result {
    auth_status status{auth_status::unauthorized};
    std::string error;
    std::string scope;

    static auth_result allow() {
        return {auth_status::authorized, "", ""};
    }

    static auth_result reject(std::string error = "invalid_token") {
        return {auth_status::unauthorized, std::move(error), ""};
    }

    static auth_result insufficient_scope(std::string required_scope) {
        return {auth_status::forbidden, "insufficient_scope", std::move(required_scope)};
    }
};

using detailed_auth_handler =
    std::function<auth_result(const std::string&, const std::string&)>;
// Called once for each registered cleanup hook when a session closes. The
// argument is the closing session id; the registration key identifies the hook
// itself and is never substituted for the session id.
using session_cleanup_handler = std::function<void(const std::string&)>;

// Called once per session, after initialize has recorded the client's identity.
// The counterpart to session_cleanup_handler: between the two, a host can track
// exactly which clients are attached without polling get_sessions().
using session_open_handler = std::function<void(const std::string&)>;

/**
 * @brief What is known about one connected client.
 *
 * clientInfo is the only identity a client volunteers, and it arrives once at
 * initialize. Retaining it is what lets a server operator tell their own tooling
 * apart from something they did not start.
 */
struct session_info {
    std::string session_id;
    std::string client_name;
    std::string client_version;
    std::string remote_addr;
    std::string protocol_version;
    // Never null. Shared, so that snapshots do not copy it under the server lock.
    std::shared_ptr<const json> client_capabilities = no_capabilities();
    int64_t connected_at_unix = 0;
    int64_t last_seen_unix = 0;
    uint64_t tool_call_count = 0;
};

/**
 * @brief Prompt argument definition
 */
struct prompt_argument {
    std::string name;
    std::string description;
    bool required = false;
};

/**
 * @brief Prompt definition per MCP spec
 */
struct prompt {
    std::string name;
    std::string description;
    std::vector<prompt_argument> arguments;

    json to_json() const {
        json j = {{"name", name}};
        if (!description.empty()) j["description"] = description;
        if (!arguments.empty()) {
            json args = json::array();
            for (const auto& arg : arguments) {
                json a = {{"name", arg.name}};
                if (!arg.description.empty()) a["description"] = arg.description;
                if (arg.required) a["required"] = true;
                args.push_back(a);
            }
            j["arguments"] = args;
        }
        return j;
    }
};

using prompt_handler = std::function<json(const json& arguments, const std::string& session_id)>;

class event_dispatcher {
public:
    // Bound on queued-but-unsent events. The queue holds events while the SSE
    // consumer is between wait_event() calls. Heartbeats every 5s + occasional
    // tool responses won't approach this — but if the consumer truly stalls
    // (slow socket, dead connection), bounding prevents unbounded growth.
    static constexpr size_t MAX_QUEUED_EVENTS = 256;

    event_dispatcher() = default;

    ~event_dispatcher() {
        close();
    }

    // Streamable HTTP GET streams are reconnectable: a disconnect ends that
    // stream, not the session. Each GET attaches a new stream that supersedes
    // the older ones, so a stale stream whose peer vanished without a FIN
    // cannot take events meant for the client's reconnected stream.
    uint64_t attach_stream() {
        std::lock_guard<std::mutex> lk(m_);
        cv_.notify_all();
        return ++stream_;
    }

    // stream 0 is a legacy SSE stream, which is the session itself: a
    // disconnect closes the dispatcher. Any other value is from attach_stream().
    bool wait_event(
        httplib::DataSink* sink,
        const std::chrono::milliseconds& timeout = std::chrono::milliseconds(MCP_SSE_KEEPALIVE_MS),
        uint64_t stream = 0) {
        if (!sink || closed_.load(std::memory_order_acquire)) {
            return false;
        }
        const bool reconnectable = stream != 0;
        const auto superseded = [&] { return reconnectable && stream != stream_; };

        std::string message_copy;
        bool keepalive = false;
        {
            std::unique_lock<std::mutex> lk(m_);

            if (closed_.load(std::memory_order_acquire)) {
                return false;
            }

            // Predicate is now "queue has data or we're shutting down" rather
            // than "id counter == captured snapshot". The old strict-equality
            // predicate was racy: if two send_event() calls fired between
            // consume cycles, cid_ skipped past the consumer's snapshot and
            // the consumer waited forever for a value that would never come,
            // while the second message also overwrote the first in the
            // single-slot message_ buffer (so the first event was lost).
            // Wait in short slices and check the peer between them. A client
            // that disconnects is otherwise noticed only by the next write
            // (the ~5 s heartbeat), and until then its session holds one of
            // the max_sessions slots, so a few reconnecting clients can lock
            // everyone else out with 503s.
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            bool result = false;
            while (true) {
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now());
                const auto slice = std::min(
                    remaining, std::chrono::milliseconds(MCP_SSE_PEER_CHECK_MS));
                result = cv_.wait_for(lk, std::max(slice, std::chrono::milliseconds(0)), [&] {
                    return !queue_.empty() || closed_.load(std::memory_order_acquire) ||
                           superseded();
                });
                if (result || closed_.load(std::memory_order_acquire) ||
                    std::chrono::steady_clock::now() >= deadline) {
                    break;
                }
                if (sink->is_writable) {
                    lk.unlock();
                    const bool alive = sink->is_writable();
                    lk.lock();
                    if (!alive) {
                        if (!reconnectable) {
                            close_locked();
                        }
                        return false;
                    }
                }
                // A connected stream is session activity. Otherwise a session
                // whose only traffic is a GET waiting out a keepalive as long as
                // the session timeout expires under the client.
                last_activity_ = std::chrono::steady_clock::now();
            }

            if (closed_.load(std::memory_order_acquire) || superseded()) {
                return false;
            }

            if (!result) {
                // Timeout — send an SSE keepalive comment to detect broken
                // connections and keep intermediaries from closing the stream.
                // Written below, without the lock: a slow client must not hold
                // up those who send to it.
                keepalive = true;
                message_copy = ":\n\n";
            }

            // Pop exactly one event per wait_event call. The chunked content
            // provider loops, so multiple queued events drain across
            // successive calls in FIFO order.
            if (keepalive) {
                // Nothing to take from the queue.
            } else if (!queue_.empty()) {
                message_copy = std::move(queue_.front());
                queue_.pop_front();
            } else {
                // closed_ was the signal; handled above.
                return true;
            }
        }

        bool written = false;
        try {
            written = sink->write(message_copy.data(), message_copy.size());
        } catch (...) {
        }
        if (written) {
            return true;
        }
        if (!reconnectable) {
            close();
            return false;
        }
        if (keepalive) {
            return false;
        }
        // The event was popped for a stream that just died. Put it back for
        // the client's next stream instead of losing it.
        std::lock_guard<std::mutex> lk(m_);
        queue_.push_front(std::move(message_copy));
        cv_.notify_all();
        return false;
    }

    bool send_event(const std::string& message) {
        return enqueue(message, false, false);
    }

    // For "something changed" events, where one that is still queued already
    // says it. past_limit queues it even when the queue is full; use that only
    // for a fixed set of messages, which keeps the queue bounded.
    bool send_event_once(const std::string& message, bool past_limit = false) {
        return enqueue(message, true, past_limit);
    }

    void close() {
        // Change the predicate under the waiter's mutex to avoid a lost wakeup
        // between checking closed_ and entering condition_variable::wait.
        std::lock_guard<std::mutex> lock(m_);
        close_locked();
    }

    bool is_closed() const {
        return closed_.load(std::memory_order_acquire);
    }

    // Sleep for up to `timeout`, returning early if close() is called.
    // Returns true if dispatcher was closed during the wait, false on timeout.
    bool wait_for_close(const std::chrono::milliseconds& timeout) {
        std::unique_lock<std::mutex> lk(m_);
        return cv_.wait_for(lk, timeout, [this] {
            return closed_.load(std::memory_order_acquire);
        });
    }
    
    // Get the last activity time
    std::chrono::steady_clock::time_point last_activity() const {
        std::lock_guard<std::mutex> lk(m_);
        return last_activity_;
    }
    
    // Update the activity time (when sending or receiving a message)
    void update_activity() {
        std::lock_guard<std::mutex> lk(m_);
        last_activity_ = std::chrono::steady_clock::now();
    }

private:
    bool enqueue(const std::string& message, bool once, bool past_limit) {
        if (closed_.load(std::memory_order_acquire) || message.empty()) {
            return false;
        }

        try {
            std::lock_guard<std::mutex> lk(m_);

            if (closed_.load(std::memory_order_acquire)) {
                return false;
            }

            if (once && std::find(queue_.begin(), queue_.end(), message) != queue_.end()) {
                return true;
            }

            // Drop on overflow. Returning false signals the caller (heartbeat
            // loop / tool response thread) that the connection is wedged so
            // they can decide whether to close it. Silently dropping would
            // mask a stuck consumer.
            if (!past_limit && queue_.size() >= MAX_QUEUED_EVENTS) {
                return false;
            }

            queue_.push_back(message);
            // notify_all — multiple threads may wait on cv_ (wait_event +
            // wait_for_close) with different predicates. notify_one could
            // wake the "wrong" thread (e.g. a heartbeat sleeper), which
            // sees its predicate is still false and goes back to sleep,
            // starving the thread that actually needed the signal.
            cv_.notify_all();
            return true;
        } catch (...) {
            return false;
        }
    }

    void close_locked() {
        if (!closed_.exchange(true, std::memory_order_release)) {
            cv_.notify_all();
        }
    }
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    uint64_t stream_ = 0;
    std::atomic<bool> closed_{false};
    std::chrono::steady_clock::time_point last_activity_{std::chrono::steady_clock::now()};
};

/**
 * @class server
 * @brief Main MCP server class
 * 
 * The server class implements an HTTP server that handles JSON-RPC requests
 * according to the Model Context Protocol specification.
 */
class server {
public:

    /**
     * @struct configuration
     * @brief Configuration settings for the server.
     *
     * This struct holds all configurable parameters for the server, including
     * network bindings, identification, and endpoint paths. If SSL is enabled,
     * it also includes paths to the server certificate and private key.
     */
    struct configuration {
        /** Host to bind to (e.g., "localhost", "0.0.0.0") */
        std::string host{ "localhost" };

        /** Port to listen on */
        int port{ 8080 };

        /** Server name */
        std::string name{ "MCP Server" };

        /** Server version */
        std::string version{ "0.0.1" };

        /** SSE endpoint path */
        std::string sse_endpoint{ "/sse" };

        /** Message endpoint path (legacy HTTP+SSE transport) */
        std::string msg_endpoint{ "/message" };

        /** Streamable HTTP endpoint path (2025-03-26 transport) */
        std::string mcp_endpoint{ "/mcp" };

        /** Most threads for the legacy transport's handler tasks. They start on demand. */
        unsigned int threadpool_size{ std::thread::hardware_concurrency() };

        /** Maximum queued MCP handler tasks (0 = unlimited) */
        size_t max_queued_tasks{ 1024 };

        /**
         * Most threads for HTTP connections. They start on demand, and one
         * that has no work for 10 s ends. Each active
         * SSE stream parks ONE httplib worker for its entire lifetime
         * (the chunked content provider blocks in wait_event). Httplib's own
         * default is max(8, hardware_concurrency()-1), which is too tight for
         * MCP: an embedded device with 4 cores gets 8 workers, and a single
         * client with multiple subscriptions can park most of them, leaving
         * no capacity to handle new POST traffic. Resulting symptom is "Failed
         * to reconnect" — the server appears hung. Default to 64 to give
         * generous headroom on top of max_sessions.
         */
        unsigned int http_thread_pool_size{ 64 };

        /** Maximum queued HTTP requests in cpp-httplib's task queue (0 = unlimited) */
        size_t max_queued_http_requests{ 128 };

        /** Maximum HTTP request body size in bytes (0 = cpp-httplib compiled default) */
        size_t max_request_body_size{ 1024 * 1024 };

        /**
         * Deepest nesting of objects and arrays a request may have (0 = no
         * limit). A deeper body is refused before it is parsed: nlohmann's
         * copy and dump recurse once per level, and a few KB nested a few
         * thousand deep end a worker thread's stack. The same limit applies
         * to tool arguments sent as a JSON string.
         */
        size_t max_json_depth{ 64 };

        /** Maximum concurrent sessions (0 = unlimited) */
        unsigned int max_sessions{ MCP_MAX_SESSIONS };

        /** Inactive session timeout in seconds (0 = disabled) */
        unsigned int session_timeout{ MCP_SESSION_TIMEOUT };

        /**
         * Grace period in milliseconds after stdin EOF in start_stdio() before
         * cancelling still-running handlers (0 = cancel immediately on EOF).
         */
        unsigned int stdio_eof_grace_ms{ 2000 };

        /**
         * If non-empty, requests with an Origin header NOT in this set are
         * rejected with HTTP 403 (DNS-rebinding protection per spec
         * 2025-11-25). Empty means no Origin check, suitable for loopback or
         * embedded deployments. Add e.g. "http://localhost:3000".
         */
        std::vector<std::string> allowed_origins;

        /** Enable the deprecated 2024-11-05 HTTP+SSE transport endpoints */
        bool enable_legacy_sse_transport{ true };

        /** Include exception details in protocol errors. Keep false for untrusted clients. */
        bool expose_error_details{ false };

        /**
         * RFC 9728 protected-resource metadata URL advertised in Bearer
         * challenges. The application or reverse proxy must serve this URL.
         */
        std::string auth_resource_metadata_url;

        #ifdef MCP_SSL        
        /**
         * @brief SSL configuration settings.
         *
         * Contains optional paths to the server certificate and private key.
         * These are used when SSL support is enabled.
         */
        struct {
            /** Path to the server certificate */
            std::optional<std::string> server_cert_path{ std::nullopt };

            /** Path to the server private key */
            std::optional<std::string> server_private_key_path{ std::nullopt };
        } ssl;
        #endif
    };

    /**
     * @brief Constructor
     * @param conf The server configuration
     */
    server(const server::configuration& conf);   
    
    /**
     * @brief Destructor. Stops the server. It must not run on one of this
     * server's own threads (a callback or hook): shutdown joins those threads,
     * so that aborts the process with a message.
     */
    ~server();
    
    /**
     * @brief Start the server
     * @param blocking If true, this call blocks until the server stops
     * @return True if the server started successfully
     */
    bool start(bool blocking = true);

    /**
     * @brief Start the server using stdio transport
     *
     * Reads newline-delimited JSON-RPC messages from std::cin and writes
     * responses and server notifications to std::cout. Blocks until stdin
     * reaches EOF, stdout fails, or stop() is called.
     *
     * Server logs go to std::cerr. Handlers must not write to std::cout.
     */
    void start_stdio();

    /**
     * @brief Start the server using stdio transport on the given streams
     *
     * Reads newline-delimited JSON-RPC messages from @p in and writes
     * responses and server notifications to @p out. Because a generic
     * std::istream read cannot be interrupted externally, if another thread
     * calls stop() while @p in is blocked, the caller must close or unblock
     * @p in so start_stdio() can return; stop() waits for start_stdio() to
     * finish before returning.
     */
    void start_stdio(std::istream& in, std::ostream& out);
    
    /**
     * @brief Stop the server.
     *
     * Runs every session's cleanup hooks, then waits for all running and
     * accepted callbacks to return. From the start of shutdown is_cancelled()
     * reports true, so handlers must return once cancelled, and neither
     * handlers nor hooks may block on a thread that is itself calling stop().
     *
     * Called on one of this server's own threads (from a callback or hook), it
     * starts the shutdown and returns at once, because waiting would join the
     * calling thread. From any other thread it returns only when shutdown has
     * finished, including a shutdown another call already started.
     */
    void stop();
    
    /**
     * @brief Check if the server is running
     * @return True if the server is running
     */
    bool is_running() const;
    
    /**
     * @brief Set server information
     * @param name The name of the server
     * @param version The version of the server
     */
    void set_server_info(const std::string& name, const std::string& version);
    
    /**
     * @brief Set server capabilities
     * @param capabilities The capabilities of the server
     */
    void set_capabilities(const json& capabilities);

    /**
     * @brief Set server instructions (returned in initialize response)
     * @param instructions Human-readable instructions for the client
     */
    void set_instructions(const std::string& instructions);

    /**
     * @brief Register a method handler
     * @param method The method name
     * @param handler The function to call when the method is invoked
     */
    void register_method(const std::string& method, method_handler handler);
    template <typename F, enable_if_context_handler<F> = 0>
    void register_method(const std::string& method, F&& handler) {
        add_method(method, context_method_handler(std::forward<F>(handler)));
    }
    
    /**
     * @brief Register a notification handler
     * @param method The notification method name
     * @param handler The function to call when the notification is received
     */
    void register_notification(const std::string& method, notification_handler handler);
    
    /**
     * @brief Register a resource
     * @param path The path to mount the resource at
     * @param resource The resource to register
     */
    void register_resource(const std::string& path, std::shared_ptr<resource> resource);

    /**
     * @brief Register a resource template (2025-03-26 spec)
     * @param uri_template RFC 6570 URI template (e.g. "myapp://items/{id}")
     * @param name Human-readable name
     * @param mime_type MIME type of the resource
     * @param description Description of the template
     * @param handler Function called with (uri, uriParams, session_id) to produce content
     */
    using resource_template_handler = std::function<json(
        const std::string& uri,
        const std::map<std::string, std::string>& uri_params,
        const std::string& session_id)>;

    void register_resource_template(
        const std::string& uri_template,
        const std::string& name,
        const std::string& mime_type,
        const std::string& description,
        resource_template_handler handler);

    /**
     * @brief Register a tool
     * @param tool The tool to register
     * @param handler The function to call when the tool is invoked. Returns the
     *                result's content or, if it takes a const request_context&,
     *                a tool_result.
     * @throws mcp_exception if the tool's output schema is not one the server can
     *         check: its root type must be "object", without unsupported keywords.
     *         Finding out on the first call would be after the tool did its work.
     */
    void register_tool(const tool& tool, tool_handler handler);
    template <typename F, enable_if_context_handler<F> = 0>
    void register_tool(const tool& tool, F&& handler) {
        add_content_tool(tool, context_tool_handler(std::forward<F>(handler)));
    }
    template <typename F, enable_if_result_handler<F> = 0>
    void register_tool(const tool& tool, F&& handler) {
        add_tool(tool, result_tool_handler(std::forward<F>(handler)));
    }

    /**
     * @brief Register a prompt
     * @param prompt The prompt definition
     * @param handler Function called with (arguments, session_id) to produce messages
     *                Must return JSON with a "messages" array of {role, content} objects
     */
    void register_prompt(const prompt& prompt, prompt_handler handler);
    template <typename F, enable_if_context_handler<F> = 0>
    void register_prompt(const prompt& prompt, F&& handler) {
        add_prompt(prompt, context_method_handler(std::forward<F>(handler)));
    }

    /**
     * @brief Remove a registered tool, prompt, resource or resource template
     * @return True if there was one to remove
     *
     * These and the register_* functions may be called at any time, from any
     * thread, including from handlers. While the server runs, clients are sent
     * list_changed if the matching capability sets listChanged. A call that
     * already started keeps its handler, which may still be running on return.
     */
    bool unregister_tool(const std::string& name);
    bool unregister_prompt(const std::string& name);
    bool unregister_resource(const std::string& path);
    bool unregister_resource_template(const std::string& uri_template);

    /**
     * @brief Tell the clients subscribed to a resource that its content changed
     * @param uri The path the resource was registered at
     * @note Clients can subscribe to registered resources, not to URIs that only
     *       match a template.
     */
    void notify_resource_updated(const std::string& uri);

    /**
     * @brief Register a session cleanup handler
     * @param key Identifies the registrant, so re-registering replaces rather
     *            than accumulates
     * @param handler Called with the closing session id after its server-side
     *                state has been removed. Invoked outside the server lock.
     */
    void register_session_cleanup(const std::string& key, session_cleanup_handler handler);

    /**
     * @brief Register a session open handler
     * @param key Identifies the registrant, so re-registering replaces rather
     *            than accumulates -- same convention as register_session_cleanup
     * @param handler Called with the session id once initialize has recorded
     *                the client's identity, so get_sessions() already includes
     *                it. Invoked outside the server lock.
     */
    void register_session_open(const std::string& key, session_open_handler handler);

    /**
     * @brief Get the list of available tools
     * @return JSON array of available tools
     */
    std::vector<tool> get_tools() const;
    
    /**
     * @brief Set authentication handler
     * @param handler Function that takes a token and optional session ID and
     *        returns true if the token is authorized
     * @note The handler should return true if the token is valid for the
     *       optional session ID, otherwise false. If a handler is configured,
     *       all HTTP transport requests require Authorization: Bearer <token>.
     *       Session-to-principal binding belongs in this callback so refreshed
     *       access tokens can remain valid for an existing session.
     */
    void set_auth_handler(auth_handler handler);

    /**
     * @brief Set an authentication handler capable of returning 401 or 403
     *        authorization results and required scopes
     * @param handler Function that validates a token for the optional session ID
     */
    void set_detailed_auth_handler(detailed_auth_handler handler);

    /**
     * @brief Snapshot of the currently connected sessions.
     * @return One entry per live session, in no particular order.
     */
    std::vector<session_info> get_sessions() const;

  private:
    // Refreshes last_seen and remote_addr for a live session. No-op before
    // initialize, since identity arrives with it.
    void touch_session(const std::string& session_id, const std::string& remote_addr);

  public:

    /**
     * @brief Send a request (or notification) to a client
     * @param session_id The session ID of the client
     * @param req The request to send
     */
    void send_request(const std::string& session_id, const request& req);

    /**
     * @brief Broadcast a notification to all connected, initialized sessions
     * @param notification The notification to send (must be a JSON-RPC notification, i.e. no id)
     */
    void broadcast_notification(const request& notification);

    /**
     * @brief Get list of active session IDs
     * @return Vector of session IDs for connected, initialized clients
     */
    std::vector<std::string> get_active_sessions() const;

    /**
     * @brief Send a log message to a specific client session
     * @param session_id The session ID to send to
     * @param level Log level: "debug", "info", "notice", "warning", "error", "critical", "alert", "emergency"
     * @param logger Logger name (e.g. component identifier)
     * @param data Log message string or structured JSON data
     * @note Only sent if the session's log level (set via logging/setLevel) allows it
     */
    void send_log(const std::string& session_id, const std::string& level,
                  const std::string& logger, const json& data);

    /**
     * @brief Broadcast a log message to all initialized sessions that accept this level
     * @param level Log level
     * @param logger Logger name
     * @param data Log message string or structured JSON data
     */
    void broadcast_log(const std::string& level, const std::string& logger, const json& data);

    /**
     * @brief Send a progress notification to the client that initiated a request
     * @param session_id The session ID of the client
     * @param progress_token The progress token from the request's _meta.progressToken.
     *        Nothing is sent unless it is a string or an integer: a client that
     *        gave no token did not ask for progress.
     * @param progress Current progress value
     * @param total Optional total value (omit if indeterminate)
     * @param message Optional human-readable progress message
     */
    void send_progress(const std::string& session_id, const json& progress_token,
                       double progress, double total = -1, const std::string& message = "");

    /**
     * @brief Check if a request has been cancelled
     * @param request_id The JSON-RPC request ID to check
     * @param session_id The session that sent the request
     * @return True if the request was cancelled via notifications/cancelled,
     *         or the server is no longer running (for example, stopping)
     */
    bool is_cancelled(const json& request_id, const std::string& session_id) const;

    // Context-aware equivalents of the send_*/is_cancelled calls above. They
    // route to whatever transport the request arrived on; callers that hold a
    // request_context should use these rather than pulling out session_id.
    void send_log(const request_context& ctx, const std::string& level,
                  const std::string& logger, const json& data);
    void send_progress(const request_context& ctx, const json& progress_token,
                       double progress, double total = -1, const std::string& message = "");
    bool is_cancelled(const request_context& ctx) const;

    /**
     * @brief Whether a session is still attached.
     *
     * Cheaper and race-tighter than scanning get_sessions(): the answer comes
     * from the same lock that close_session() takes before running cleanup
     * handlers, so a caller holding its own lock around this call and around
     * its cleanup handler sees a consistent ordering.
     */
    bool is_session_alive(const std::string& session_id) const;

    /**
     * @brief Get the negotiated MCP protocol version for a session
     * @param session_id The session ID to query
     * @return The version string the server agreed to during initialize, or
     *         empty if the session is unknown or not yet initialized.
     */
    std::string session_protocol_version(const std::string& session_id) const;

    /**
     * @brief Set mount point for server
     * @param mount_point The mount point to set
     * @param dir The directory to serve from the mount point
     * @param headers Optional headers to include in the response
     * @return True if the mount point was set successfully
     */
    bool set_mount_point(const std::string& mount_point, const std::string& dir, httplib::Headers headers = httplib::Headers());

private:
    std::string host_;
    int port_;
    std::string name_;
    std::string version_;
    json capabilities_ = json::object();
    std::string instructions_;

    // The HTTP server
    std::unique_ptr<httplib::Server> http_server_;
    
    // Server thread (for non-blocking mode)
    std::unique_ptr<std::thread> server_thread_;

    // Completion is published only after a heartbeat stops accessing session
    // state. Finished threads can then be joined outside mutex_.
    struct sse_thread {
        std::unique_ptr<std::thread> worker;
        std::shared_future<void> finished;
    };
    std::map<std::string, sse_thread> sse_threads_;
    std::atomic<bool> stop_in_progress_{false};
    // From a start() that bound until the shutdown after it completes.
    std::atomic<bool> started_{false};
    std::mutex stop_mutex_;
    std::condition_variable stop_cv_;
    std::thread deferred_stop_thread_;
    void stop_impl();
    void reap_finished_sse_threads();
    friend struct server_test_access;

    // Event dispatcher for server-sent events
    event_dispatcher sse_dispatcher_;
    
    // Session-specific event dispatchers
    std::map<std::string, std::shared_ptr<event_dispatcher>> session_dispatchers_;

    // Active stdio transport session, when running via start_stdio().
    struct stdio_sink;
    std::atomic<bool> stdio_active_{false};
    std::condition_variable stdio_done_cv_;
    std::string stdio_session_id_;
    std::shared_ptr<stdio_sink> stdio_sink_;
    std::function<void()> stdio_wake_;
    unsigned int stdio_eof_grace_ms_ = 2000;

    // Endpoint paths
    std::string sse_endpoint_;
    std::string msg_endpoint_;
    std::string mcp_endpoint_;
    
    // Method handlers
    std::map<std::string, context_method_handler> method_handlers_;
    
    // Notification handlers
    std::map<std::string, notification_handler> notification_handlers_;
    
    // Registered entries are immutable and shared, so a request keeps the one it
    // found while the host replaces or removes it. All four maps need mutex_.
    std::map<std::string, std::shared_ptr<resource>> resources_;

    // Resource templates (2025-03-26 spec), in registration order.
    struct resource_template_entry {
        std::string uri_template;
        std::string name;
        std::string mime_type;
        std::string description;
        resource_template_handler handler;
    };
    std::map<uint64_t, std::shared_ptr<const resource_template_entry>> resource_templates_;
    uint64_t next_template_id_ = 0;

    struct tool_entry {
        tool definition;
        result_tool_handler handler;
        // Why its input schema cannot be checked, or empty.
        std::string schema_problem;
    };
    std::map<std::string, std::shared_ptr<const tool_entry>> tools_;

    struct prompt_entry {
        prompt definition;
        context_prompt_handler handler;
    };
    std::map<std::string, std::shared_ptr<const prompt_entry>> prompts_;

    // Resource URIs each session subscribed to.
    std::map<std::string, std::set<std::string>> session_subscriptions_;

    // Add the built-in methods of a feature. Need mutex_ held.
    void install_tool_methods();
    void install_resource_methods();
    void install_prompt_methods();

    // Tell initialized sessions that "tools", "resources" or "prompts" changed,
    // if the server is running and advertises listChanged for it.
    void notify_list_changed(const std::string& kind);

    // Authentication handler
    auth_handler auth_handler_;
    detailed_auth_handler detailed_auth_handler_;

    // Per-session log level (session_id -> level string, default "warning")
    std::map<std::string, std::string> session_log_levels_;

    // Mutex for thread safety
    mutable std::mutex mutex_;
    
    // Running flag
    // Atomic: the listener thread clears this when listen() fails, while the
    // thread that called start() is polling is_running() to find out.
    std::atomic<bool> running_{false};

    // Max sessions limit
    unsigned int max_sessions_ = MCP_MAX_SESSIONS;

    // Inactive session timeout
    unsigned int session_timeout_ = MCP_SESSION_TIMEOUT;
    
    // Thread pool for async method handlers
    thread_pool thread_pool_;
    
    // Map to track session initialization status (session_id -> initialized)
    std::map<std::string, bool> session_initialized_;

    // Map to track per-session negotiated MCP protocol version
    std::map<std::string, std::string> session_protocol_versions_;

    // Per-session client identity, populated at initialize and refreshed on
    // each request. Erased with the rest of the session state on cleanup.
    std::map<std::string, session_info> session_clients_;

    // Origin allowlist (empty = no Origin check)
    std::vector<std::string> allowed_origins_;

    // Enable deprecated legacy HTTP+SSE endpoints
    bool enable_legacy_sse_transport_ = true;

    // Whether to expose exception details to clients
    bool expose_error_details_ = false;

    // RFC 9728 protected-resource metadata URL for Bearer challenges
    std::string auth_resource_metadata_url_;

    // Request/body and queue limits
    size_t max_request_body_size_ = 1024 * 1024;
    size_t max_json_depth_ = 64;

    // The refusal for text nested deeper than max_json_depth_, or empty.
    std::string nesting_error(const std::string& text) const;
    size_t max_queued_http_requests_ = 128;

    // Number of httplib worker threads (set on http_server_->new_task_queue
    // before listen()).
    unsigned int http_thread_pool_size_ = 64;

    // Legacy HTTP+SSE transport (2024-11-05)
    void handle_sse(const httplib::Request& req, httplib::Response& res);
    void handle_jsonrpc(const httplib::Request& req, httplib::Response& res);

    // Streamable HTTP transport (2025-03-26)
    void handle_mcp_post(const httplib::Request& req, httplib::Response& res);
    void handle_mcp_get(const httplib::Request& req, httplib::Response& res);
    void handle_mcp_delete(const httplib::Request& req, httplib::Response& res);

    // Returns a (status, message) pair if the request must be rejected, or
    // empty string in .second if the header is acceptable. Missing header is
    // treated as the legacy 2025-03-26 client (per spec compat note).
    std::pair<int, std::string>
    validate_protocol_version_header(const httplib::Request& req,
                                     const std::string& session_id) const;

    // Returns true if the request's Origin header is allowed (or no allowlist
    // is configured, or the header is absent — which non-browser clients
    // typically omit).
    bool origin_is_allowed(const httplib::Request& req) const;

    // Set CORS response headers for an already-accepted request.
    void set_cors_headers(const httplib::Request& req,
                          httplib::Response& res,
                          const std::string& methods) const;

    // Authorize a request if an auth handler is configured.
    auth_result authorize_request(const httplib::Request& req,
                                  const std::string& session_id) const;
    void reject_authorization(httplib::Response& res,
                              const auth_result& result) const;

    // Parse a single JSON-RPC message from JSON
    request parse_jsonrpc_message(const json& j) const;

    // Send a JSON-RPC message to a client
    void send_jsonrpc(const std::string& session_id, const json& message);
    
    // Process a JSON-RPC request
    json process_request(const request& req,
                         const std::string& session_id,
                         const std::string& remote_addr = "");
    
    // Handle initialization request
    json handle_initialize(const request& req,
                           const std::string& session_id,
                           const std::string& remote_addr = "",
                           bool legacy_transport = false);
    
    // Check if a session is initialized
    bool is_session_initialized(const std::string& session_id) const;
    
    // Set session initialization status
    void set_session_initialized(const std::string& session_id, bool initialized);

    // Generate a random session ID
    std::string generate_session_id() const;

    // Assemble the request_context for a request arriving on a legacy session.
    // Takes mutex_ internally.
    request_context make_request_context(const request& req,
                                         const std::string& session_id,
                                         const std::string& remote_addr) const;

    // What every register_method/tool/prompt overload ends up calling.
    void add_method(const std::string& method, context_method_handler handler);
    void add_tool(const tool& tool, result_tool_handler handler);
    void add_content_tool(const tool& tool, context_tool_handler handler);
    void add_prompt(const prompt& prompt, context_prompt_handler handler);

    // Adapt a legacy (params, session_id) handler onto the context form. An
    // empty handler stays empty, so it is still seen as "no such method".
    static context_method_handler adapt_legacy(method_handler handler) {
        if (!handler) {
            return {};
        }
        return [handler = std::move(handler)](const json& params,
                                              const request_context& ctx) -> json {
            return handler(params, ctx.session_id);
        };
    }
    
    // Adapt a handler that returns only content. Empty stays empty here too.
    static result_tool_handler adapt_content(context_tool_handler handler) {
        if (!handler) {
            return {};
        }
        return [handler = std::move(handler)](const json& args, const request_context& ctx) {
            tool_result result;
            result.content = handler(args, ctx);
            return result;
        };
    }

    // Auxiliary function to create an async handler from a regular handler
    template<typename F>
    std::function<std::future<json>(const json&, const std::string&)> make_async_handler(F&& handler) {
        return [handler = std::forward<F>(handler)](const json& params, const std::string& session_id) -> std::future<json> {
            return std::async(std::launch::async, [handler, params, session_id]() -> json {
                return handler(params, session_id);
            });
        };
    }

    // Helper class to simplify lock management
    class auto_lock {
    public:
        explicit auto_lock(std::mutex& mutex) : lock_(mutex) {}
    private:
        std::lock_guard<std::mutex> lock_;
    };
    
    // Get auto lock
    auto_lock get_lock() const {
        return auto_lock(mutex_);
    }

    // Running method requests and whether each was cancelled (session_id ->
    // request id -> cancelled). Entries live only while their handler runs.
    std::map<std::string, std::map<std::string, bool>> in_flight_requests_;

    // Session management and maintenance
    void start_maintenance_thread();
    void stop_maintenance_thread();
    void check_inactive_sessions();

    std::mutex maintenance_mutex_;
    std::condition_variable maintenance_cond_;
    std::unique_ptr<std::thread> maintenance_thread_;
    bool maintenance_thread_run_ = false;

    // Session cleanup handler
    std::map<std::string, session_cleanup_handler> session_cleanup_handler_;
    std::map<std::string, session_open_handler> session_open_handler_;

    // Close session
    void close_session(const std::string& session_id);
};

} // namespace mcp

#endif // MCP_SERVER_H
