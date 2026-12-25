/**
 * @file mcp_stdio_client.cpp
 * @brief Implementation of the MCP stdio client
 * 
 * This file implements the client-side functionality for the Model Context Protocol
 * using standard input/output (stdio) as the transport mechanism.
 * Follows the 2024-11-05 protocol specification.
 */

#include "mcp_stdio_client.h"

#if defined(_WIN32)
#include <windows.h>
#include <cstring>
#else
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <crt_externs.h>
#endif
#endif

#include <algorithm>
#include <chrono>
#include <map>
#include <stdexcept>
#include <vector>

namespace mcp {

namespace {

using steady = std::chrono::steady_clock;
using std::chrono::milliseconds;

// How long a stopping client lets queued messages reach the server, and then
// how long the server gets to exit by itself and after SIGTERM.
constexpr milliseconds drain_time{500};
constexpr milliseconds exit_time{500};
constexpr milliseconds terminate_time{2000};

// Bounds on memory a stuck or broken server can make the client use.
constexpr size_t max_queued_bytes = 64 * 1024 * 1024;
constexpr size_t max_line_bytes = 256 * 1024 * 1024;
constexpr size_t max_json_depth = 512;

std::string env_value(const json& value) {
    if (value.is_string()) return value.get<std::string>();
    if (value.is_number_float()) return std::to_string(value.get<double>());
    if (value.is_number() || value.is_boolean()) return value.dump();
    throw std::runtime_error("Environment variables must be strings, numbers or booleans");
}

} // namespace

stdio_client::stdio_client(const std::string& command, const json& env_vars, const json& capabilities)
    : command_(command), capabilities_(capabilities), env_vars_(env_vars) {
    
    LOG_INFO("Creating MCP stdio client for command: ", command);
}

stdio_client::~stdio_client() {
    stop_server_process();
}

bool stdio_client::initialize(const std::string& client_name, const std::string& client_version) {
    LOG_INFO("Initializing MCP stdio client...");
    std::lock_guard<std::mutex> init_lock(init_mutex_);
    
    if (!start_server_process()) {
        LOG_ERROR("Failed to start server process");
        return false;
    }
    
    request req = request::create("initialize", {
        {"protocolVersion", MCP_VERSION},
        {"capabilities", get_capabilities()},
        {"clientInfo", {
            {"name", client_name},
            {"version", client_version}
        }}
    });
    
    try {
        json result = send_jsonrpc(req);
        
        // We speak the older 2024-11-05 too: it differs only in ways that do not
        // matter to what this client uses.
        const auto version = result.find("protocolVersion");
        if (version != result.end() && version->is_string() && *version != "2024-11-05" &&
            !is_supported_version(version->get<std::string>())) {
            throw std::runtime_error("Unsupported protocol version " + version->get<std::string>());
        }
        
        {
            std::lock_guard<std::mutex> lock(mutex_);
            server_capabilities_ = result.value("capabilities", json::object());
        }
        
        request notification = request::create_notification("initialized");
        send_jsonrpc(notification);
        
        return true;
    } catch (const std::exception& e) {
        LOG_ERROR("Initialization failed: ", e.what());
        stop_server_process();
        return false;
    }
}

bool stdio_client::ping() {
    if (!running_) {
        return false;
    }
    
    request req = request::create("ping", {});
    
    try {
        json result = send_jsonrpc(req);
        return result.empty();
    } catch (...) {
        return false;
    }
}

void stdio_client::set_capabilities(const json& capabilities) {
    std::lock_guard<std::mutex> lock(mutex_);
    capabilities_ = capabilities;
}

response stdio_client::send_request(const std::string& method, const json& params) {
    if (!running_) {
        throw mcp_exception(error_code::internal_error, "Server process not running");
    }
    
    request req = request::create(method, params);
    json result = send_jsonrpc(req);
    
    response res;
    res.jsonrpc = "2.0";
    res.id = req.id;
    res.result = result;
    
    return res;
}

void stdio_client::send_notification(const std::string& method, const json& params) {
    if (!running_) {
        throw mcp_exception(error_code::internal_error, "Server process not running");
    }
    
    request req = request::create_notification(method, params);
    send_jsonrpc(req);
}

json stdio_client::get_server_capabilities() {
    std::lock_guard<std::mutex> lock(mutex_);
    return server_capabilities_;
}

json stdio_client::call_tool(const std::string& tool_name, const json& arguments) {
    return send_request("tools/call", {
        {"name", tool_name},
        {"arguments", arguments}
    }).result;
}

std::vector<tool> stdio_client::get_tools() {
    json response_json = send_request("tools/list", {}).result;
    std::vector<tool> tools;
    
    json tools_json;
    if (response_json.contains("tools") && response_json["tools"].is_array()) {
        tools_json = response_json["tools"];
    } else if (response_json.is_array()) {
        tools_json = response_json;
    } else {
        return tools;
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
    
    return tools;
}

json stdio_client::get_capabilities() {
    std::lock_guard<std::mutex> lock(mutex_);
    return capabilities_;
}

json stdio_client::list_resources(const std::string& cursor) {
    json params = json::object();
    if (!cursor.empty()) {
        params["cursor"] = cursor;
    }
    return send_request("resources/list", params).result;
}

json stdio_client::read_resource(const std::string& resource_uri) {
    return send_request("resources/read", {
        {"uri", resource_uri}
    }).result;
}

json stdio_client::subscribe_to_resource(const std::string& resource_uri) {
    return send_request("resources/subscribe", {
        {"uri", resource_uri}
    }).result;
}

json stdio_client::list_resource_templates() {
    return send_request("resources/templates/list").result;
}

bool stdio_client::is_running() const {
    return running_;
}

void stdio_client::set_environment_variables(const json& env_vars) {
    if (running_) {
        LOG_WARNING("Cannot set environment variables while server is running");
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    env_vars_ = env_vars;
}

bool stdio_client::start_server_process() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    // A server takes one initialize, so every one gets a new server. This also
    // cleans up after a server that exited by itself.
    stop_locked();

    LOG_INFO("Starting server process: ", command_);
    try {
        if (!spawn_server_process()) {
            return false;
        }
        {
            std::lock_guard<std::mutex> write_lock(write_mutex_);
            outbox_.clear();
            outbox_bytes_ = 0;
            write_deadline_.reset();
            accept_writes_ = true;
        }
        stop_reading_ = false;
        pending_.open();
        running_ = true;
        read_thread_ = std::make_unique<std::thread>(&stdio_client::read_thread_func, this);
        write_thread_done_ = false;
        try {
            write_thread_ = std::make_unique<std::thread>(&stdio_client::write_thread_func, this);
        } catch (...) {
            write_thread_done_ = true;
            throw;
        }
    } catch (const std::exception& e) {
        LOG_ERROR("Failed to start server process: ", e.what());
        stop_locked();
        return false;
    }
    LOG_INFO("Server process started");
    return true;
}

void stdio_client::stop_server_process() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    stop_locked();
}

#if defined(_WIN32)

namespace {

struct handle_closer {
    HANDLE handle = NULL;
    ~handle_closer() {
        if (handle != NULL && handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }
    HANDLE release() {
        HANDLE result = handle;
        handle = NULL;
        return result;
    }
};

void close_pipe(HANDLE& pipe) {
    if (pipe != NULL) CloseHandle(pipe);
    pipe = NULL;
}

struct ignore_case {
    bool operator()(const std::string& a, const std::string& b) const {
        return _stricmp(a.c_str(), b.c_str()) < 0;
    }
};

// Our environment with `overrides` applied, as CreateProcess takes it.
std::vector<char> environment_block(const json& overrides) {
    std::map<std::string, std::string, ignore_case> variables;
    if (char* own = GetEnvironmentStringsA()) {
        for (const char* entry = own; *entry; entry += std::strlen(entry) + 1) {
            const std::string text = entry;
            const auto equals = text.find('=', 1); // Names like "=C:" start with one.
            if (equals != std::string::npos) {
                variables[text.substr(0, equals)] = text.substr(equals + 1);
            }
        }
        FreeEnvironmentStringsA(own);
    }
    for (const auto& [key, value] : overrides.items()) {
        variables[key] = env_value(value);
    }
    std::vector<char> block;
    for (const auto& [key, value] : variables) {
        const std::string entry = key + "=" + value;
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back('\0');
    }
    if (block.empty()) block.push_back('\0');
    block.push_back('\0');
    return block;
}

} // namespace

bool stdio_client::spawn_server_process() {
    std::vector<char> environment;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        environment = environment_block(env_vars_);
    }

