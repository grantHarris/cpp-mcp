# MCP Protocol Framework

[Model Context Protocol (MCP)](https://modelcontextprotocol.io/specification/2025-11-25) is an open protocol that provides a standardized way for AI models and agents to interact with various resources, tools, and services. This framework implements the core functionality of the MCP protocol, conforming to the **2025-11-25** protocol specification (also negotiates 2025-06-18 and 2025-03-26 with older clients).

> **About this fork:** This repository started as a fork of [`hkr04/cpp-mcp`](https://github.com/hkr04/cpp-mcp) and has since evolved substantially beyond it into an actively maintained, production-hardened successor. Beyond upstream's baseline, this fork adds **MCP 2025-11-25** support, public HTTP security hardening (Bearer/OAuth `WWW-Authenticate` challenges, exact Origin allowlisting, pre-parse JSON depth limits, bounded queues and bodies), `request_context`, structured `tool_result` + `outputSchema` validation, live thread-safe registration/unregistration with `list_changed` and resource subscriptions, on-demand worker threads, a hardened `stdio_client` and server-side `start_stdio()` transport, POSIX/embedded portability without `std::filesystem`, and a comprehensive test suite verified under ASan+UBSan and TSan.

## Core Features

- **JSON-RPC 2.0 Communication**: Request/response communication based on JSON-RPC 2.0 standard
- **Transports**: Streamable HTTP (`POST/GET/DELETE /mcp`), legacy HTTP+SSE, and standard I/O (`start_stdio()`)
- **Tools**: Register and call tools with fail-closed validation for common JSON Schema constraints
- **Resources**: Static resources, file resources, and URI template-based dynamic resources
- **Prompts**: Server-defined prompt templates with typed arguments
- **Logging**: Structured log delivery to clients with per-session severity filtering
- **Progress & Cancellation**: Progress notifications for long-running operations and request cancellation
- **Session Management**: Configurable session limits, inactive session timeout, and SSE keepalive
- **Public HTTP Hardening**: Bearer-token authorization hook, Origin allowlisting, bounded request bodies, bounded queues, and sanitized error responses
- **Pagination**: Cursor-based pagination for `tools/list`, `resources/list`, and `prompts/list`
- **SSL/TLS**: Optional OpenSSL support for HTTPS servers and clients

## How to Build

```bash
cmake -B build
cmake --build build
```

Build with tests:
```bash
cmake -B build -DMCP_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --verbose
```

Build with SSL support:
```bash
cmake -B build -DMCP_SSL=ON
cmake --build build
```

### CMake Options

| Option | Default | Description |
|--------|---------|-------------|
| `MCP_BUILD_TESTS` | `OFF` | Build the test suite (uses Google Test via FetchContent) |
| `MCP_SSL` | `OFF` | Enable OpenSSL support for HTTPS |
| `MCP_MAX_SESSIONS` | `10` | Maximum concurrent sessions (0 = unlimited) |
| `MCP_SESSION_TIMEOUT` | `30` | Inactive session timeout in seconds (0 = disabled) |
| `MCP_SSE_KEEPALIVE_MS` | `30000` | SSE keepalive probe interval in milliseconds |

These can be overridden at build time (e.g. `-DMCP_MAX_SESSIONS=50`) or at runtime via the `server::configuration` struct.

### Using as a Subdirectory

When including cpp-mcp in a parent project via `add_subdirectory()`, examples and tests are automatically excluded. The CMake options above are available as cache variables:

```cmake
set(MCP_MAX_SESSIONS 20 CACHE STRING "" FORCE)
add_subdirectory(external/cpp-mcp)
target_link_libraries(my_app PRIVATE mcp)
```

## Components

### Server (`mcp_server.h`)

The server supports HTTP and stdio transports:

- **Streamable HTTP** (2025-03-26 onward): `POST /mcp` for requests, `GET /mcp` for SSE server-push, `DELETE /mcp` for session termination. Sessions are identified by the `Mcp-Session-Id` header. After `initialize`, clients send `MCP-Protocol-Version` on every request (per 2025-06-18); JSON-RPC batching is **not** supported.
- **Legacy HTTP+SSE** (2024-11-05): `GET /sse` opens an SSE stream that delivers an endpoint URL, then `POST /message?session_id=...` for JSON-RPC messages.
- **Stdio** (`start_stdio()`): Newline-delimited JSON-RPC over `stdin`/`stdout` (or custom streams) for local MCP hosts, with server logs routed to `stderr`.

### Client (`mcp_sse_client.h`, `mcp_stdio_client.h`)

Two client implementations:
- **SSE Client**: Connects to HTTP+SSE servers
- **Stdio Client**: Launches a subprocess and communicates over stdin/stdout

### Message Processing (`mcp_message.h`)

JSON-RPC 2.0 `request` and `response` structs with safe `from_json()` that handles absent fields per spec (e.g., notifications without `id`).

### Tools (`mcp_tool.h`)

`tool_builder` fluent API for defining tools with JSON Schema parameters:

```cpp
auto tool = mcp::tool_builder("search")
    .with_description("Search documents")
    .with_string_param("query", "Search query", true)
    .with_number_param("limit", "Max results", false)
    .build();
```

### Resources (`mcp_resource.h`)

Static resources, file resources (with auto MIME detection), and URI template-based dynamic resources:

```cpp
// Static resource
auto res = std::make_shared<mcp::text_resource>("app://status", "status", "text/plain");
res->set_text("OK");
server.register_resource("app://status", res);

// Dynamic resource template
server.register_resource_template(
    "app://items/{id}", "item", "application/json", "Item by ID",
    [](const std::string& uri, const std::map<std::string, std::string>& params,
       const std::string& session_id) -> mcp::json {
        return {{"uri", uri}, {"mimeType", "application/json"},
                {"text", get_item_json(params.at("id"))}};
    });
```

A `{name}` holds no `/`, except as the last variable of a template with no `/` right after it: `file:///{path}` matches nested files. `{+name}` can always hold one. Values are percent-decoded and come from the client, so `%2e%2e%2f` arrives as `../`: check them before using them as paths.

## Server Setup

```cpp
mcp::server::configuration conf;
conf.host = "0.0.0.0";
conf.port = 8080;
conf.max_sessions = 20;        // Override default
conf.session_timeout = 60;     // 60s idle timeout
conf.allowed_origins = {"http://localhost:3000"};  // exact Origin allowlist
conf.max_request_body_size = 1024 * 1024;
conf.max_json_depth = 64;      // refuse deeper nesting before parsing (0 = no limit)
conf.max_queued_tasks = 1024;
conf.max_queued_http_requests = 128;

mcp::server srv(conf);
srv.set_server_info("My Server", "1.0.0");
srv.set_capabilities({
    {"tools", {{"listChanged", true}}},
    {"resources", {{"subscribe", true}, {"listChanged", true}}},
    {"prompts", {{"listChanged", true}}},
    {"logging", json::object()}
});
```

### Running the Server

```cpp
// HTTP / Streamable HTTP (and optional legacy SSE)
srv.start(true);  // blocking (or false to run in the background)

// Or Standard I/O (stdin/stdout) for local MCP hosts (Claude Desktop, Cursor, stdio_client):
srv.start_stdio();  // blocks until stdin closes, stdout fails, or stop() is called
```

In stdio mode, all server logs go to `stderr`; handlers must never write to `stdout`. Server-to-client notifications (`send_log`, `send_progress`, `list_changed`, `resources/updated`) are written as newline-delimited JSON on `stdout`, and requests run on the thread pool so `notifications/cancelled` and concurrent calls are not blocked by a slow handler. On POSIX, `stop()` wakes an idle `start_stdio()` reader immediately and waits for it to finish; with custom `std::istream` overloads (or on Windows), close the input stream to unblock a blocked read. On normal `stdin` EOF, in-flight handlers get up to `conf.stdio_eof_grace_ms` (default `2000` ms) to complete before cancellation is signalled. See `examples/stdio_server_example.cpp` for a complete standalone server.

### Public HTTP Deployment

For browser or internet-reachable deployments, put the server behind HTTPS and configure a bearer-token validator. The library enforces `Authorization: Bearer <token>` on all HTTP transport requests when an auth handler is present; token issuance, refresh, scopes, and revocation remain application responsibilities.

```cpp
mcp::server::configuration conf;
conf.host = "0.0.0.0";
conf.port = 8080;
conf.allowed_origins = {"https://app.example.com"};
conf.enable_legacy_sse_transport = false;
conf.expose_error_details = false;
conf.auth_resource_metadata_url =
    "https://mcp.example.com/.well-known/oauth-protected-resource";
conf.max_request_body_size = 1024 * 1024;
conf.max_queued_tasks = 1024;
conf.max_queued_http_requests = 128;

mcp::server srv(conf);
srv.set_auth_handler([](const std::string& token, const std::string& session_id) {
    return validate_access_token(token, "example-mcp", session_id);
});
```

The application or reverse proxy must serve the RFC 9728 protected-resource metadata URL. Use `set_detailed_auth_handler()` when authorization needs to distinguish an invalid token from insufficient scopes:

```cpp
srv.set_detailed_auth_handler(
    [](const std::string& token, const std::string& session_id) {
        auto principal = validate_access_token(token, "example-mcp");
        if (!principal) return mcp::auth_result::reject();
        if (!principal->has_scope("files:read")) {
            return mcp::auth_result::insufficient_scope("files:read");
        }
        if (!authorize_session_principal(session_id, principal->subject)) {
            return mcp::auth_result::reject();
        }
        return mcp::auth_result::allow();
    });
```

Bind sessions to a stable principal in the handler rather than to the literal access-token string; this allows short-lived access tokens to rotate without forcing a new MCP session.

`allowed_origins` is exact-match DNS rebinding protection. Leave it empty only for loopback, embedded, or otherwise trusted network deployments where permissive CORS is intentional.

`max_queued_http_requests` bounds memory during overload. cpp-httplib closes newly accepted sockets once this queue is full, so clients may observe a connection reset rather than an HTTP 503 response. Set it to `0` only when an upstream proxy provides a suitable connection/backpressure limit.

Tool argument validation covers types (including unions and `null`), `required`, `properties`, `additionalProperties`, `enum`, `const`, numeric and length bounds, patterns, array constraints, and `allOf`/`anyOf`/`oneOf`/`not`. Schemas using unsupported advanced keywords such as `$ref`, conditional schemas, `contains`, or `unevaluatedProperties` fail closed with a tool error. `dependentRequired`, `dependencies`, `additionalItems` and `unevaluatedItems` are not checked, and registering such a tool logs a warning. A string longer than 2,048 bytes is refused if its schema has a `pattern`, because matching it could overflow the stack on Linux. An integer sent as `5.0` reaches the handler as `5`. Applications needing full JSON Schema 2020-12 support should validate with a dedicated schema library in the tool handler.

### Registering Tools

```cpp
auto echo = mcp::tool_builder("echo")
    .with_description("Echo input back")
    .with_string_param("text", "Text to echo")
    .build();

srv.register_tool(echo, [](const mcp::json& args, const std::string& session_id) -> mcp::json {
    return mcp::json::array({{{"type", "text"}, {"text", args["text"]}}});
});
```

#### Structured results

A handler that takes a `mcp::request_context` can return a `mcp::tool_result` instead of just content. That adds structured content, `_meta`, and errors without an exception:

```cpp
auto weather = mcp::tool_builder("weather")
    .with_description("Current weather")
    .with_string_param("city", "City name")
    .with_output_schema({
        {"type", "object"},
        {"properties", {{"celsius", {{"type", "number"}}}}},
        {"required", {"celsius"}}
    })
    .build();

srv.register_tool(weather, [](const mcp::json& args, const mcp::request_context&) {
    mcp::tool_result result;
    if (args["city"] == "Atlantis") {
        result.is_error = true;
        result.content = mcp::json::array({{{"type", "text"}, {"text", "Unknown city"}}});
        return result;
    }
    result.structured_content = {{"celsius", 21.5}};
    return result;  // content is empty, so clients also get this as text
});
```

The output schema is optional. With one, a result that doesn't match is replaced by an error. It supports the same keywords as argument validation, and `register_tool` throws if it uses others, if it is malformed, if its root type isn't `object`, or if the handler returns only content.

#### Request context

Handlers can take a `mcp::request_context` instead of a bare session id. It
carries what the server knows about the request — protocol version, client
name/version/capabilities, log level on arrival, remote address, JSON-RPC id and
`params._meta` — and has matching `send_log` / `send_progress` / `is_cancelled`
overloads:

```cpp
srv.register_tool(echo, [&srv](const mcp::json& args, const mcp::request_context& ctx) -> mcp::json {
    srv.send_progress(ctx, ctx.meta.value("progressToken", mcp::json()), 0.5, 1.0);
    return mcp::json::array({{{"type", "text"}, {"text", args["text"]}}});
});
```

Name the parameter type: a generic lambda (`const auto& ctx`) is taken as the
session-id form.

Prefer this form for new code. MCP 2026-07-28 drops protocol-level sessions and
moves the same facts into per-request `_meta`; handlers written against
`request_context` will not need to change when that path is added, while
`(params, session_id)` handlers stay supported as adapters.

### Registering Prompts

```cpp
mcp::prompt summarize;
summarize.name = "summarize";
summarize.description = "Summarize a document";
summarize.arguments = {{"uri", "Document URI", true}, {"style", "Summary style", false}};

srv.register_prompt(summarize, [](const mcp::json& args, const std::string& session_id) -> mcp::json {
    return {
        {"description", "Summarize " + args.value("uri", "")},
        {"messages", mcp::json::array({
            {{"role", "user"}, {"content", {{"type", "text"},
             {"text", "Please summarize: " + args.value("uri", "")}}}}
        })}
    };
});
```

### Changing Things While Running

Tools, prompts, resources and templates can be registered, replaced and removed at any time, from any thread. Clients are sent `list_changed` when the matching capability sets `listChanged`:

```cpp
srv.register_tool(extra, extra_handler);
srv.unregister_tool("extra");  // also _prompt, _resource and _resource_template
```

A call that already started finishes with the handler it found, so keep what a handler uses alive until it returns.

Clients that subscribed to a registered resource are told about new content when you say so:

```cpp
res->set_text("Busy");
srv.notify_resource_updated("app://status");
```

Subscriptions cover registered resources, not URIs that only match a template. The server reads resources from several threads at once; the built-in classes allow that, and your own `mcp::resource` must too.

### Logging

Clients set their desired log level via `logging/setLevel`. The server filters messages per session:

```cpp
// Send a log message to a specific session
srv.send_log(session_id, "info", "my_component", "Processing started");

// Broadcast to all sessions that accept this level
srv.broadcast_log("warning", "my_component", "Rate limit approaching");
```

Log levels follow syslog severity: `debug`, `info`, `notice`, `warning`, `error`, `critical`, `alert`, `emergency`.

### Progress Notifications

For long-running tool handlers, report progress back to the client:

```cpp
srv.register_tool(long_tool, [&srv](const mcp::json& args, const mcp::request_context& ctx) -> mcp::json {
    // Null when the client asked for no progress; send_progress() then does nothing.
    const auto token = ctx.meta.value("progressToken", mcp::json());

    for (int i = 0; i < 100; i++) {
        if (srv.is_cancelled(ctx)) {
            return mcp::json::array({{{"type", "text"}, {"text", "Cancelled"}}});
        }
        srv.send_progress(ctx, token, i, 100, "Step " + std::to_string(i));
        // ... do work ...
    }
    return mcp::json::array({{{"type", "text"}, {"text", "Done"}}});
});
```

### Server-to-Client Notifications

```cpp
// Send to a specific session
auto notif = mcp::request::create_notification("resources/updated", {{"uri", "app://status"}});
srv.send_request(session_id, notif);

// Broadcast to all initialized sessions
srv.broadcast_notification(notif);

// Get connected sessions
auto sessions = srv.get_active_sessions();
```

## Client Usage

### SSE Client

```cpp
mcp::sse_client client("http://localhost:8080");
client.initialize("My Client", "1.0.0");

// Call a tool
mcp::json result = client.call_tool("echo", {{"text", "hello"}});

// List and read resources
mcp::json resources = client.list_resources();
mcp::json content = client.read_resource("app://status");

// Ping
bool alive = client.ping();
```

If the connection drops, waiting calls fail and the client reconnects, giving up after five failed retries in a row (`is_running()` then turns false, and `initialize()` starts again). After a reconnect the client initializes its new session by itself, but the server has forgotten the old one: subscribe to resources again if you need them.

### Stdio Client

```cpp
mcp::stdio_client client("npx -y @modelcontextprotocol/server-filesystem /path/to/dir");
client.initialize("My Client", "1.0.0");

mcp::json resources = client.list_resources();
mcp::json result = client.call_tool("read_file", {{"path", "README.md"}});
```

The command runs without a shell (on Windows, through `cmd.exe`), so quote words that contain spaces. If the server exits, waiting calls fail at once, `is_running()` turns false, and `initialize()` starts it again.

## TLS / HTTPS

### Creating test certificates

```bash
openssl genrsa -out ca.key.pem 2048
openssl req -x509 -new -nodes -key ca.key.pem -sha256 -days 365 -out ca.cert.pem -subj "/CN=Test CA"
openssl genrsa -out server.key.pem 2048
openssl req -new -key server.key.pem -out server.csr.pem -subj "/CN=localhost"
openssl x509 -req -in server.csr.pem -CA ca.cert.pem -CAkey ca.key.pem -CAcreateserial -out server.cert.pem -days 365 -sha256
```

### HTTPS server

```cpp
mcp::server::configuration conf;
conf.host = "localhost";
conf.port = 8443;
conf.ssl.server_cert_path = "./server.cert.pem";
conf.ssl.server_private_key_path = "./server.key.pem";
```

### HTTPS client

```cpp
mcp::sse_client client("https://localhost:8443", "/sse", true, "./ca.cert.pem");
```

## Testing

The test suite covers JSON-RPC message format, Streamable HTTP transport, tools, resources, resource templates, prompts, logging, session management, CORS, and more:

```bash
cmake -B build -DMCP_BUILD_TESTS=ON
cmake --build build
cd build && ctest --verbose
```

Tests run on CI via GitHub Actions on every push and PR (Ubuntu and macOS).

## Adopters

- [humanus.cpp](https://github.com/WHU-MYTH-Lab/humanus.cpp): Lightweight C++ LLM agent framework

## License

MIT License. See the LICENSE file for details.