    SECURITY_ATTRIBUTES inheritable = {sizeof(SECURITY_ATTRIBUTES), NULL, TRUE};
    handle_closer child_stdin, our_stdin, our_stdout, child_stdout, child_stderr;
    if (!CreatePipe(&child_stdin.handle, &our_stdin.handle, &inheritable, 0) ||
        !SetHandleInformation(our_stdin.handle, HANDLE_FLAG_INHERIT, 0) ||
        !CreatePipe(&our_stdout.handle, &child_stdout.handle, &inheritable, 0) ||
        !SetHandleInformation(our_stdout.handle, HANDLE_FLAG_INHERIT, 0)) {
        LOG_ERROR("Failed to create pipes: ", GetLastError());
        return false;
    }

    // The server's stderr is for its logs. In stdout they would break messages.
    const HANDLE own_stderr = GetStdHandle(STD_ERROR_HANDLE);
    if (own_stderr == NULL || own_stderr == INVALID_HANDLE_VALUE ||
        !DuplicateHandle(GetCurrentProcess(), own_stderr, GetCurrentProcess(), &child_stderr.handle,
                         0, TRUE, DUPLICATE_SAME_ACCESS)) {
        child_stderr.handle = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                          &inheritable, OPEN_EXISTING, 0, NULL);
    }

    STARTUPINFOA startup;
    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = child_stdin.handle;
    startup.hStdOutput = child_stdout.handle;
    startup.hStdError = child_stderr.handle;
    PROCESS_INFORMATION process;
    ZeroMemory(&process, sizeof(process));

    // With /s, cmd.exe removes the quotes added here and no others. Without it,
    // a command that starts and ends with a quote would lose those.
    std::string command_line = "cmd.exe /s /c \"" + command_ + "\"";
    if (!CreateProcessA(NULL, &command_line[0], NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                        environment.data(), NULL, &startup, &process)) {
        LOG_ERROR("Failed to create process: ", GetLastError());
        return false;
    }
    // The process is cmd.exe, and the server is its child. The job holds both, so
    // that both can be ended. It must be set before cmd.exe runs.
    process_job_ = CreateJobObjectA(NULL, NULL);
    if (process_job_ != NULL && !AssignProcessToJobObject(process_job_, process.hProcess)) {
        LOG_WARNING("Failed to put the server in a job: ", GetLastError());
        CloseHandle(process_job_);
        process_job_ = NULL;
    }
    ResumeThread(process.hThread);
    CloseHandle(process.hThread);
    process_handle_ = process.hProcess;
    server_stdin_ = our_stdin.release();
    server_stdout_ = our_stdout.release();

    DWORD mode = PIPE_NOWAIT; // So that the read thread can stop.
    SetNamedPipeHandleState(server_stdout_, &mode, NULL, NULL);
    return true;
}

void stdio_client::end_process() {
    if (process_handle_ == NULL) {
        return;
    }
    if (WaitForSingleObject(process_handle_, static_cast<DWORD>(exit_time.count())) != WAIT_OBJECT_0) {
        if (process_job_ == NULL || !TerminateJobObject(process_job_, 1)) {
            TerminateProcess(process_handle_, 1);
        }
        WaitForSingleObject(process_handle_, static_cast<DWORD>(terminate_time.count()));
    }
    CloseHandle(process_handle_);
    process_handle_ = NULL;
    if (process_job_ != NULL) CloseHandle(process_job_);
    process_job_ = NULL;
}

bool stdio_client::write_to_server(const std::string& text) {
    size_t sent = 0;
    while (sent < text.size()) {
        // Blocks while the pipe is full; stop_locked() cancels it.
        DWORD count = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(text.size() - sent, 65536));
        if (should_stop_writing() || !WriteFile(server_stdin_, text.data() + sent, chunk, &count, NULL)) {
            return false;
        }
        sent += count;
    }
    return true;
}

#else

namespace {

void close_pipe(int& fd) {
    if (fd != -1) close(fd);
    fd = -1;
}

struct fd_closer {
    int fd = -1;
    ~fd_closer() { close_pipe(fd); }
    int release() {
        const int result = fd;
        fd = -1;
        return result;
    }
};

// Makes a pipe that other programs do not inherit. Both ends are above the
// standard descriptors, which may be free if the application closed its own.
bool make_pipe(fd_closer& read_end, fd_closer& write_end) {
    int fds[2];
#if defined(__APPLE__)
    // There is no pipe2() here. A program started by another thread at this
    // moment can inherit these; our own spawn flags protect only our servers.
    if (pipe(fds) != 0) return false;
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
#else
    if (pipe2(fds, O_CLOEXEC) != 0) return false;
#endif
    fd_closer* ends[2] = {&read_end, &write_end};
    for (int i = 0; i < 2; ++i) {
        ends[i]->fd = fds[i];
    }
    for (fd_closer* end : ends) {
        if (end->fd > STDERR_FILENO) continue;
        const int moved = fcntl(end->fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        if (moved == -1) return false;
        close(end->fd);
        end->fd = moved;
    }
    return true;
}

// Splits a command into words at spaces. Quotes keep a word together, and
// inside double quotes a backslash escapes a double quote or a backslash.
std::vector<std::string> split_command(const std::string& command) {
    std::vector<std::string> words;
    std::string word;
    bool in_word = false;
    char quote = 0;
    for (size_t i = 0; i < command.size(); ++i) {
        const char c = command[i];
        if (quote) {
            if (c == quote) {
                quote = 0;
            } else if (quote == '"' && c == '\\' && i + 1 < command.size() &&
                       (command[i + 1] == '"' || command[i + 1] == '\\')) {
                word += command[++i];
            } else {
                word += c;
            }
        } else if (c == '"' || c == '\'') {
            quote = c;
            in_word = true;
        } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (in_word) words.push_back(std::move(word));
            word.clear();
            in_word = false;
        } else {
            word += c;
            in_word = true;
        }
    }
    if (quote) throw std::runtime_error("The server command has an open quote");
    if (in_word) words.push_back(std::move(word));
    if (words.empty()) throw std::runtime_error("The server command is empty");
    return words;
}

std::map<std::string, std::string> child_environment(const json& overrides) {
    std::map<std::string, std::string> variables;
#if defined(__APPLE__)
    char** own = *_NSGetEnviron();
#else
    char** own = environ;
#endif
    for (; own && *own; ++own) {
        const std::string text = *own;
        const auto equals = text.find('=');
        if (equals != std::string::npos) {
            variables.emplace(text.substr(0, equals), text.substr(equals + 1));
        }
    }
    for (const auto& [key, value] : overrides.items()) {
        variables[key] = env_value(value);
    }
    return variables;
}

// Finds a program the way execvp() does, but in the PATH that the server gets.
std::string find_program(const std::string& name, const std::map<std::string, std::string>& environment) {
    if (name.find('/') != std::string::npos) {
        return name;
    }
    const auto it = environment.find("PATH");
    const std::string path = it != environment.end() ? it->second : "/usr/bin:/bin";
    for (size_t start = 0; start <= path.size();) {
        const size_t end = std::min(path.find(':', start), path.size());
        const std::string directory = path.substr(start, end - start);
        const std::string candidate = (directory.empty() ? "." : directory) + "/" + name;
        struct stat info;
        if (stat(candidate.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
            access(candidate.c_str(), X_OK) == 0) {
            return candidate;
        }
        start = end + 1;
    }
    throw std::runtime_error("Command not found: " + name);
}

std::vector<char*> c_strings(std::vector<std::string>& strings) {
    std::vector<char*> result;
    for (auto& string : strings) result.push_back(&string[0]);
    result.push_back(nullptr);
    return result;
}

} // namespace

bool stdio_client::spawn_server_process() {
    auto words = split_command(command_);
    std::map<std::string, std::string> variables;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        variables = child_environment(env_vars_);
    }
    const std::string program = find_program(words[0], variables);
    std::vector<std::string> assignments;
    for (const auto& [key, value] : variables) assignments.push_back(key + "=" + value);

    fd_closer child_stdin, our_stdin, our_stdout, child_stdout;
    if (!make_pipe(child_stdin, our_stdin) || !make_pipe(our_stdout, child_stdout)) {
        LOG_ERROR("Failed to create pipes: ", std::strerror(errno));
        return false;
    }
    fcntl(our_stdin.fd, F_SETFL, fcntl(our_stdin.fd, F_GETFL, 0) | O_NONBLOCK);
    fcntl(our_stdout.fd, F_SETFL, fcntl(our_stdout.fd, F_GETFL, 0) | O_NONBLOCK);
#if defined(F_SETNOSIGPIPE)
    fcntl(our_stdin.fd, F_SETNOSIGPIPE, 1);
#endif

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attributes);
    posix_spawn_file_actions_adddup2(&actions, child_stdin.fd, STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, child_stdout.fd, STDOUT_FILENO);
#if defined(__APPLE__)
    // The server gets its standard descriptors and nothing else of ours.
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    if (fcntl(STDERR_FILENO, F_GETFD) != -1) {
        posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO);
    }
#endif

    auto environment = c_strings(assignments);
    auto arguments = c_strings(words);
    pid_t pid = -1;
    int failure = posix_spawn(&pid, program.c_str(), &actions, &attributes, arguments.data(), environment.data());
    if (failure == ENOEXEC) {
        // A script without a "#!" line. Like execvp(), leave it to the shell.
        words[0] = program;
        words.insert(words.begin(), "sh");
        arguments = c_strings(words);
        failure = posix_spawn(&pid, "/bin/sh", &actions, &attributes, arguments.data(), environment.data());
    }
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    if (failure != 0) {
        LOG_ERROR("Failed to run ", program, ": ", std::strerror(failure));
        return false;
    }
    process_id_ = pid;
    server_stdin_ = our_stdin.release();
    server_stdout_ = our_stdout.release();
    return true;
}

void stdio_client::end_process() {
    if (process_id_ <= 0) {
        return;
    }
    // Also true if someone else reaped it, or the application ignores SIGCHLD.
    const auto exits_within = [this](milliseconds limit) {
        const auto deadline = steady::now() + limit;
        while (true) {
            int status;
            const pid_t result = waitpid(process_id_, &status, WNOHANG);
            if (result == process_id_ || (result == -1 && errno != EINTR)) return true;
            if (steady::now() >= deadline) return false;
            std::this_thread::sleep_for(milliseconds(5));
        }
    };
    if (!exits_within(exit_time)) {
        kill(process_id_, SIGTERM);
        if (!exits_within(terminate_time)) {
            LOG_WARNING("Server process did not terminate, sending SIGKILL");
            kill(process_id_, SIGKILL);
            exits_within(terminate_time);
        }
    }
    process_id_ = -1;
}

bool stdio_client::write_to_server(const std::string& text) {
    size_t sent = 0;
    while (sent < text.size()) {
        if (should_stop_writing()) {
            return false;
        }
        const ssize_t count = write(server_stdin_, text.data() + sent, text.size() - sent);
        if (count > 0) {
            sent += static_cast<size_t>(count);
        } else if (count == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd ready = {server_stdin_, POLLOUT, 0};
            poll(&ready, 1, 20);
        } else if (count == -1 && errno != EINTR) {
            LOG_ERROR("Failed to write to server: ", std::strerror(errno));
            return false;
        }
    }
    return true;
}

#endif

void stdio_client::stop_locked() {
    // Let queued messages out first. The read thread still runs meanwhile, or
    // a server busy writing to us would never get to read them.
    {
        std::unique_lock<std::mutex> lock(write_mutex_);
        accept_writes_ = false;
        const auto deadline = steady::now() + drain_time;
        if (!write_deadline_) write_deadline_ = deadline;
        write_cv_.notify_all();
        while (!write_cv_.wait_for(lock, milliseconds(20), [this] { return write_thread_done_; })) {
#if defined(_WIN32)
            const DWORD id = write_thread_id_;
            if (steady::now() >= *write_deadline_ && id != 0) {
                if (HANDLE thread = OpenThread(THREAD_TERMINATE, FALSE, id)) {
                    CancelSynchronousIo(thread);
                    CloseHandle(thread);
                }
            }
#endif
        }
    }
    if (write_thread_) write_thread_->join();
    write_thread_.reset();
    close_pipe(server_stdin_);

    stop_reading_ = true;
    if (read_thread_) read_thread_->join();
    read_thread_.reset();
    close_pipe(server_stdout_);

    running_ = false;
    end_process();
}

bool stdio_client::should_stop_writing() {
    std::lock_guard<std::mutex> lock(write_mutex_);
    return write_deadline_ && steady::now() >= *write_deadline_;
}

void stdio_client::write_thread_func() {
#if defined(_WIN32)
    write_thread_id_ = GetCurrentThreadId();
#else
    // Writing to a server that has exited raises SIGPIPE in this thread, which
    // would end the application. Blocked, it goes away with the thread.
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &blocked, nullptr);
#endif

    std::unique_lock<std::mutex> lock(write_mutex_);
    while (true) {
        write_cv_.wait(lock, [this] { return !outbox_.empty() || write_deadline_; });
        if (outbox_.empty()) {
            break;
        }
        outgoing message = std::move(outbox_.front());
        outbox_.pop_front();
        lock.unlock();
        const bool written = write_to_server(message.text);
        lock.lock();
        outbox_bytes_ -= message.text.size();
        if (!written) {
            // The rest cannot be sent either. Answers to what was sent may still
            // come, so only the callers of the unsent requests are told.
            accept_writes_ = false;
            running_ = false;
            std::deque<outgoing> unsent;
            unsent.swap(outbox_);
            outbox_bytes_ = 0;
            unsent.push_front(std::move(message));
            lock.unlock();
            for (const auto& lost : unsent) {
                if (!lost.id.is_null()) pending_.fail(lost.id, "Failed to write to the server");
            }
            lock.lock();
            break;
        }
    }
    accept_writes_ = false;
    close_pipe(server_stdin_); // Tells the server that we are done.
#if defined(_WIN32)
    write_thread_id_ = 0;
#endif
    write_thread_done_ = true;
    write_cv_.notify_all();
}

void stdio_client::send_message(const json& message, const json& id) {
    std::string text = message.dump() + "\n";
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (!accept_writes_) {
        throw mcp_exception(error_code::internal_error, "Server process not running");
    }
    if (!outbox_.empty() && outbox_bytes_ + text.size() > max_queued_bytes) {
        throw mcp_exception(error_code::internal_error, "The server is not reading its input");
    }
    outbox_bytes_ += text.size();
    outbox_.push_back({std::move(text), id});
    write_cv_.notify_all();
}

void stdio_client::read_thread_func() {
    std::vector<char> buffer(65536);
    std::string data;
    size_t scanned = 0; // How much of `data` is known to hold no newline.

    while (!stop_reading_) {
        size_t count = 0;
#if defined(_WIN32)
        DWORD bytes_read = 0;
        if (ReadFile(server_stdout_, buffer.data(), static_cast<DWORD>(buffer.size()), &bytes_read, NULL)) {
            count = bytes_read;
        } else if (GetLastError() != ERROR_NO_DATA) {
            break; // ERROR_BROKEN_PIPE: the server closed its end.
        }
        if (count == 0) {
            std::this_thread::sleep_for(milliseconds(10));
            continue;
        }
#else
        const ssize_t bytes_read = read(server_stdout_, buffer.data(), buffer.size());
        if (bytes_read == 0) {
            break;
        }
        if (bytes_read == -1) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                pollfd ready = {server_stdout_, POLLIN, 0};
                poll(&ready, 1, 20);
            } else if (errno != EINTR) {
                LOG_ERROR("Error reading from server: ", std::strerror(errno));
                break;
            }
            continue;
        }
        count = static_cast<size_t>(bytes_read);
#endif
        data.append(buffer.data(), count);
        size_t start = 0;
        for (size_t end; (end = data.find('\n', std::max(start, scanned))) != std::string::npos; start = end + 1) {
            handle_line(data.substr(start, end - start));
        }
        data.erase(0, start);
        scanned = data.size();
        if (scanned > max_line_bytes) {
            LOG_ERROR("Closing: the server sent a message larger than ", max_line_bytes, " bytes");
            break;
        }
    }

    // No answer can come any more.
    running_ = false;
    {
        std::lock_guard<std::mutex> lock(write_mutex_);
        accept_writes_ = false;
        write_deadline_ = steady::now();
        write_cv_.notify_all();
    }
    pending_.close("Server process closed its output");
    LOG_INFO("Read thread stopped");
}

void stdio_client::handle_line(const std::string& line) {
    try {
        if (line.empty() || line == "\r") {
            return;
        }
        if (json_nesting_exceeds(line, max_json_depth)) {
            LOG_WARNING("Ignoring a message nested too deeply");
            return;
        }
        const json message = json::parse(line);
        if (!message.is_object() || message.value("jsonrpc", json()) != "2.0") {
            return;
        }
        const json id = message.value("id", json());
        const auto method = message.find("method");
        if (method == message.end()) {
            if (!id.is_null() && !pending_.complete(message)) {
                LOG_WARNING("Received response for unknown request ID: ", id);
            }
            return;
        }
        LOG_INFO("Received request/notification: ", *method);
        if (!id.is_string() && !id.is_number_integer()) {
            return;
        }
        json reply = {{"jsonrpc", "2.0"}, {"id", id}};
        if (*method == "ping") {
            reply["result"] = json::object();
        } else {
            reply["error"] = {{"code", static_cast<int>(error_code::method_not_found)},
                              {"message", "Method not found"}};
        }
        send_message(reply);
    } catch (const json::exception&) {
        LOG_INFO("message: ", line); // Not JSON: a server that logs to stdout.
    } catch (const std::exception& e) {
        LOG_WARNING("Failed to handle a message from the server: ", e.what());
    }
}

json stdio_client::send_jsonrpc(const request& req) {
    if (req.is_notification()) {
        send_message(req.to_json());
        return json::object();
    }

    auto answer = pending_.add(req.id);
    try {
        send_message(req.to_json(), req.id);
    } catch (...) {
        pending_.forget(req.id);
        throw;
    }
    if (answer.wait_for(std::chrono::seconds(60)) != std::future_status::ready) {
        pending_.forget(req.id);
        throw mcp_exception(error_code::internal_error, "Timeout waiting for response");
    }
    return answer.get();
}

} // namespace mcp
