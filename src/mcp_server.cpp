/**
 * @file mcp_server.cpp
 * @brief Implementation of the MCP server
 * 
 * This file implements the server-side functionality for the Model Context Protocol.
 * Follows the 2024-11-05 basic protocol specification.
 */

#include "mcp_server.h"
#include <set>
#include <limits>
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <random>
#include <regex>
#include <sys/stat.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#if defined(__GLIBCXX__) && __has_include(<ext/stdio_filebuf.h>)
#include <ext/stdio_filebuf.h>
#define MCP_HAVE_GLIBCXX_STDIO_FILEBUF 1
#endif
#endif

namespace {
bool file_exists(const std::string& path) {
    struct stat st;
    return ::stat(path.c_str(), &st) == 0;
}

bool starts_with_case_insensitive(const std::string& value, const std::string& prefix) {
    if (value.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(value[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool is_valid_jsonrpc_id(const mcp::json& id) {
    return id.is_null() || id.is_string() || id.is_number_integer() || id.is_number_unsigned();
}

// MCP request ids must be strings or integers (never null, bool, or float).
bool is_strict_jsonrpc_id(const mcp::json& id) {
    return id.is_string() || id.is_number_integer();
}

// Captured before tests may redirect std::cin.rdbuf(...).
std::streambuf* const kInitialCinBuf = std::cin.rdbuf();

bool is_standard_stdin(std::istream& in) {
    if (&in != &std::cin) {
        return false;
    }
    std::streambuf* const buf = std::cin.rdbuf();
    if (buf == kInitialCinBuf) {
        return true;
    }
#if defined(MCP_HAVE_GLIBCXX_STDIO_FILEBUF)
    if (auto* fb = dynamic_cast<__gnu_cxx::stdio_filebuf<char>*>(buf)) {
        return fb->fd() == STDIN_FILENO;
    }
#endif
    return false;
}

// Reads one newline-delimited message from `in` without buffering an oversized
// line in memory. Returns false on EOF or stream error when no bytes were read.
bool read_stdio_line(std::istream& in, std::string& line, size_t max_bytes, bool& too_long) {
    line.clear();
    too_long = false;
    if (!in) {
        return false;
    }
    if (max_bytes == 0) {
        if (!std::getline(in, line)) {
            return false;
        }
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        return true;
    }

    std::array<char, 4096> chunk;
    bool got_any = false;
    while (true) {
        in.getline(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        if (in.bad()) {
            return false;
        }
        const std::streamsize extracted = in.gcount();
        if (extracted == 0 && (!in.fail() || in.eof())) {
            return got_any;
        }
        const bool hit_buffer_limit = in.fail() && !in.eof() && extracted > 0;
        if (in.fail() && !in.eof() && extracted == 0) {
            return false;
        }
        // getline includes '\n' in gcount() when found, without storing it in chunk.
        size_t payload = static_cast<size_t>(extracted);
        const bool saw_newline = !hit_buffer_limit && !in.eof() && payload > 0;
        if (saw_newline) {
            --payload;
        }
        if (payload > 0 || saw_newline) {
            got_any = true;
        }
        if (!too_long) {
            if (line.size() + payload > max_bytes) {
                if (saw_newline && line.size() + payload == max_bytes + 1 &&
                    payload > 0 && chunk[payload - 1] == '\r') {
                    line.append(chunk.data(), payload - 1);
                } else {
                    too_long = true;
                    line.clear();
                }
            } else if (payload > 0) {
                line.append(chunk.data(), payload);
            }
        }
        if (hit_buffer_limit) {
            in.clear(in.rdstate() & ~std::ios::failbit);
            continue;
        }
        break;
    }
    if (!too_long && !line.empty() && line.back() == '\r') {
        line.pop_back();
    }
    return got_any;
}

#if !defined(_WIN32)
// Interruptible POSIX fd reader using poll() + a self-pipe so stop() or a
// stdout write failure unblocks start_stdio() immediately while stdin is idle.
class stdio_fd_reader {
public:
    explicit stdio_fd_reader(int fd) : fd_(fd) {
        int fds[2];
        if (::pipe(fds) == 0) {
            ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
            ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
            ::fcntl(fds[0], F_SETFL, ::fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
            ::fcntl(fds[1], F_SETFL, ::fcntl(fds[1], F_GETFL, 0) | O_NONBLOCK);
            wake_read_ = fds[0];
            wake_write_ = std::make_shared<wake_handle>(fds[1]);
        }
    }

    ~stdio_fd_reader() {
        if (wake_write_) {
            wake_write_->close_fd();
        }
        if (wake_read_ != -1) {
            ::close(wake_read_);
        }
    }

    bool valid() const { return wake_read_ != -1 && wake_write_ != nullptr; }

    std::function<void()> waker() const {
        auto handle = wake_write_;
        return [handle]() { handle->wake(); };
    }

    bool read_line(std::string& line,
                   size_t max_bytes,
                   bool& too_long,
                   const std::atomic<bool>& running,
                   const std::function<bool()>& output_failed) {
        line.clear();
        too_long = false;
        if (!running || output_failed()) {
            return false;
        }
        while (true) {
            if (!buf_.empty()) {
                const size_t nl = buf_.find('\n');
                if (nl != std::string::npos) {
                    append_chunk(buf_.data(), nl, true, line, max_bytes, too_long);
                    buf_.erase(0, nl + 1);
                    got_any_ = false;
                    strip_cr(line, too_long);
                    return true;
                }
                append_chunk(buf_.data(), buf_.size(), false, line, max_bytes, too_long);
                buf_.clear();
                got_any_ = true;
            }
            if (eof_) {
                if (got_any_) {
                    got_any_ = false;
                    strip_cr(line, too_long);
                    return true;
                }
                return false;
            }
            if (!running || output_failed()) {
                return false;
            }
            pollfd fds[2] = {{fd_, POLLIN, 0}, {wake_read_, POLLIN, 0}};
            const int rc = ::poll(fds, 2, -1);
            if (rc == -1) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            if (!running || output_failed() || (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
                return false;
            }
            if (fds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
                char chunk[4096];
                const ssize_t n = ::read(fd_, chunk, sizeof(chunk));
                if (n < 0) {
                    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                        continue;
                    }
                    return false;
                }
                if (n == 0) {
                    eof_ = true;
                    continue;
                }
                buf_.append(chunk, static_cast<size_t>(n));
            }
        }
    }

private:
    struct wake_handle {
        std::mutex m;
        int fd = -1;
        explicit wake_handle(int f) : fd(f) {}
        void wake() {
            std::lock_guard<std::mutex> lk(m);
            if (fd != -1) {
                const char byte = 1;
                const ssize_t ignored = ::write(fd, &byte, 1);
                (void)ignored;
            }
        }
        void close_fd() {
            std::lock_guard<std::mutex> lk(m);
            if (fd != -1) {
                ::close(fd);
                fd = -1;
            }
        }
    };

    static void append_chunk(const char* data, size_t len, bool saw_newline,
                             std::string& line, size_t max_bytes, bool& too_long) {
        if (too_long || len == 0) {
            return;
        }
        if (max_bytes == 0 || line.size() + len <= max_bytes) {
            line.append(data, len);
        } else if (saw_newline && line.size() + len == max_bytes + 1 && data[len - 1] == '\r') {
            line.append(data, len - 1);
        } else {
            too_long = true;
            line.clear();
        }
    }

    static void strip_cr(std::string& line, bool too_long) {
        if (!too_long && !line.empty() && line.back() == '\r') {
            line.pop_back();
        }
    }

    int fd_;
    int wake_read_ = -1;
    std::shared_ptr<wake_handle> wake_write_;
    std::string buf_;
    bool got_any_ = false;
    bool eof_ = false;
};
#endif

mcp::json request_id_or_null(const mcp::json& message) {
    if (message.is_object() && message.contains("id") && is_valid_jsonrpc_id(message["id"])) {
        return message["id"];
    }
    return nullptr;
}

// Serializes a message for the wire. Host data can hold invalid UTF-8, and a
// plain dump() throws on it, which loses the whole reply.
std::string wire(const mcp::json& message) {
    return message.dump(-1, ' ', false, mcp::json::error_handler_t::replace);
}

std::string sse_message(const mcp::json& message) {
    return "event: message\r\ndata: " + wire(message) + "\r\n\r\n";
}

void set_jsonrpc_error(httplib::Response& res,
                       int status,
                       const mcp::json& id,
                       mcp::error_code code,
                       const std::string& message) {
    res.status = status;
    res.set_content(wire(mcp::response::create_error(id, code, message).to_json()),
                    "application/json");
}

std::string quoted_auth_parameter(const std::string& value) {
    std::string escaped;
    escaped.reserve(value.size() + 2);
    escaped.push_back('"');
    for (char c : value) {
        if (c == '\r' || c == '\n') {
            continue;
        }
        if (c == '\\' || c == '"') {
            escaped.push_back('\\');
        }
        escaped.push_back(c);
    }
    escaped.push_back('"');
    return escaped;
}

std::string mcp_exception_message(const mcp::mcp_exception& exception,
                                  bool expose_error_details,
                                  const std::string& fallback) {
    if (exception.code() == mcp::error_code::internal_error &&
        !expose_error_details) {
        return fallback;
    }
    return exception.what();
}

bool validate_schema_type(const mcp::json& schema,
                          const mcp::json& value,
                          const std::string& path,
                          std::string& error);

static const std::array<const char*, 13> unsupported_keywords = {
    "$ref", "$dynamicRef", "contains", "dependentSchemas", "else", "if",
    "maxContains", "minContains", "patternProperties", "prefixItems",
    "propertyNames", "then", "unevaluatedProperties"
};

// Also unchecked, but they used to be ignored, so tools that work today have
// them. Input schemas only get a warning; output schemas may not use them.
static const std::array<const char*, 4> ignored_keywords = {
    "additionalItems", "dependencies", "dependentRequired", "unevaluatedItems"
};

// std::regex recurses for every character in libstdc++, so a long string from a
// client would overflow the stack and end the process. On Linux a nested pattern
// did so between 4096 and 8192 bytes, and a simple one below 50000.
constexpr size_t max_pattern_input_bytes = 2048;

// Thrown for a value that cannot be checked. It is no answer, so "not", "anyOf"
// and "oneOf" must not take it for a mismatch.
struct unchecked_value : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ---------------------------------------------------------------------------
// Comparing JSON values as JSON Schema means it: 1 equals 1.0, and the order of
// an object's keys does not matter. ordered_json's own operators get both
// wrong, and also mix up large unsigned numbers with negative ones.
// ---------------------------------------------------------------------------

int compare_integer_to_double(bool negative, uint64_t bits, double d) {
    // `bits` holds an int64_t if `negative`, otherwise the value itself.
    if (std::isnan(d)) return 1; // Only a host can make one. It sorts first.
    if (d >= 18446744073709551616.0) return -1; // 2^64
    if (d < -9223372036854775808.0) return 1;   // -2^63
    if (d >= 0) {
        if (negative) return -1;
        const auto whole = static_cast<uint64_t>(d);
        if (bits != whole) return bits < whole ? -1 : 1;
        return static_cast<double>(whole) < d ? -1 : 0;
    }
    if (!negative) return 1;
    const auto value = static_cast<int64_t>(bits);
    const auto whole = static_cast<int64_t>(d); // Rounds towards zero.
    if (value != whole) return value < whole ? -1 : 1;
    return static_cast<double>(whole) > d ? 1 : 0;
}

// Exact, whatever types the numbers are stored as. Negative, zero or positive.
int compare_numbers(const mcp::json& a, const mcp::json& b) {
    if (a.is_number_float() && b.is_number_float()) {
        const double x = a.get<double>(), y = b.get<double>();
        if (std::isnan(x) || std::isnan(y)) return static_cast<int>(std::isnan(y)) - static_cast<int>(std::isnan(x));
        return x < y ? -1 : x > y ? 1 : 0;
    }
    if (a.is_number_float()) {
        return -compare_numbers(b, a);
    }
    const auto is_negative = [](const mcp::json& n) { return !n.is_number_unsigned() && n.get<int64_t>() < 0; };
    const bool a_negative = is_negative(a);
    const auto a_bits = a.get<uint64_t>();
    if (b.is_number_float()) {
        return compare_integer_to_double(a_negative, a_bits, b.get<double>());
    }
    if (a_negative != is_negative(b)) {
        return a_negative ? -1 : 1;
    }
    const auto b_bits = b.get<uint64_t>(); // Two negative numbers keep their order as bits.
    return a_bits < b_bits ? -1 : a_bits > b_bits ? 1 : 0;
}

// A strict total order over all values, so that it is safe to sort with.
int compare_values(const mcp::json& a, const mcp::json& b) {
    if (a.is_number() && b.is_number()) {
        return compare_numbers(a, b);
    }
    // The three ways to store a number count as one type.
    const auto rank = [](const mcp::json& v) {
        return static_cast<int>(v.is_number() ? mcp::json::value_t::number_integer : v.type());
    };
    if (rank(a) != rank(b)) {
        return rank(a) < rank(b) ? -1 : 1;
    }
    if (a.is_boolean()) {
        return static_cast<int>(a.get<bool>()) - static_cast<int>(b.get<bool>());
    }
    if (a.is_string()) {
        return a.get_ref<const std::string&>().compare(b.get_ref<const std::string&>());
    }
    if (a.size() != b.size()) {
        return a.size() < b.size() ? -1 : 1;
    }
    if (a.is_array()) {
        for (size_t i = 0; i < a.size(); ++i) {
            if (const int order = compare_values(a[i], b[i])) return order;
        }
        return 0;
    }
    if (a.is_object()) {
        using member = std::pair<const std::string*, const mcp::json*>;
        const auto sorted = [](const mcp::json& object) {
            std::vector<member> members;
            for (auto it = object.begin(); it != object.end(); ++it) {
                members.emplace_back(&it.key(), &it.value());
            }
            std::sort(members.begin(), members.end(),
                      [](const member& x, const member& y) { return *x.first < *y.first; });
            return members;
        };
        const auto x = sorted(a), y = sorted(b);
        for (size_t i = 0; i < x.size(); ++i) {
            if (const int order = x[i].first->compare(*y[i].first)) return order;
            if (const int order = compare_values(*x[i].second, *y[i].second)) return order;
        }
    }
    return 0;
}

bool has_duplicates(const mcp::json& array) {
    std::vector<const mcp::json*> items;
    items.reserve(array.size());
    for (const auto& item : array) items.push_back(&item);
    std::sort(items.begin(), items.end(),
              [](const mcp::json* a, const mcp::json* b) { return compare_values(*a, *b) < 0; });
    return std::adjacent_find(items.begin(), items.end(), [](const mcp::json* a, const mcp::json* b) {
               return compare_values(*a, *b) == 0;
           }) != items.end();
}

// 1.0 is an integer too. Only up to the range of int64_t, because handlers
// read integers as such.
bool is_integral_double(const mcp::json& value) {
    if (!value.is_number_float()) return false;
    const double d = value.get<double>();
    return d >= -9223372036854775808.0 && d < 9223372036854775808.0 && std::trunc(d) == d;
}

mcp::json as_integer(const mcp::json& value) {
    return is_integral_double(value) ? mcp::json(static_cast<int64_t>(value.get<double>())) : value;
}

bool is_valid_divisor(const mcp::json& divisor) {
    return divisor.is_number() && divisor.get<double>() > 0 && std::isfinite(divisor.get<double>());
}

bool is_multiple_of(const mcp::json& value, const mcp::json& divisor) {
    const auto n = as_integer(value), d = as_integer(divisor);
    if (!n.is_number_float() && !d.is_number_float()) {
        const auto bits = n.get<uint64_t>();
        const bool negative = !n.is_number_unsigned() && n.get<int64_t>() < 0;
        return (negative ? 0 - bits : bits) % d.get<uint64_t>() == 0;
    }
    const double x = n.get<double>(), y = d.get<double>();
    if (!d.is_number_float() && std::trunc(x) != x) {
        return false; // A fraction is no multiple of an integer, however close.
    }
    const double quotient = x / y;
    if (!std::isfinite(quotient)) {
        return std::fmod(x, y) == 0;
    }
    // Decimal fractions such as 0.01 are not exact in binary. Forgive rounding,
    // but never as much as a real remainder.
    const double tolerance = std::min(0.1, 4 * std::numeric_limits<double>::epsilon() * std::abs(quotient));
    return std::abs(quotient - std::round(quotient)) <= tolerance;
}

size_t utf8_code_point_count(const std::string& value) {
    size_t count = 0;
    for (unsigned char c : value) {
        if ((c & 0xc0) != 0x80) {
            ++count;
        }
    }
    return count;
}

bool schema_type_matches(const std::string& type, const mcp::json& value) {
    if (type == "object") return value.is_object();
    if (type == "array") return value.is_array();
    if (type == "string") return value.is_string();
    if (type == "number") return value.is_number();
    if (type == "integer") {
        return value.is_number_integer() || is_integral_double(value);
    }
    if (type == "boolean") return value.is_boolean();
    if (type == "null") return value.is_null();
    return false;
}

bool validate_size_constraint(const mcp::json& schema, const char* keyword,
                              size_t actual, bool minimum, const std::string& path,
                              const char* failure, std::string& error) {
    if (!schema.contains(keyword)) {
        return true;
    }
    // JSON Schema bounds are non-negative integers, and 3.0 is one. A bound
    // that is not one fails closed rather than going silently unenforced.
    const auto& bound = schema[keyword];
    const double limit = bound.is_number() ? bound.get<double>() : -1;
    if (limit < 0 || std::trunc(limit) != limit) {
        error = path + " has invalid " + keyword + " schema";
        return false;
    }
    const auto size = static_cast<double>(actual);
    if (minimum ? size < limit : size > limit) {
        error = path + failure;
        return false;
    }
    return true;
}

bool validate_schema_combinators(const mcp::json& schema,
                                 const mcp::json& value,
                                 const std::string& path,
                                 std::string& error) {
    if (schema.contains("allOf")) {
        if (!schema["allOf"].is_array()) {
            error = path + " has invalid allOf schema";
            return false;
        }
        for (const auto& subschema : schema["allOf"]) {
            if (!validate_schema_type(subschema, value, path, error)) {
                return false;
            }
        }
    }

    if (schema.contains("anyOf")) {
        if (!schema["anyOf"].is_array() || schema["anyOf"].empty()) {
            error = path + " has invalid anyOf schema";
            return false;
        }
        bool matched = false;
        for (const auto& subschema : schema["anyOf"]) {
            std::string ignored;
            if (validate_schema_type(subschema, value, path, ignored)) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            error = path + " must match at least one anyOf schema";
            return false;
        }
    }

    if (schema.contains("oneOf")) {
        if (!schema["oneOf"].is_array() || schema["oneOf"].empty()) {
            error = path + " has invalid oneOf schema";
            return false;
        }
        size_t matches = 0;
        for (const auto& subschema : schema["oneOf"]) {
            std::string ignored;
            if (validate_schema_type(subschema, value, path, ignored)) {
                ++matches;
            }
        }
        if (matches != 1) {
            error = path + " must match exactly one oneOf schema";
            return false;
        }
    }

    if (schema.contains("not")) {
        std::string ignored;
        if (validate_schema_type(schema["not"], value, path, ignored)) {
            error = path + " matches a forbidden schema";
            return false;
        }
    }

    return true;
}

bool validate_object_schema(const mcp::json& schema,
                            const mcp::json& value,
                            const std::string& path,
                            std::string& error) {
    if (!value.is_object()) {
        error = path + " must be an object";
        return false;
    }

    if (!validate_size_constraint(schema, "minProperties", value.size(), true, path,
                                  " has too few properties", error) ||
        !validate_size_constraint(schema, "maxProperties", value.size(), false, path,
                                  " has too many properties", error)) {
        return false;
    }

    if (schema.contains("required") && !schema["required"].is_array()) {
        error = path + " has invalid required schema";
        return false;
    }
    if (schema.contains("required")) {
        for (const auto& required : schema["required"]) {
            if (!required.is_string()) {
                error = path + " has non-string required property";
                return false;
            }
            const auto key = required.get<std::string>();
            if (!value.contains(key)) {
                error = "Missing required parameter '" + key + "'";
                return false;
            }
        }
    }

    if (schema.contains("properties") && !schema["properties"].is_object()) {
        error = path + " has invalid properties schema";
        return false;
    }
    if (schema.contains("properties")) {
        const auto& properties = schema["properties"];
        for (const auto& [key, property_schema] : properties.items()) {
            if (!value.contains(key)) {
                continue;
            }
            if (!validate_schema_type(property_schema, value[key], path + "." + key, error)) {
                return false;
            }
        }
    }

    if (schema.contains("additionalProperties")) {
        const auto& additional = schema["additionalProperties"];
        if (!additional.is_boolean() && !additional.is_object()) {
            error = path + " has invalid additionalProperties schema";
            return false;
        }
        for (const auto& [key, item] : value.items()) {
            const bool declared = schema.contains("properties") &&
                                  schema["properties"].contains(key);
            if (declared) {
                continue;
            }
            if (additional.is_boolean() && !additional.get<bool>()) {
                error = "Unexpected parameter '" + key + "'";
                return false;
            }
            if (additional.is_object() &&
                !validate_schema_type(additional, item, path + "." + key, error)) {
                return false;
            }
        }
    }

    return true;
}

bool validate_schema_type(const mcp::json& schema,
                          const mcp::json& value,
                          const std::string& path,
                          std::string& error) {
    if (schema.is_boolean()) {
        if (schema.get<bool>()) {
            return true;
        }
        error = path + " is not allowed";
        return false;
    }
    if (!schema.is_object()) {
        error = path + " has an invalid JSON Schema";
        return false;
    }

    for (const char* keyword : unsupported_keywords) {
        if (schema.contains(keyword)) {
            error = path + " uses unsupported JSON Schema keyword '" + keyword + "'";
            return false;
        }
    }

    if (schema.contains("const") && compare_values(value, schema["const"]) != 0) {
        error = path + " must equal the schema's const value";
        return false;
    }
    if (schema.contains("enum")) {
        if (!schema["enum"].is_array() || schema["enum"].empty()) {
            error = path + " has invalid enum schema";
            return false;
        }
        bool matched = false;
        for (const auto& candidate : schema["enum"]) {
            if (compare_values(candidate, value) == 0) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            error = path + " must be one of the allowed values";
            return false;
        }
    }

    if (!validate_schema_combinators(schema, value, path, error)) {
        return false;
    }

    if (schema.contains("type")) {
        bool matched = false;
        if (schema["type"].is_string()) {
            const auto expected_type = schema["type"].get<std::string>();
            matched = schema_type_matches(expected_type, value);
            if (!matched) {
                error = path + " must be of type '" + expected_type + "'";
                return false;
            }
        } else if (schema["type"].is_array()) {
            for (const auto& type : schema["type"]) {
                if (!type.is_string()) {
                    error = path + " has invalid type schema";
                    return false;
                }
                if (schema_type_matches(type.get<std::string>(), value)) {
                    matched = true;
                }
            }
        } else {
            error = path + " has invalid type schema";
            return false;
        }
        if (!matched) {
            error = path + " has the wrong type";
            return false;
        }
    }

    if (value.is_object()) {
        return validate_object_schema(schema, value, path, error);
    }

    if (value.is_array()) {
        if (!validate_size_constraint(schema, "minItems", value.size(), true, path,
                                      " has too few items", error) ||
            !validate_size_constraint(schema, "maxItems", value.size(), false, path,
                                      " has too many items", error)) {
            return false;
        }
        if (schema.contains("uniqueItems") && !schema["uniqueItems"].is_boolean()) {
            error = path + " has invalid uniqueItems schema";
            return false;
        }
        if (schema.value("uniqueItems", false)) {
            if (has_duplicates(value)) {
                error = path + " must contain unique items";
                return false;
            }
        }
        if (schema.contains("items")) {
            for (size_t i = 0; i < value.size(); ++i) {
                if (!validate_schema_type(schema["items"], value[i],
                                          path + "[" + std::to_string(i) + "]", error)) {
                    return false;
                }
            }
        }
        return true;
    }

    if (value.is_string()) {
        const auto string_value = value.get<std::string>();
        const size_t length = utf8_code_point_count(string_value);
        if (!validate_size_constraint(schema, "minLength", length, true, path,
                                      " is too short", error) ||
            !validate_size_constraint(schema, "maxLength", length, false, path,
                                      " is too long", error)) {
            return false;
        }
        if (schema.contains("pattern")) {
            if (!schema["pattern"].is_string()) {
                error = path + " has invalid pattern schema";
                return false;
            }
            if (string_value.size() > max_pattern_input_bytes) {
                throw unchecked_value(path + " is too long to check against its pattern");
            }
            try {
                const std::regex pattern(schema["pattern"].get<std::string>());
                if (!std::regex_search(string_value, pattern)) {
                    error = path + " does not match the required pattern";
                    return false;
                }
            } catch (const std::regex_error&) {
                error = path + " has invalid pattern schema";
                return false;
            }
        }
        return true;
    }

    if (value.is_number()) {
        const auto within = [&](const char* keyword, auto accepts, const char* failure) {
            const auto bound = schema.find(keyword);
            if (bound == schema.end()) return true;
            if (!bound->is_number()) {
                error = path + " has invalid " + keyword + " schema";
                return false;
            }
            if (accepts(compare_numbers(value, *bound))) return true;
            error = path + failure;
            return false;
        };
        if (!within("minimum", [](int order) { return order >= 0; }, " is below the minimum") ||
            !within("maximum", [](int order) { return order <= 0; }, " is above the maximum") ||
            !within("exclusiveMinimum", [](int order) { return order > 0; },
                    " must be greater than the exclusive minimum") ||
            !within("exclusiveMaximum", [](int order) { return order < 0; },
                    " must be less than the exclusive maximum")) {
            return false;
        }
        const auto divisor = schema.find("multipleOf");
        if (divisor != schema.end()) {
            if (!is_valid_divisor(*divisor)) {
                error = path + " has invalid multipleOf schema";
                return false;
            }
            if (!is_multiple_of(value, *divisor)) {
                error = path + " must be a multiple of the configured value";
                return false;
            }
        }
    }

    return true;
}

int64_t unix_now() {
    return static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

// Finds what makes a schema unusable whatever the value: subschemas that are not
// schemas, and keywords that validate_schema_type() refuses.
bool schema_is_supported(const mcp::json& schema, const std::string& path, std::string& error, bool strict = true);

// Finds a keyword whose own value is malformed, or returns null.
const char* malformed_keyword(const mcp::json& schema) {
    const auto usable = [&schema](const char* keyword, auto check) {
        const auto it = schema.find(keyword);
        return it == schema.end() || check(*it);
    };
    const auto is_type = [](const mcp::json& type) {
        static const std::array<const char*, 7> types = {
            "object", "array", "string", "number", "integer", "boolean", "null"};
        return type.is_string() &&
               std::find(types.begin(), types.end(), type.get<std::string>()) != types.end();
    };
    const auto is_filled_array = [](const mcp::json& v) { return v.is_array() && !v.empty(); };

    if (!usable("type", [&](const mcp::json& v) {
            return v.is_array() ? !v.empty() && std::all_of(v.begin(), v.end(), is_type) : is_type(v);
        })) return "type";
    if (!usable("required", [](const mcp::json& v) {
            return v.is_array() && std::all_of(v.begin(), v.end(),
                                               [](const mcp::json& key) { return key.is_string(); });
        })) return "required";
    if (!usable("properties", [](const mcp::json& v) { return v.is_object(); })) return "properties";
    if (!usable("uniqueItems", [](const mcp::json& v) { return v.is_boolean(); })) return "uniqueItems";
    for (const char* keyword : {"enum", "allOf", "anyOf", "oneOf"}) {
        if (!usable(keyword, is_filled_array)) return keyword;
    }
    for (const char* keyword : {"minProperties", "maxProperties", "minItems", "maxItems",
                                "minLength", "maxLength"}) {
        if (!usable(keyword, [](const mcp::json& v) {
                const double bound = v.is_number() ? v.get<double>() : -1;
                return bound >= 0 && std::trunc(bound) == bound;
            })) return keyword;
    }
    for (const char* keyword : {"minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum"}) {
        if (!usable(keyword, [](const mcp::json& v) { return v.is_number(); })) return keyword;
    }
    if (!usable("multipleOf", is_valid_divisor)) return "multipleOf";
    if (!usable("pattern", [](const mcp::json& v) {
            if (!v.is_string()) return false;
            try {
                std::regex compiled(v.get<std::string>());
                return true;
            } catch (const std::regex_error&) {
                return false;
            }
        })) return "pattern";
    return nullptr;
}

// Checks a schema and everything in it. With `strict` false, the keywords that
// were always ignored are let through.
bool schema_is_supported(const mcp::json& schema, const std::string& path, std::string& error, bool strict) {
    if (schema.is_boolean()) {
        return true;
    }
    if (!schema.is_object()) {
        error = path + " is not a JSON Schema";
        return false;
    }
    for (const char* keyword : unsupported_keywords) {
        if (schema.contains(keyword)) {
            error = path + " uses unsupported JSON Schema keyword '" + keyword + "'";
            return false;
        }
    }
    for (const char* keyword : ignored_keywords) {
        if (strict && schema.contains(keyword)) {
            error = path + " uses unsupported JSON Schema keyword '" + keyword + "'";
            return false;
        }
    }
    if (const char* keyword = malformed_keyword(schema)) {
        error = path + " has invalid " + keyword + " schema";
        return false;
    }
    for (const char* keyword : {"items", "additionalProperties", "not"}) {
        if (schema.contains(keyword) &&
            !schema_is_supported(schema[keyword], path + "." + keyword, error, strict)) {
            return false;
        }
    }
    for (const char* keyword : {"properties", "allOf", "anyOf", "oneOf"}) {
        if (!schema.contains(keyword)) {
            continue;
        }
        for (const auto& [key, subschema] : schema[keyword].items()) {
            if (!schema_is_supported(subschema, path + "." + keyword + "." + key, error, strict)) {
                return false;
            }
        }
    }
    return true;
}

// Finds what an input schema's check would get wrong rather than refuse. A bad
// subschema normally fails the values that reach it, but "not", "anyOf" and
// "oneOf" take that failure for an answer: "not" would accept everything.
// Also collects the keywords that are ignored.
std::string unsafe_in_combinators(const mcp::json& schema, const std::string& path, std::set<std::string>& ignored) {
    if (!schema.is_object()) {
        return {};
    }
    for (const char* keyword : ignored_keywords) {
        if (schema.contains(keyword)) ignored.insert(keyword);
    }
    std::string error;
    const auto negated = schema.find("not");
    if (negated != schema.end() && !schema_is_supported(*negated, path + ".not", error, false)) {
        return error;
    }
    for (const char* keyword : {"anyOf", "oneOf"}) {
        const auto it = schema.find(keyword);
        if (it == schema.end()) continue;
        if (!it->is_array() || it->empty()) return path + " has invalid " + keyword + " schema";
        for (const auto& subschema : *it) {
            if (!schema_is_supported(subschema, path + "." + keyword, error, false)) return error;
        }
    }
    for (const char* keyword : {"items", "additionalProperties", "not"}) {
        const auto it = schema.find(keyword);
        if (it == schema.end()) continue;
        error = unsafe_in_combinators(*it, path + "." + keyword, ignored);
        if (!error.empty()) return error;
    }
    for (const char* keyword : {"properties", "allOf", "anyOf", "oneOf"}) {
        const auto it = schema.find(keyword);
        if (it == schema.end() || !it->is_structured()) continue;
        for (const auto& subschema : *it) {
            error = unsafe_in_combinators(subschema, path + "." + keyword, ignored);
            if (!error.empty()) return error;
        }
    }
    return {};
}

bool validate_value(const mcp::json& schema, const mcp::json& value, const std::string& path, std::string& error) {
    try {
        return validate_schema_type(schema, value, path, error);
    } catch (const unchecked_value& e) {
        error = e.what();
        return false;
    }
}

// Gives handlers a real integer where the schema asks for one and the client
// sent, say, 5.0. The value has passed the schema.
void convert_integers(const mcp::json& schema, mcp::json& value) {
    if (!schema.is_object()) {
        return;
    }
    const auto type = schema.find("type");
    const auto lists = [&](const char* name) {
        return type->is_array() && std::find(type->begin(), type->end(), name) != type->end();
    };
    if (type != schema.end() && (*type == "integer" || (lists("integer") && !lists("number")))) {
        value = as_integer(value);
    }
    const auto all = schema.find("allOf");
    if (all != schema.end()) {
        for (const auto& subschema : *all) convert_integers(subschema, value);
    }
    for (const char* keyword : {"anyOf", "oneOf"}) {
        const auto it = schema.find(keyword);
        if (it == schema.end()) continue;
        std::string ignored;
        for (const auto& subschema : *it) {
            if (validate_value(subschema, value, "", ignored)) convert_integers(subschema, value);
        }
    }
    if (value.is_array() && schema.contains("items")) {
        for (auto& item : value) convert_integers(schema["items"], item);
    }
    if (!value.is_object()) {
        return;
    }
    const auto properties = schema.find("properties");
    const auto additional = schema.find("additionalProperties");
    for (auto it = value.begin(); it != value.end(); ++it) {
        if (properties != schema.end() && properties->contains(it.key())) {
            convert_integers((*properties)[it.key()], it.value());
        } else if (additional != schema.end()) {
            convert_integers(*additional, it.value());
        }
    }
}

// Why a handler's result may not be sent, or an empty string.
std::string tool_result_problem(const mcp::tool& tool, const mcp::tool_result& result) {
    if (!result.content.is_array()) {
        return "content must be an array";
    }
    if (!result.meta.is_null() && !result.meta.is_object()) {
        return "meta must be an object";
    }
    const auto& structured = result.structured_content;
    if (!structured.is_null() && !structured.is_object()) {
        return "structured_content must be an object";
    }
    if (tool.output_schema.is_null() || result.is_error) {
        return {};
    }
    if (structured.is_null()) {
        return "the tool has an output schema but returned no structured_content";
    }
    std::string error;
    validate_value(tool.output_schema, structured, "structuredContent", error);
    return error;
}

bool validate_tool_arguments(const mcp::json& schema,
                             const mcp::json& args,
                             std::string& error) {
    return validate_value(schema, args, "arguments", error);
}

// Marks threads that run on a server's behalf: its HTTP and legacy pool
// workers, heartbeat and maintenance threads, and whichever thread is running
// its shutdown. Shutdown joins those threads, so stop() and ~server() must
// know when they are on one. Marking the threads, not each callback entry
// point, covers every callback a thread runs, including future ones.
thread_local const mcp::server* current_server = nullptr;
struct server_thread_scope {
    const mcp::server* previous;
    explicit server_thread_scope(const mcp::server* owner) : previous(current_server) {
        current_server = owner;
    }
    ~server_thread_scope() { current_server = previous; }
};

// The threads for HTTP connections, with each request marked as running on a server thread. They start
// on demand: an open SSE stream holds one for its lifetime, so the limit must be high, and httplib's
// own pool starts all of them with the server.
class server_task_queue : public httplib::TaskQueue {
  public:
    server_task_queue(const mcp::server* owner, unsigned int threads, size_t max_queued)
        : owner_(owner), pool_(std::make_unique<mcp::thread_pool>(threads, max_queued)) {}
    bool enqueue(std::function<void()> fn) override {
        try {
            pool_->enqueue([owner = owner_, fn = std::move(fn)] {
                server_thread_scope scope(owner);
                fn();
            });
            return true;
        } catch (const std::runtime_error&) {
            return false; // the queue is full, or the system has no thread: httplib closes the socket
        }
    }
    void shutdown() override { pool_.reset(); }

  private:
    const mcp::server* owner_;
    std::unique_ptr<mcp::thread_pool> pool_;
};
} // anonymous namespace

namespace mcp {

struct server::stdio_sink {
    std::mutex mutex;
    std::ostream* out = nullptr;
    std::function<void()> on_fail;
    bool failed = false;

    explicit stdio_sink(std::ostream* stream, std::function<void()> fail_cb = {})
        : out(stream), on_fail(std::move(fail_cb)) {}

    bool write_line(const std::string& json_line) {
        std::function<void()> notify;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!out || failed) {
                return false;
            }
            (*out) << json_line << '\n' << std::flush;
            if (!(*out)) {
                failed = true;
                notify = on_fail;
            } else {
                return true;
            }
        }
        if (notify) {
            notify();
        }
        return false;
    }

    bool has_failed() {
        std::lock_guard<std::mutex> lock(mutex);
        return failed;
    }

    void detach() {
        std::lock_guard<std::mutex> lock(mutex);
        out = nullptr;
        on_fail = {};
    }
};

server::server(const server::configuration& conf)
    : host_(conf.host)
    , port_(conf.port)
    , name_(conf.name)
    , version_(conf.version)
    , sse_endpoint_(conf.sse_endpoint)
    , msg_endpoint_(conf.msg_endpoint)
    , mcp_endpoint_(conf.mcp_endpoint)
    , thread_pool_(conf.threadpool_size, conf.max_queued_tasks)
    , max_sessions_(conf.max_sessions)
    , session_timeout_(conf.session_timeout)
    , stdio_eof_grace_ms_(conf.stdio_eof_grace_ms)
    , allowed_origins_(conf.allowed_origins)
    , enable_legacy_sse_transport_(conf.enable_legacy_sse_transport)
    , expose_error_details_(conf.expose_error_details)
    , auth_resource_metadata_url_(conf.auth_resource_metadata_url)
    , max_request_body_size_(conf.max_request_body_size)
    , max_json_depth_(conf.max_json_depth)
    , max_queued_http_requests_(conf.max_queued_http_requests)
    , http_thread_pool_size_(conf.http_thread_pool_size > 0 ? conf.http_thread_pool_size : 64)
{
    #ifdef MCP_SSL
    if (conf.ssl.server_cert_path && conf.ssl.server_private_key_path) {
        if (!file_exists(*conf.ssl.server_cert_path)) {
            LOG_ERROR("SSL certificate file '", *conf.ssl.server_cert_path, "' not found");
        }

        if (!file_exists(*conf.ssl.server_private_key_path)) {
            LOG_ERROR("SSL key file '", *conf.ssl.server_private_key_path, "' not found");
        }

        http_server_ = std::make_unique<httplib::SSLServer>(conf.ssl.server_cert_path->c_str(),
            conf.ssl.server_private_key_path->c_str());
    } else {
        http_server_ = std::make_unique<httplib::Server>();
    }
    #else
     http_server_ = std::make_unique<httplib::Server>();
    #endif

    // Override httplib's default task queue (max(8, hardware_concurrency()-1)).
    // Each active SSE chunked content provider parks one httplib worker for
    // the lifetime of the stream, which on small embedded hosts (4-core
    // NanoPi) means a handful of concurrent clients can starve the server of
    // capacity to handle anything else — including the POST traffic those
    // same SSE clients depend on. Setting our own pool size decouples the
    // ceiling from hardware_concurrency.
    unsigned int pool_size = http_thread_pool_size_;
    size_t max_queued_http_requests = max_queued_http_requests_;
    http_server_->new_task_queue = [this, pool_size,
                                    max_queued_http_requests]() -> httplib::TaskQueue* {
        return new server_task_queue(this, pool_size, max_queued_http_requests);
    };

    if (max_request_body_size_ > 0) {
        http_server_->set_payload_max_length(max_request_body_size_);
    }

    http_server_->set_exception_handler([this](const httplib::Request& req,
                                               httplib::Response& res,
                                               std::exception_ptr ep) {
        try {
            if (ep) {
                std::rethrow_exception(ep);
            }
        } catch (const std::exception& e) {
            LOG_ERROR("Unhandled HTTP handler exception: ", e.what());
        } catch (...) {
            LOG_ERROR("Unhandled unknown HTTP handler exception");
        }

        if (origin_is_allowed(req)) {
            set_cors_headers(req, res, "GET, POST, DELETE, OPTIONS");
        }
        set_jsonrpc_error(res, 500, nullptr, error_code::internal_error, "Internal error");
    });
}

server::~server() {
    if (current_server == this) {
        // Shutdown joins this thread and then frees state it is still using.
        LOG_ERROR("mcp::server destroyed from one of its own threads; "
                  "destroy it from a thread the server does not own");
        std::terminate();
    }
    stop();
}


bool server::start(bool blocking) {
    if (stop_in_progress_ || stdio_active_) {
        return false;
    }
    if (running_) {
        return true;  // Already running
    }
    
    LOG_INFO("Starting MCP server on ", host_, ":", port_);
    
    // Setup CORS handling
    http_server_->Options(".*", [this](const httplib::Request& req, httplib::Response& res) {
        if (!origin_is_allowed(req)) {
            res.status = 403;
            res.set_content("{\"error\":\"Forbidden origin\"}", "application/json");
            return;
        }
        set_cors_headers(req, res, "GET, POST, DELETE, OPTIONS");
        res.status = 204; // No Content
    });

    if (enable_legacy_sse_transport_) {
        // Setup JSON-RPC endpoint (legacy HTTP+SSE transport)
        http_server_->Post(msg_endpoint_.c_str(), [this](const httplib::Request& req, httplib::Response& res) {
            this->handle_jsonrpc(req, res);
            LOG_INFO(req.remote_addr, ":", req.remote_port, " - \"POST ", req.path, " HTTP/1.1\" ", res.status);
        });

        // Setup SSE endpoint (legacy 2024-11-05 transport)
        http_server_->Get(sse_endpoint_.c_str(), [this](const httplib::Request& req, httplib::Response& res) {
            this->handle_sse(req, res);
            LOG_INFO(req.remote_addr, ":", req.remote_port, " - \"GET ", req.path, " HTTP/1.1\" ", res.status);
        });
    }

    // Streamable HTTP transport (2025-03-26)
    http_server_->Post(mcp_endpoint_.c_str(), [this](const httplib::Request& req, httplib::Response& res) {
        this->handle_mcp_post(req, res);
        LOG_INFO(req.remote_addr, ":", req.remote_port, " - \"POST ", req.path, " HTTP/1.1\" ", res.status);
    });

    http_server_->Get(mcp_endpoint_.c_str(), [this](const httplib::Request& req, httplib::Response& res) {
        this->handle_mcp_get(req, res);
        LOG_INFO(req.remote_addr, ":", req.remote_port, " - \"GET ", req.path, " HTTP/1.1\" ", res.status);
    });

    http_server_->Delete(mcp_endpoint_.c_str(), [this](const httplib::Request& req, httplib::Response& res) {
        this->handle_mcp_delete(req, res);
        LOG_INFO(req.remote_addr, ":", req.remote_port, " - \"DELETE ", req.path, " HTTP/1.1\" ", res.status);
    });
    
    start_maintenance_thread();

    // SO_REUSEADDR only -- explicitly NOT httplib's default, which sets
    // SO_REUSEPORT wherever the platform defines it (Linux, macOS). Under
    // SO_REUSEPORT a second process binds the same port happily and the
    // kernel load-balances connections between them, so two servers both
    // report success and each sees an arbitrary half of the traffic. For a
    // control interface that is worse than failing: the operator gets a
    // server that works when tested and drops requests in production.
    //
    // SO_REUSEADDR keeps the property actually wanted -- rebinding a port
    // left in TIME_WAIT by a previous run, so a restart does not have to
    // wait -- while still refusing a port another live listener holds.
    http_server_->set_socket_options([](socket_t sock) {
        int yes = 1;
#ifdef _WIN32
        setsockopt(sock,
                   SOL_SOCKET,
                   SO_REUSEADDR,
                   reinterpret_cast<const char*>(&yes),
                   sizeof(yes));
#else
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif
    });

    // Bind on THIS thread, so start() returns the bind outcome as a fact.
    //
    // listen() bundles bind and accept-loop, so running it on the worker
    // made failure observable only asynchronously: start() returned true
    // for a server that never bound, and a host could do no better than
    // poll is_running() or probe the port with a TCP connect. Neither is
    // sound -- the listener may not have reached its failure yet, and on
    // platforms that set SO_REUSEPORT a successful connect does not even
    // prove who owns the port. bind_to_port() answers definitively before
    // any of that guesswork starts.
    if (!http_server_->bind_to_port(host_.c_str(), port_)) {
        stop_maintenance_thread();
        LOG_ERROR("Failed to bind ", host_, ":", port_);
        return false;
    }

    // Set before spawning, not after. The old order let a listener that
    // failed instantly clear running_ and then have it overwritten with
    // true by this thread, latching "running" onto a dead server.
    running_ = true;
    started_ = true;

    auto listener = std::make_shared<std::promise<bool>>();
    auto listened = listener->get_future();
    server_thread_ = std::make_unique<std::thread>([this, listener]() {
        LOG_INFO("Serving on ", host_, ":", port_);
        const bool clean = http_server_->listen_after_bind();
        if (!clean) {
            LOG_ERROR("Accept loop ended unexpectedly on ", host_, ":", port_);
            http_server_->decommission();
            running_ = false;
            stop_maintenance_thread();
        }
        listener->set_value(clean);
    });
    // httplib::stop() only closes a running accept loop. A successful bind
    // alone is insufficient: an immediate stop could otherwise happen
    // before listen_after_bind sets its running flag, and then join forever.
    http_server_->wait_until_ready();
    if (!blocking) {
        return running_;
    }
    // Blocking mode waits for the same listener thread instead of serving
    // on this one, so stop() can join the request workers in both modes.
    LOG_INFO("Starting server in blocking mode");
    return listened.get();
}

void server::start_stdio() {
    // Untie std::cin and std::cerr from std::cout for the duration of stdio
    // serving so LOG_* lines and stdin reads never flush std::cout outside
    // stdio_sink's lock (critical if the host uses sync_with_stdio(false)).
    struct untie_guard {
        std::ostream* cin_tie;
        std::ostream* cerr_tie;
        untie_guard() : cin_tie(std::cin.tie(nullptr)), cerr_tie(std::cerr.tie(nullptr)) {}
        ~untie_guard() {
            std::cin.tie(cin_tie);
            std::cerr.tie(cerr_tie);
        }
    } untie;
    start_stdio(std::cin, std::cout);
}

void server::start_stdio(std::istream& in, std::ostream& out) {
    struct pending_state {
        std::mutex mutex;
        std::condition_variable cv;
        size_t count = 0;

        void add() {
            std::lock_guard<std::mutex> lk(mutex);
            ++count;
        }
        void done() {
            std::lock_guard<std::mutex> lk(mutex);
            if (--count == 0) {
                cv.notify_all();
            }
        }
        bool wait_for(std::chrono::milliseconds grace) {
            std::unique_lock<std::mutex> lk(mutex);
            return cv.wait_for(lk, grace, [this] { return count == 0; });
        }
        void wait_all() {
            std::unique_lock<std::mutex> lk(mutex);
            cv.wait(lk, [this] { return count == 0; });
        }
    };

#if !defined(_WIN32)
    std::unique_ptr<stdio_fd_reader> fd_reader;
    if (is_standard_stdin(in)) {
        auto candidate = std::make_unique<stdio_fd_reader>(STDIN_FILENO);
        if (candidate->valid()) {
            fd_reader = std::move(candidate);
        }
    }
    const std::function<void()> waker = fd_reader ? fd_reader->waker() : std::function<void()>{};
#else
    const std::function<void()> waker;
#endif

    std::string session_id;
    std::shared_ptr<stdio_sink> sink;
    {
        std::unique_lock<std::mutex> stop_lock(stop_mutex_);
        // Finish any deferred stop() from a previous session before checking state.
        while (true) {
            stop_cv_.wait(stop_lock, [this] { return !stop_in_progress_; });
            if (!deferred_stop_thread_.joinable()) {
                break;
            }
            std::thread finished = std::move(deferred_stop_thread_);
            stop_lock.unlock();
            finished.join();
            stop_lock.lock();
        }
        if (started_ || running_ || stdio_active_) {
            LOG_WARNING("Cannot start stdio transport: server is already running");
            return;
        }
        session_id = generate_session_id();
        sink = std::make_shared<stdio_sink>(&out, waker);
        auto dispatcher = std::make_shared<event_dispatcher>();
        dispatcher->update_activity();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stdio_session_id_ = session_id;
            stdio_sink_ = sink;
            stdio_wake_ = waker;
            session_dispatchers_[session_id] = std::move(dispatcher);
            running_ = true;
            started_ = true;
            stdio_active_ = true;
        }
    }

    auto pending = std::make_shared<pending_state>();

    auto erase_in_flight = [this, session_id](const std::string& rid) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto session = in_flight_requests_.find(session_id);
        if (session != in_flight_requests_.end()) {
            session->second.erase(rid);
            if (session->second.empty()) {
                in_flight_requests_.erase(session);
            }
        }
    };

    // Guaranteed teardown even if an unexpected exception escapes the loop.
    // Notifies stop_impl() via stdio_done_cv_ as its very last action so stop()
    // never returns while this stack frame is still touching `this` or `out`.
    struct stdio_teardown {
        server* self;
        std::string session_id;
        std::shared_ptr<stdio_sink> sink;
        std::shared_ptr<pending_state> pending;

        ~stdio_teardown() {
            // If stdout already broke or stop() already cleared running_, cancel
            // immediately. On normal EOF, give pipelined handlers a bounded
            // grace period to finish before cancelling so a handler polling
            // is_cancelled() cannot leave an orphan process.
            if (sink->has_failed() || !self->running_) {
                {
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    self->running_ = false;
                }
                pending->wait_all();
            } else {
                const auto grace = std::chrono::milliseconds(self->stdio_eof_grace_ms_);
                if (grace.count() == 0 || !pending->wait_for(grace)) {
                    {
                        std::lock_guard<std::mutex> lock(self->mutex_);
                        self->running_ = false;
                    }
                    pending->wait_all();
                }
            }

            {
                std::lock_guard<std::mutex> lock(self->mutex_);
                self->running_ = false;
                if (self->stdio_session_id_ == session_id) {
                    self->stdio_session_id_.clear();
                    self->stdio_sink_.reset();
                    self->stdio_wake_ = {};
                }
            }
            {
                server_thread_scope scope(self);
                self->close_session(session_id);
            }
            sink->detach();

            {
                std::lock_guard<std::mutex> stop_lock(self->stop_mutex_);
                if (!self->stop_in_progress_) {
                    self->started_ = false;
                }
                self->stdio_active_ = false;
                // Notify while holding stop_mutex_ so stop() cannot wake,
                // return, and let the caller destroy `self` (and stdio_done_cv_)
                // before notify_all() finishes.
                self->stdio_done_cv_.notify_all();
            }
        }
    } teardown{this, session_id, sink, pending};

    {
        server_thread_scope scope(this);
        bool initialized_seen = false;
        std::string line;
        bool too_long = false;

        auto send_error = [&](const json& id, error_code code, const std::string& message) {
            return sink->write_line(wire(response::create_error(id, code, message).to_json()));
        };

        auto read_next = [&]() -> bool {
#if !defined(_WIN32)
            if (fd_reader) {
                return fd_reader->read_line(line, max_request_body_size_, too_long, running_,
                                            [&sink]() { return sink->has_failed(); });
            }
#endif
            return read_stdio_line(in, line, max_request_body_size_, too_long);
        };

        while (running_ && !sink->has_failed() && read_next()) {
            if (!running_) {
                break;
            }
            if (too_long) {
                if (!send_error(nullptr, error_code::invalid_request,
                                "Message exceeds maximum size")) {
                    break;
                }
                continue;
            }
            if (line.empty()) {
                continue;
            }
            const auto too_deep = nesting_error(line);
            if (!too_deep.empty()) {
                if (!send_error(nullptr, error_code::invalid_request, too_deep)) {
                    break;
                }
                continue;
            }

            json req_json;
            try {
                req_json = json::parse(line);
            } catch (const std::exception& e) {
                const std::string message =
                    expose_error_details_ ? std::string("Parse error: ") + e.what() : "Parse error";
                if (!send_error(nullptr, error_code::parse_error, message)) {
                    break;
                }
                continue;
            }

            // Client JSON-RPC responses (e.g. to server-initiated ping) are ignored.
            if (req_json.is_object() &&
                req_json.contains("jsonrpc") && req_json["jsonrpc"].is_string() &&
                req_json["jsonrpc"] == "2.0" &&
                !req_json.contains("method") &&
                req_json.contains("id") && is_strict_jsonrpc_id(req_json["id"]) &&
                (req_json.contains("result") || req_json.contains("error"))) {
                continue;
            }

            const bool has_id = req_json.is_object() && req_json.contains("id");
            const bool valid_id = has_id && is_strict_jsonrpc_id(req_json["id"]);
            const bool valid_envelope =
                req_json.is_object() &&
                req_json.contains("jsonrpc") && req_json["jsonrpc"].is_string() &&
                req_json["jsonrpc"] == "2.0" &&
                req_json.contains("method") && req_json["method"].is_string() &&
                !req_json["method"].get<std::string>().empty() &&
                (!has_id || valid_id) &&
                (!req_json.contains("params") || req_json["params"].is_object());

            if (!valid_envelope) {
                if (!send_error(valid_id ? req_json["id"] : json(nullptr),
                                error_code::invalid_request,
                                "Invalid JSON-RPC request")) {
                    break;
                }
                continue;
            }

            request req;
            req.jsonrpc = "2.0";
            req.id = has_id ? req_json["id"] : json(nullptr);
            req.method = req_json["method"].get<std::string>();
            if (req_json.contains("params")) {
                req.params = req_json["params"];
            }

            touch_session(session_id, "stdio");

            if (req.method == "initialize") {
                if (req.is_notification()) {
                    if (!send_error(nullptr, error_code::invalid_request,
                                    "initialize must have an id")) {
                        break;
                    }
                    continue;
                }
                if (initialized_seen) {
                    if (!send_error(req.id, error_code::invalid_request,
                                    "Session already initialized")) {
                        break;
                    }
                    continue;
                }
                json res;
                try {
                    res = handle_initialize(req, session_id, "stdio");
                } catch (const std::exception& e) {
                    LOG_ERROR("Exception during stdio initialize: ", e.what());
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        session_clients_.erase(session_id);
                        session_protocol_versions_.erase(session_id);
                    }
                    res = response::create_error(
                        req.id, error_code::internal_error,
                        expose_error_details_ ? "Internal error: " + std::string(e.what())
                                              : "Internal error")
                              .to_json();
                } catch (...) {
                    LOG_ERROR("Unknown exception during stdio initialize");
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        session_clients_.erase(session_id);
                        session_protocol_versions_.erase(session_id);
                    }
                    res = response::create_error(
                        req.id, error_code::internal_error, "Internal error")
                              .to_json();
                }
                if (!res.contains("error")) {
                    initialized_seen = true;
                }
                if (!sink->write_line(wire(res))) {
                    break;
                }
                continue;
            }

            // Built-in state mutations run synchronously so pipelined requests
            // observe them immediately and cancellation interrupts running tools.
            if (req.is_notification()) {
                if (req.method == "notifications/initialized") {
                    if (initialized_seen) {
                        process_request(req, session_id, "stdio");
                    }
                    continue;
                }
                if (req.method == "notifications/cancelled") {
                    process_request(req, session_id, "stdio");
                    continue;
                }
                pending->add();
                try {
                    thread_pool_.enqueue([this, req = std::move(req), session_id, pending]() {
                        server_thread_scope worker_scope(this);
                        struct task_guard {
                            std::shared_ptr<pending_state> p;
                            ~task_guard() { p->done(); }
                        } guard{pending};
                        process_request(req, session_id, "stdio");
                    });
                } catch (const std::exception& e) {
                    LOG_WARNING("Failed to enqueue stdio notification: ", e.what());
                    pending->done();
                }
                continue;
            }

            const std::string rid = req.id.dump();
            if (req.method == "ping" ||
                req.method == "logging/setLevel" ||
                req.method == "resources/subscribe" ||
                req.method == "resources/unsubscribe") {
                bool duplicate_id = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    const auto session = in_flight_requests_.find(session_id);
                    duplicate_id = session != in_flight_requests_.end() &&
                                   session->second.count(rid) != 0;
                }
                if (duplicate_id) {
                    if (!send_error(req.id, error_code::invalid_request, "Duplicate request id")) {
                        break;
                    }
                    continue;
                }
                const json res = process_request(req, session_id, "stdio");
                if (!res.is_null() && !sink->write_line(wire(res))) {
                    break;
                }
                continue;
            }

            if (!is_session_initialized(session_id)) {
                if (!send_error(req.id, error_code::invalid_request, "Session not initialized")) {
                    break;
                }
                continue;
            }

            // Dispatch requests on the pool so concurrent calls and
            // notifications/cancelled are never blocked by a slow handler.
            bool duplicate_id = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!running_ || session_dispatchers_.count(session_id) == 0) {
                    break;
                }
                auto& session_in_flight = in_flight_requests_[session_id];
                if (session_in_flight.count(rid) != 0) {
                    duplicate_id = true;
                } else {
                    session_in_flight.emplace(rid, false);
                }
            }
            if (duplicate_id) {
                if (!send_error(req.id, error_code::invalid_request, "Duplicate request id")) {
                    break;
                }
                continue;
            }

            pending->add();
            const json req_id = req.id;
            try {
                thread_pool_.enqueue([this, req = std::move(req), session_id, rid, sink, pending,
                                      erase_in_flight]() {
                    server_thread_scope worker_scope(this);
                    struct task_guard {
                        const std::string& rid;
                        const decltype(erase_in_flight)& clear_id;
                        std::shared_ptr<pending_state> p;
                        ~task_guard() {
                            clear_id(rid);
                            p->done();
                        }
                    } guard{rid, erase_in_flight, pending};

                    const json res = process_request(req, session_id, "stdio");
                    if (!res.is_null()) {
                        sink->write_line(wire(res));
                    }
                });
            } catch (const std::exception& e) {
                LOG_WARNING("Failed to enqueue stdio request: ", e.what());
                erase_in_flight(rid);
                pending->done();
                if (!send_error(req_id, error_code::internal_error, "Server busy")) {
                    break;
                }
            }
        }
    }
}

void server::stop() {
    // Clears stop_in_progress_ however the shutdown ends, so a throw cannot
    // leave start() refusing and every later stop() waiting forever.
    struct stop_guard {
        server& self;
        ~stop_guard() {
            {
                std::lock_guard<std::mutex> lock(self.stop_mutex_);
                self.stop_in_progress_ = false;
            }
            self.stop_cv_.notify_all();
        }
    };

    std::unique_lock<std::mutex> lock(stop_mutex_);
    if (current_server == this) {
        // Shutdown joins this thread, so it cannot wait for shutdown. Hand it
        // to a thread of its own; a shutdown already running covers this call.
        if (stop_in_progress_) {
            return;
        }
        if (deferred_stop_thread_.joinable()) {
            deferred_stop_thread_.join(); // Finished: it cleared stop_in_progress_.
        }
        // Report stopped at once, as a stop() that waits would. stop_impl()
        // repeats this under mutex_, which orders it with session admission.
        running_ = false;
        stop_in_progress_ = true;
        try {
            deferred_stop_thread_ = std::thread([this] {
                stop_guard guard{*this};
                try {
                    stop_impl();
                } catch (const std::exception& e) {
                    LOG_ERROR("Exception while stopping MCP server: ", e.what());
                } catch (...) {
                    LOG_ERROR("Unknown exception while stopping MCP server");
                }
            });
        } catch (...) {
            stop_in_progress_ = false;
            throw;
        }
        return;
    }

    // Wait out any shutdown already running, re-checking after each join: a
    // callback can start another one while the lock is released.
    while (true) {
        stop_cv_.wait(lock, [this] { return !stop_in_progress_; });
        if (!deferred_stop_thread_.joinable()) {
            break;
        }
        std::thread finished = std::move(deferred_stop_thread_);
        lock.unlock();
        finished.join();
        lock.lock();
    }
    if (!started_) {
        return; // Never started, or a shutdown already completed since.
    }
    stop_in_progress_ = true;
    lock.unlock();
    stop_guard guard{*this};
    stop_impl();
}

void server::stop_impl() {
    // Cleanup hooks below may call stop() again. On a marked thread that sees
    // the shutdown in progress and returns, instead of waiting on itself.
    server_thread_scope scope(this);

    // Admission checks and publishing new sessions use this same mutex.
    // is_cancelled() reports true from here on.
    std::function<void()> wake_stdio;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
        wake_stdio = stdio_wake_;
    }
    if (wake_stdio) {
        wake_stdio();
    }
    http_server_->stop();
    stop_maintenance_thread();

    std::vector<std::string> sessions;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : session_dispatchers_) {
            sessions.push_back(entry.first);
        }
    }
    // close_session owns exactly-once state removal and invokes host hooks
    // outside mutex_. Hooks run before the waits below, so a hook can cancel
    // the callbacks those waits are for.
    for (const auto& session_id : sessions) {
        close_session(session_id);
    }

    // The HTTP listener joins its request workers. Admission is already shut
    // down, and closing dispatchers wakes workers serving SSE responses.
    if (server_thread_ && server_thread_->joinable()) {
        server_thread_->join();
    }

    std::map<std::string, sse_thread> threads;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        threads.swap(sse_threads_);
    }
    for (auto& entry : threads) {
        if (entry.second.worker && entry.second.worker->joinable()) {
            entry.second.worker->join();
        }
    }

    // Accepted legacy requests may still be running or queued. The host frees
    // what they use once stop() returns, so they must finish first. Nothing
    // can enqueue more: the HTTP workers that do are joined above.
    thread_pool_.wait_idle();

    // Wait for start_stdio() to finish its teardown before stop() returns, so
    // destroying the server right after stop() cannot race with the stdio loop.
    {
        std::unique_lock<std::mutex> lock(stop_mutex_);
        stdio_done_cv_.wait(lock, [this] { return !stdio_active_; });
    }
    started_ = false;
    LOG_INFO("MCP server stopped");
}

void server::reap_finished_sse_threads() {
    std::vector<std::unique_ptr<std::thread>> finished;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = sse_threads_.begin(); it != sse_threads_.end();) {
            if (it->second.finished.wait_for(std::chrono::seconds(0)) ==
                std::future_status::ready) {
                finished.push_back(std::move(it->second.worker));
                it = sse_threads_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& thread : finished) {
        if (thread && thread->joinable()) {
            thread->join();
        }
    }
}

bool server::is_running() const {
    return running_;
}

void server::set_server_info(const std::string& name, const std::string& version) {
    std::lock_guard<std::mutex> lock(mutex_);
    name_ = name;
    version_ = version;
}

void server::set_capabilities(const json& capabilities) {
    std::lock_guard<std::mutex> lock(mutex_);
    capabilities_ = capabilities.is_null() ? json::object() : capabilities;
    // An advertised feature must answer even while nothing is registered yet:
    // "Method not found" would tell the client that it does not exist.
    if (capabilities_.is_object()) {
        const auto advertised = [this](const char* kind) {
            const auto capability = capabilities_.find(kind);
            return capability != capabilities_.end() && capability->is_object();
        };
        if (advertised("tools")) install_tool_methods();
        if (advertised("resources")) install_resource_methods();
        if (advertised("prompts")) install_prompt_methods();
    }
}

void server::set_instructions(const std::string& instructions) {
    std::lock_guard<std::mutex> lock(mutex_);
    instructions_ = instructions;
}

void server::register_method(const std::string& method, method_handler handler) {
    add_method(method, adapt_legacy(std::move(handler)));
}

void server::add_method(const std::string& method, context_method_handler handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    // Swapped so that the old handler is destroyed after the lock is released.
    method_handlers_[method].swap(handler);
}

void server::register_notification(const std::string& method, notification_handler handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    notification_handlers_[method].swap(handler);
}

// Simple URI template matching: extracts {param} segments from a template.
// e.g. "myapp://items/{id}" matches "myapp://items/abc" with params["id"]="abc"
static bool percent_decode(const std::string& text, std::string& decoded) {
    const auto digit = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    decoded.clear();
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '%') {
            decoded += text[i];
            continue;
        }
        const int high = i + 2 < text.size() ? digit(text[i + 1]) : -1;
        const int low = i + 2 < text.size() ? digit(text[i + 2]) : -1;
        if (high < 0 || low < 0 || high + low == 0) {
            return false; // A broken escape, or a NUL, which would cut a C string short.
        }
        decoded += static_cast<char>(high * 16 + low);
        i += 2;
    }
    return true;
}

// Matches a URI against a template with {name} and {+name} variables, and
// percent-decodes their values. A value is never empty. It holds no '/', unless
// it is a {+name} or the last variable with no '/' right after it, so that
// "file:///{path}" finds nested files. Earlier variables take as little as they
// can. The time is linear in the URI for each part of the template.
static bool match_uri_template(const std::string& tmpl,
                               const std::string& uri,
                               std::map<std::string, std::string>& params)
{
    constexpr size_t max_uri_bytes = 8192;
    params.clear();
    if (uri.size() > max_uri_bytes) {
        return false;
    }

    struct part {
        std::string text; // A literal, or a variable's name.
        bool variable;
        bool spans_slash;
    };
    std::vector<part> parts;
    for (size_t at = 0; at < tmpl.size();) {
        if (tmpl[at] != '{') {
            const size_t end = std::min(tmpl.find('{', at), tmpl.size());
            parts.push_back({tmpl.substr(at, end - at), false, false});
            at = end;
            continue;
        }
        const size_t end = tmpl.find('}', at);
        if (end == std::string::npos) {
            return false;
        }
        const bool reserved = tmpl[at + 1] == '+';
        const bool last = tmpl.find('{', end) == std::string::npos;
        const bool before_slash = end + 1 < tmpl.size() && tmpl[end + 1] == '/';
        const size_t name = at + (reserved ? 2 : 1);
        parts.push_back({tmpl.substr(name, end - name), true, reserved || (last && !before_slash)});
        at = end + 1;
    }

    // matches[p][i]: parts p and later match the URI from i on.
    const size_t size = uri.size();
    std::vector<std::vector<char>> matches(parts.size() + 1, std::vector<char>(size + 1, 0));
    matches[parts.size()][size] = 1;
    for (size_t p = parts.size(); p-- > 0;) {
        const auto& after = matches[p + 1];
        auto& here = matches[p];
        if (!parts[p].variable) {
            const auto& literal = parts[p].text;
            for (size_t i = 0; i + literal.size() <= size; ++i) {
                here[i] = after[i + literal.size()] && uri.compare(i, literal.size(), literal) == 0;
            }
            continue;
        }
        bool can_end = false; // Whether the value can start at i and end later.
        for (size_t i = size; i-- > 0;) {
            can_end = (can_end || after[i + 1]) && (parts[p].spans_slash || uri[i] != '/');
            here[i] = can_end;
        }
    }
    if (!matches[0][0]) {
        return false;
    }

    size_t at = 0;
    for (size_t p = 0; p < parts.size(); ++p) {
        if (!parts[p].variable) {
            at += parts[p].text.size();
            continue;
        }
        size_t end = at + 1;
        while (!matches[p + 1][end]) ++end;
        if (!percent_decode(uri.substr(at, end - at), params[parts[p].text])) {
            params.clear();
            return false;
        }
        at = end;
    }
    return true;
}

// One page of a list, in key order. The cursor is the last key already sent, so
// entries added or removed between pages never shift the ones still to come.
constexpr size_t LIST_PAGE_SIZE = 1000;

template <typename Key, typename Entry>
struct list_page {
    std::vector<Entry> entries;
    std::optional<Key> next; // Set when more entries follow.
};

template <typename Key, typename Entry>
static list_page<Key, Entry> page_after(const std::map<Key, Entry>& all,
                                        const std::optional<Key>& cursor) {
    list_page<Key, Entry> page;
    auto it = cursor ? all.upper_bound(*cursor) : all.begin();
    for (; it != all.end() && page.entries.size() < LIST_PAGE_SIZE; ++it) {
        page.entries.push_back(it->second);
        page.next = it->first;
    }
    if (it == all.end()) {
        page.next.reset();
    }
    return page;
}

static std::optional<std::string> cursor_param(const json& params) {
    if (!params.contains("cursor") || params["cursor"].is_null()) {
        return std::nullopt;
    }
    if (!params["cursor"].is_string()) {
        throw mcp_exception(error_code::invalid_params, "Invalid cursor");
    }
    return params["cursor"].get<std::string>();
}

static std::string required_string(const json& params, const char* key) {
    if (!params.contains(key) || !params[key].is_string()) {
        throw mcp_exception(error_code::invalid_params,
                            std::string("Missing or invalid '") + key + "' parameter");
    }
    return params[key].get<std::string>();
}

// The built-in handlers below run on many threads while the host may register
// or unregister. They take what they need under mutex_ and call host code
// (handlers, resources) only after releasing it.
//
// The install_* functions need mutex_ held. emplace() leaves a handler that the
// host registered for the same method in place.

void server::install_resource_methods() {
    method_handlers_.emplace("resources/read", [this](const json& params, const request_context& ctx) -> json {
        const std::string uri = required_string(params, "uri");
        std::shared_ptr<resource> found;
        std::shared_ptr<const resource_template_entry> matched;
        std::map<std::string, std::string> uri_params;
        std::vector<std::shared_ptr<const resource_template_entry>> templates;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // Static resources come before templates.
            auto it = resources_.find(uri);
            if (it != resources_.end()) {
                found = it->second;
            } else {
                for (const auto& entry : resource_templates_) {
                    templates.push_back(entry.second);
                }
            }
        }
        // Not under the lock: the client chose the URI, and everyone would wait.
        for (const auto& tmpl : templates) {
            if (match_uri_template(tmpl->uri_template, uri, uri_params)) {
                matched = tmpl;
                break;
            }
        }
        if (!found && !matched) {
            throw mcp_exception(error_code::invalid_params, "Resource not found: " + uri);
        }
        json contents = json::array();
        contents.push_back(found ? found->read()
                                 : matched->handler(uri, uri_params, ctx.session_id));
        return json{{"contents", contents}};
    });

    method_handlers_.emplace("resources/list", [this](const json& params, const request_context&) -> json {
        const auto cursor = cursor_param(params);
        list_page<std::string, std::shared_ptr<resource>> page;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            page = page_after(resources_, cursor);
        }
        json result = {{"resources", json::array()}};
        for (const auto& entry : page.entries) {
            result["resources"].push_back(entry->get_metadata());
        }
        if (page.next) {
            result["nextCursor"] = *page.next;
        }
        return result;
    });

    method_handlers_.emplace("resources/subscribe", [this](const json& params, const request_context& ctx) -> json {
        const std::string uri = required_string(params, "uri");
        std::lock_guard<std::mutex> lock(mutex_);
        // Only registered resources, so a client cannot grow this without bound.
        if (resources_.find(uri) == resources_.end()) {
            throw mcp_exception(error_code::invalid_params, "Resource not found: " + uri);
        }
        // The session may have closed while this request waited; do not
        // recreate state that nothing would remove.
        if (session_dispatchers_.count(ctx.session_id) == 0) {
            throw mcp_exception(error_code::invalid_request, "Session not found");
        }
        session_subscriptions_[ctx.session_id].insert(uri);
        return json::object();
    });

    method_handlers_.emplace("resources/unsubscribe", [this](const json& params, const request_context& ctx) -> json {
        const std::string uri = required_string(params, "uri");
        std::lock_guard<std::mutex> lock(mutex_);
        auto session = session_subscriptions_.find(ctx.session_id);
        if (session != session_subscriptions_.end()) {
            session->second.erase(uri);
            if (session->second.empty()) {
                session_subscriptions_.erase(session);
            }
        }
        return json::object();
    });

    method_handlers_.emplace("resources/templates/list", [this](const json& params, const request_context&) -> json {
        std::optional<uint64_t> cursor;
        if (const auto text = cursor_param(params)) {
            uint64_t id = 0;
            const char* end = text->data() + text->size();
            const auto parsed = std::from_chars(text->data(), end, id);
            if (parsed.ec != std::errc() || parsed.ptr != end) {
                throw mcp_exception(error_code::invalid_params, "Invalid cursor");
            }
            cursor = id;
        }
        list_page<uint64_t, std::shared_ptr<const resource_template_entry>> page;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            page = page_after(resource_templates_, cursor);
        }
        json result = {{"resourceTemplates", json::array()}};
        for (const auto& tmpl : page.entries) {
            result["resourceTemplates"].push_back({
                {"uriTemplate", tmpl->uri_template},
                {"name", tmpl->name},
                {"description", tmpl->description},
                {"mimeType", tmpl->mime_type}
            });
        }
        if (page.next) {
            result["nextCursor"] = std::to_string(*page.next);
        }
        return result;
    });
}

void server::install_tool_methods() {
    method_handlers_.emplace("tools/list", [this](const json& params, const request_context&) -> json {
        const auto cursor = cursor_param(params);
        list_page<std::string, std::shared_ptr<const tool_entry>> page;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            page = page_after(tools_, cursor);
        }
        json result = {{"tools", json::array()}};
        for (const auto& entry : page.entries) {
            result["tools"].push_back(entry->definition.to_json());
        }
        if (page.next) {
            result["nextCursor"] = *page.next;
        }
        return result;
    });

    method_handlers_.emplace("tools/call", [this](const json& params, const request_context& ctx) -> json {
        // Spec 2025-11-25 (SEP-1303): tool input-validation failures are
        // returned as CallToolResult{ isError: true, ... }, not as
        // JSON-RPC -32602 protocol errors, so the model can self-correct.
        // An unknown tool is a protocol error.
        auto tool_error = [](const std::string& msg) {
            return json{
                {"isError", true},
                {"content", json::array({
                    {{"type", "text"}, {"text", msg}}
                })}
            };
        };


        std::string tool_name = required_string(params, "name");
        std::shared_ptr<const tool_entry> entry;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = tools_.find(tool_name);
            if (it != tools_.end() && it->second->handler) {
                entry = it->second;
                auto it_session = session_clients_.find(ctx.session_id);
                if (it_session != session_clients_.end()) {
                    ++it_session->second.tool_call_count;
                }
            }
        }
        if (!entry) {
            throw mcp_exception(error_code::invalid_params, "Tool not found: " + tool_name);
        }

        json tool_args = params.contains("arguments") ? params["arguments"] : json::object();

        // "arguments" is optional in the spec, so an explicit null means the
        // same thing as omitting the key. Clients routinely send it that way
        // for no-argument tools - our own sse_client does, since a default
        // constructed json is null - and schema validation would otherwise
        // reject every such call with "arguments must be of type 'object'".
        if (tool_args.is_null()) {
            tool_args = json::object();
        }

        if (tool_args.is_string()) {
            const auto too_deep = nesting_error(tool_args.get_ref<const std::string&>());
            if (!too_deep.empty()) {
                return tool_error("Invalid JSON arguments: " + too_deep);
            }
            try {
                tool_args = json::parse(tool_args.get<std::string>());
            } catch (const json::exception& e) {
                return tool_error("Invalid JSON arguments: " + std::string(e.what()));
            }
        }

        std::string validation_error;
        if (!entry->schema_problem.empty()) {
            return tool_error("Tool has an unusable input schema: " + entry->schema_problem);
        }
        if (!validate_tool_arguments(entry->definition.parameters_schema, tool_args, validation_error)) {
            return tool_error("Invalid tool arguments: " + validation_error);
        }

        tool_result returned;
        try {
            convert_integers(entry->definition.parameters_schema, tool_args);
            returned = entry->handler(tool_args, ctx);
        } catch (const mcp_exception& e) {
            return tool_error(mcp_exception_message(e, expose_error_details_,
                                                    "Tool execution failed"));
        } catch (const std::exception& e) {
            LOG_ERROR("Tool handler exception for ", tool_name, ": ", e.what());
            return tool_error(expose_error_details_ ? e.what() : "Tool execution failed");
        }

        if (returned.content.is_null()) {
            returned.content = json::array();
        }
        const auto problem = tool_result_problem(entry->definition, returned);
        if (!problem.empty()) {
            LOG_ERROR("Invalid result from tool ", tool_name, ": ", problem);
            return tool_error("Tool returned an invalid result" +
                              (expose_error_details_ ? ": " + problem : std::string()));
        }
        json result = {{"isError", returned.is_error}, {"content", std::move(returned.content)}};
        if (!returned.structured_content.is_null()) {
            if (result["content"].empty()) {
                result["content"] = json::array({
                    {{"type", "text"}, {"text", wire(returned.structured_content)}}
                });
            }
            result["structuredContent"] = std::move(returned.structured_content);
        }
        if (!returned.meta.is_null()) {
            result["_meta"] = std::move(returned.meta);
        }
        return result;
    });
}

void server::install_prompt_methods() {
    method_handlers_.emplace("prompts/list", [this](const json& params, const request_context&) -> json {
        const auto cursor = cursor_param(params);
        list_page<std::string, std::shared_ptr<const prompt_entry>> page;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            page = page_after(prompts_, cursor);
        }
        json result = {{"prompts", json::array()}};
        for (const auto& entry : page.entries) {
            result["prompts"].push_back(entry->definition.to_json());
        }
        if (page.next) {
            result["nextCursor"] = *page.next;
        }
        return result;
    });

    method_handlers_.emplace("prompts/get", [this](const json& params, const request_context& ctx) -> json {
        const std::string prompt_name = required_string(params, "name");
        std::shared_ptr<const prompt_entry> entry;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = prompts_.find(prompt_name);
            if (it != prompts_.end()) {
                entry = it->second;
            }
        }
        if (!entry || !entry->handler) {
            throw mcp_exception(error_code::invalid_params, "Prompt not found: " + prompt_name);
        }

        json arguments = params.value("arguments", json());
        if (arguments.is_null()) {
            arguments = json::object();
        }
        if (!arguments.is_object()) {
            throw mcp_exception(error_code::invalid_params, "Prompt arguments must be an object");
        }
        for (const auto& [name, value] : arguments.items()) {
            if (!value.is_string()) {
                throw mcp_exception(error_code::invalid_params, "Prompt argument '" + name + "' must be a string");
            }
        }
        for (const auto& argument : entry->definition.arguments) {
            if (argument.required && !arguments.contains(argument.name)) {
                throw mcp_exception(error_code::invalid_params, "Missing prompt argument '" + argument.name + "'");
            }
        }
        json result = entry->handler(arguments, ctx);

        // Ensure the result contains description
        if (!result.contains("description")) {
            result["description"] = entry->definition.description;
        }
        return result;
    });
}

// Each function below swaps the old entry out, so that it is destroyed after
// mutex_ is released: a handler's captures are host objects, and their
// destructors may call the server.

void server::register_resource(const std::string& path, std::shared_ptr<resource> resource) {
    if (!resource) {
        throw mcp_exception(error_code::invalid_params, "Cannot register null resource");
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        resources_[path].swap(resource);
        install_resource_methods();
    }
    notify_list_changed("resources");
}

bool server::unregister_resource(const std::string& path) {
    std::shared_ptr<resource> removed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = resources_.find(path);
        if (it == resources_.end()) {
            return false;
        }
        removed = std::move(it->second);
        resources_.erase(it);
        for (auto session = session_subscriptions_.begin(); session != session_subscriptions_.end();) {
            session->second.erase(path);
            session = session->second.empty() ? session_subscriptions_.erase(session) : std::next(session);
        }
    }
    notify_list_changed("resources");
    return true;
}

void server::register_resource_template(
    const std::string& uri_template,
    const std::string& name,
    const std::string& mime_type,
    const std::string& description,
    resource_template_handler handler)
{
    if (!handler) {
        throw mcp_exception(error_code::invalid_params,
                            "Cannot register a resource template without a handler");
    }
    auto entry = std::make_shared<const resource_template_entry>(resource_template_entry{
        uri_template, name, mime_type, description, std::move(handler)});
    {
        std::lock_guard<std::mutex> lock(mutex_);
        resource_templates_.emplace(next_template_id_++, std::move(entry));
        install_resource_methods();
    }
    notify_list_changed("resources");
}

bool server::unregister_resource_template(const std::string& uri_template) {
    std::vector<std::shared_ptr<const resource_template_entry>> removed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = resource_templates_.begin(); it != resource_templates_.end();) {
            if (it->second->uri_template == uri_template) {
                removed.push_back(std::move(it->second));
                it = resource_templates_.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (removed.empty()) {
        return false;
    }
    notify_list_changed("resources");
    return true;
}

void server::register_tool(const tool& tool, tool_handler handler) {
    add_content_tool(tool, adapt_legacy(std::move(handler)));
}

void server::add_content_tool(const tool& tool, context_tool_handler handler) {
    if (handler && !tool.output_schema.is_null()) {
        throw mcp_exception(error_code::invalid_params,
                            "Tool " + tool.name + " has an output schema, so its handler must return tool_result");
    }
    add_tool(tool, adapt_content(std::move(handler)));
}

void server::add_tool(const tool& tool, result_tool_handler handler) {
    if (!tool.output_schema.is_null()) {
        std::string error;
        if (!tool.output_schema.is_object() ||
            tool.output_schema.value("type", json()) != "object") {
            error = "its root type must be \"object\"";
        } else {
            schema_is_supported(tool.output_schema, "outputSchema", error);
        }
        if (!error.empty()) {
            throw mcp_exception(error_code::invalid_params,
                                "Invalid output schema for tool " + tool.name + ": " + error);
        }
    }
    // Not thrown: applications that have such a tool would no longer start.
    std::set<std::string> ignored;
    auto problem = unsafe_in_combinators(tool.parameters_schema, "arguments", ignored);
    if (!problem.empty()) {
        LOG_ERROR("Calls to tool ", tool.name, " will fail: ", problem);
    }
    for (const auto& keyword : ignored) {
        LOG_WARNING("Tool ", tool.name, ": the input schema's '", keyword, "' is not checked");
    }
    std::shared_ptr<const tool_entry> entry =
        std::make_shared<const tool_entry>(tool_entry{tool, std::move(handler), std::move(problem)});
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tools_[tool.name].swap(entry);
        install_tool_methods();
    }
    notify_list_changed("tools");
}

bool server::unregister_tool(const std::string& name) {
    std::shared_ptr<const tool_entry> removed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = tools_.find(name);
        if (it == tools_.end()) {
            return false;
        }
        removed = std::move(it->second);
        tools_.erase(it);
    }
    notify_list_changed("tools");
    return true;
}

void server::register_prompt(const prompt& prompt, prompt_handler handler) {
    add_prompt(prompt, adapt_legacy(std::move(handler)));
}

void server::add_prompt(const prompt& prompt, context_prompt_handler handler) {
    std::shared_ptr<const prompt_entry> entry =
        std::make_shared<const prompt_entry>(prompt_entry{prompt, std::move(handler)});
    {
        std::lock_guard<std::mutex> lock(mutex_);
        prompts_[prompt.name].swap(entry);
        install_prompt_methods();
    }
    notify_list_changed("prompts");
}

bool server::unregister_prompt(const std::string& name) {
    std::shared_ptr<const prompt_entry> removed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = prompts_.find(name);
        if (it == prompts_.end()) {
            return false;
        }
        removed = std::move(it->second);
        prompts_.erase(it);
    }
    notify_list_changed("prompts");
    return true;
}

void server::notify_list_changed(const std::string& kind) {
    std::vector<std::shared_ptr<event_dispatcher>> targets;
    std::shared_ptr<stdio_sink> stdio_target;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ || !capabilities_.is_object()) {
            return;
        }
        const auto capability = capabilities_.find(kind);
        if (capability == capabilities_.end() || !capability->is_object()) {
            return;
        }
        const auto advertised = capability->find("listChanged");
        if (advertised == capability->end() || *advertised != true) {
            return;
        }
        for (const auto& [session_id, dispatcher] : session_dispatchers_) {
            const auto initialized = session_initialized_.find(session_id);
            if (initialized != session_initialized_.end() && initialized->second) {
                if (session_id == stdio_session_id_ && stdio_sink_) {
                    stdio_target = stdio_sink_;
                } else {
                    targets.push_back(dispatcher);
                }
            }
        }
    }
    const json notif = request::create_notification(kind + "/list_changed").to_json();
    if (stdio_target) {
        stdio_target->write_line(wire(notif));
    }
    if (!targets.empty()) {
        const std::string event = sse_message(notif);
        for (const auto& dispatcher : targets) {
            // Never dropped for a full queue: the client would keep a stale list.
            // There are three kinds and each is queued once, so this stays bounded.
            dispatcher->send_event_once(event, true);
        }
    }
}

void server::notify_resource_updated(const std::string& uri) {
    std::vector<std::shared_ptr<event_dispatcher>> targets;
    std::shared_ptr<stdio_sink> stdio_target;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [session_id, uris] : session_subscriptions_) {
            const auto dispatcher = session_dispatchers_.find(session_id);
            if (uris.count(uri) != 0 && dispatcher != session_dispatchers_.end()) {
                if (session_id == stdio_session_id_ && stdio_sink_) {
                    stdio_target = stdio_sink_;
                } else {
                    targets.push_back(dispatcher->second);
                }
            }
        }
    }
    const json notif = request::create_notification("resources/updated", {{"uri", uri}}).to_json();
    if (stdio_target) {
        stdio_target->write_line(wire(notif));
    }
    if (!targets.empty()) {
        const std::string event = sse_message(notif);
        for (const auto& dispatcher : targets) {
            if (!dispatcher->send_event_once(event)) {
                LOG_WARNING("Dropped a resources/updated notification: ", uri);
            }
        }
    }
}

void server::register_session_cleanup(const std::string& key, session_cleanup_handler handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    session_cleanup_handler_[key] = handler;
}

void server::register_session_open(const std::string& key, session_open_handler handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    session_open_handler_[key] = handler;
}

std::vector<tool> server::get_tools() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<tool> tools;
    
    for (const auto& [name, entry] : tools_) {
        tools.push_back(entry->definition);
    }
    
    return tools;
}

std::string server::nesting_error(const std::string& text) const {
    if (max_json_depth_ == 0 || !json_nesting_exceeds(text, max_json_depth_)) return {};
    return "JSON nested deeper than " + std::to_string(max_json_depth_) + " levels";
}

void server::set_auth_handler(auth_handler handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    auth_handler_ = std::move(handler);
    detailed_auth_handler_ = {};
}

void server::touch_session(const std::string& session_id, const std::string& remote_addr) {
    if (session_id.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = session_clients_.find(session_id);
    if (it == session_clients_.end()) {
        return; // not initialized yet; identity arrives with initialize
    }
    it->second.last_seen_unix = unix_now();
    if (!remote_addr.empty()) {
        it->second.remote_addr = remote_addr;
    }
}

std::vector<session_info> server::get_sessions() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<session_info> out;
    out.reserve(session_clients_.size());
    for (const auto& entry : session_clients_) {
        out.push_back(entry.second);
    }
    return out;
}

void server::set_detailed_auth_handler(detailed_auth_handler handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    detailed_auth_handler_ = std::move(handler);
    auth_handler_ = {};
}

void server::handle_sse(const httplib::Request& req, httplib::Response& res) {
    if (!origin_is_allowed(req)) {
        res.status = 403;
        res.set_content("{\"error\":\"Forbidden origin\"}", "application/json");
        return;
    }
    set_cors_headers(req, res, "GET, OPTIONS");

    const auto authorization = authorize_request(req, "");
    if (authorization.status != auth_status::authorized) {
        reject_authorization(res, authorization);
        return;
    }

    reap_finished_sse_threads();

    std::string session_id = generate_session_id();
    std::string session_uri = msg_endpoint_ + "?session_id=" + session_id;
    
    // Setup SSE response headers (set_chunked_content_provider sets Content-Type)
    res.set_header("Cache-Control", "no-cache");
    res.set_header("Connection", "keep-alive");
    
    // Create session-specific event dispatcher
    auto session_dispatcher = std::make_shared<event_dispatcher>();
    
    // Initialize activity time
    session_dispatcher->update_activity();
    
    auto completion = std::make_shared<std::promise<void>>();
    auto finished = completion->get_future().share();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ || (max_sessions_ > 0 && session_dispatchers_.size() >= max_sessions_)) {
            res.status = 503;
            res.set_content("{\"error\":\"Server unavailable\"}", "application/json");
            return;
        }
        session_dispatchers_[session_id] = session_dispatcher;

        // Create session thread
        auto thread = std::make_unique<std::thread>([this, session_id, session_uri, session_dispatcher, completion]() {
            server_thread_scope scope(this);
            try {
                // Send initial session URI
                if (session_dispatcher->wait_for_close(std::chrono::milliseconds(500))) {
                    completion->set_value();
                    return;
                }
                std::stringstream ss;
                ss << "event: endpoint\r\ndata: " << session_uri << "\r\n\r\n";
                session_dispatcher->send_event(ss.str());
            
                // Update activity time (after sending message)
                session_dispatcher->update_activity();
            
                // Periodic SSE keepalives. Use bare ":" comments rather than a
                // custom "event: heartbeat" so spec-compliant clients ignore them
                // outright; some MCP clients treat unknown event types as
                // protocol violations and tear down the stream, which we saw on
                // the Aurora device producing ~30-55s session lifetimes.
                //
                // Uses an interruptible wait so server::stop() (which calls
                // dispatcher close()) can wake this thread immediately —
                // previously a naked sleep_for(5s) meant stop() had to either
                // wait up to 5s or detach the thread (hazardous: detached thread
                // outlives server and crashes on use-after-free).
                while (running_ && !session_dispatcher->is_closed()) {
                    auto timeout = std::chrono::seconds(5) +
                                   std::chrono::milliseconds(rand() % 500);
                    if (session_dispatcher->wait_for_close(timeout)) {
                        break; // Dispatcher closed — exit cleanly
                    }

                    if (session_dispatcher->is_closed() || !running_) {
                        break;
                    }

                    try {
                        bool sent = session_dispatcher->send_event(":\n\n");
                        if (!sent) {
                            LOG_WARNING("Failed to send keepalive, client may have closed connection: ", session_id);
                            break;
                        }
                        session_dispatcher->update_activity();
                    } catch (const std::exception& e) {
                        LOG_ERROR("Failed to send keepalive: ", e.what());
                        break;
                    }
                }
            } catch (const std::exception& e) {
                LOG_ERROR("SSE session thread exception: ", session_id, ", ", e.what());
            }
        
            close_session(session_id);
            completion->set_value();
        });
        sse_threads_.emplace(session_id, sse_thread{std::move(thread), std::move(finished)});
    }
    
    // Setup chunked content provider
    res.set_chunked_content_provider("text/event-stream", [this, session_id, session_dispatcher](size_t /* offset */, httplib::DataSink& sink) {
        try {
            // Check if session is closed - directly get status from dispatcher, reduce lock contention
            if (session_dispatcher->is_closed()) {
                return false;
            }
            
            // Update activity time (received request)
            session_dispatcher->update_activity();
            
            // Wait for event
            bool result = session_dispatcher->wait_event(&sink);
            if (!result) {
                LOG_WARNING("Failed to wait for event, closing connection: ", session_id);
                
                close_session(session_id);
                
                return false;
            }
            
            // Update activity time (successfully received message)
            session_dispatcher->update_activity();

            return true;
        } catch (const std::exception& e) {
            LOG_ERROR("SSE content provider exception: ", e.what());
            
            close_session(session_id);
            
            return false;
        }
    });
}

void server::handle_jsonrpc(const httplib::Request& req, httplib::Response& res) {
    if (!origin_is_allowed(req)) {
        res.status = 403;
        res.set_content("{\"error\":\"Forbidden origin\"}", "application/json");
        return;
    }
    auto sid_it = req.params.find("session_id");
    std::string session_id = sid_it != req.params.end() ? sid_it->second : "";

    // Setup response headers
    res.set_header("Content-Type", "application/json");
    set_cors_headers(req, res, "POST, OPTIONS");

    const auto authorization = authorize_request(req, session_id);
    if (authorization.status != auth_status::authorized) {
        reject_authorization(res, authorization);
        return;
    }
    touch_session(session_id, req.remote_addr);

    // Handle OPTIONS request (CORS pre-flight)
    if (req.method == "OPTIONS") {
        res.status = 204; // No Content
        return;
    }

    // Update session activity time
    if (!session_id.empty()) {
        std::shared_ptr<event_dispatcher> dispatcher;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto disp_it = session_dispatchers_.find(session_id);
            if (disp_it != session_dispatchers_.end()) {
                dispatcher = disp_it->second;
            }
        }
        
        if (dispatcher) {
            dispatcher->update_activity();
        }
    }
    
    // Parse request
    const auto too_deep = nesting_error(req.body);
    if (!too_deep.empty()) {
        res.status = 400;
        res.set_content(json{{"error", too_deep}}.dump(), "application/json");
        return;
    }
    json req_json;
    try {
        req_json = json::parse(req.body);
    } catch (const json::exception& e) {
        LOG_ERROR("Failed to parse JSON request: ", e.what());
        res.status = 400;
        res.set_content("{\"error\":\"Invalid JSON\"}", "application/json");
        return;
    }
    
    if (!req_json.is_object()) {
        res.status = 400;
        res.set_content("{\"error\":\"JSON-RPC message must be an object\"}", "application/json");
        return;
    }
    
    // Check if session exists
    std::shared_ptr<event_dispatcher> dispatcher;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto disp_it = session_dispatchers_.find(session_id);
        if (disp_it == session_dispatchers_.end()) {
            // Handle ping request
            if (req_json["method"] == "ping") {
                res.status = 202;
                res.set_content("Accepted", "text/plain");
                return;
            }
            LOG_ERROR("Session not found: ", session_id);
            res.status = 404;
            res.set_content("{\"error\":\"Session not found\"}", "application/json");
            return;
        }
        dispatcher = disp_it->second;
    }
    
    // Create request object
    request mcp_req;
    try {
        mcp_req.jsonrpc = req_json["jsonrpc"].get<std::string>();
        if (req_json.contains("id") && !req_json["id"].is_null()) {
            mcp_req.id = req_json["id"];
        }
        mcp_req.method = req_json["method"].get<std::string>();
        if (req_json.contains("params")) {
            mcp_req.params = req_json["params"];
        }
    } catch (const std::exception& e) {
        LOG_ERROR("Failed to create request object: ", e.what());
        res.status = 400;
        res.set_content("{\"error\":\"Invalid request format\"}", "application/json");
        return;
    }
    
    // If it is a notification (no ID), process it directly and return 202 status code
    if (mcp_req.is_notification()) {
        if (mcp_req.method == "initialize") {
            set_jsonrpc_error(res, 400, nullptr, error_code::invalid_request, "initialize must have an id");
            return;
        }
        // Before the reply: the client's next request must find the session
        // initialized, and the pool could run that one first.
        if (mcp_req.method == "notifications/initialized") {
            process_request(mcp_req, session_id, req.remote_addr);
            res.status = 202;
            res.set_content("Accepted", "text/plain");
            return;
        }
        // Process it asynchronously in the thread pool
        try {
            const std::string remote_addr = req.remote_addr;
            thread_pool_.enqueue([this, mcp_req, session_id, remote_addr]() {
                server_thread_scope scope(this);
                if (!running_) {
                    return; // Shutdown drops work that has not started.
                }
                process_request(mcp_req, session_id, remote_addr);
            });
        } catch (const std::exception& e) {
            LOG_WARNING("Failed to enqueue notification: ", e.what());
            res.status = 503;
            res.set_content("{\"error\":\"Server busy\"}", "application/json");
            return;
        }
        
        // Return 202 Accepted
        res.status = 202;
        res.set_content("Accepted", "text/plain");
        return;
    }
    
    // For requests with ID, process it asynchronously in the thread pool and return the result via SSE
    try {
        const std::string remote_addr = req.remote_addr;
        thread_pool_.enqueue([this, mcp_req, session_id, remote_addr, dispatcher]() {
            server_thread_scope scope(this);
            // Shutdown drops work that has not started: its response can no
            // longer be delivered, and stop() would wait out its side effects.
            if (!running_) {
                return;
            }
            // Process the request
            json response_json = process_request(mcp_req, session_id, remote_addr);

            // Send response via SSE
            std::stringstream ss;
            ss << "event: message\r\ndata: " << wire(response_json) << "\r\n\r\n";
            bool result = dispatcher->send_event(ss.str());

            if (!result) {
                LOG_ERROR("Failed to send response via SSE: session_id=", session_id);
            }
        });
    } catch (const std::exception& e) {
        LOG_WARNING("Failed to enqueue request: ", e.what());
        res.status = 503;
        res.set_content("{\"error\":\"Server busy\"}", "application/json");
        return;
    }
    
    // Return 202 Accepted
    res.status = 202;
    res.set_content("Accepted", "text/plain");
}

// ---------------------------------------------------------------------------
// Streamable HTTP transport (2025-03-26 spec)
// ---------------------------------------------------------------------------

bool server::origin_is_allowed(const httplib::Request& req) const {
    if (allowed_origins_.empty()) {
        return true;  // unset = no check
    }
    std::string origin = req.get_header_value("Origin");
    if (origin.empty()) {
        return true;  // browsers omit for same-origin / non-browser clients
    }
    return std::find(allowed_origins_.begin(), allowed_origins_.end(), origin)
           != allowed_origins_.end();
}

void server::set_cors_headers(const httplib::Request& req,
                              httplib::Response& res,
                              const std::string& methods) const {
    const std::string origin = req.get_header_value("Origin");
    if (allowed_origins_.empty()) {
        res.set_header("Access-Control-Allow-Origin", "*");
    } else if (!origin.empty() && origin_is_allowed(req)) {
        res.set_header("Access-Control-Allow-Origin", origin);
        res.set_header("Vary", "Origin");
    }

    res.set_header("Access-Control-Allow-Methods", methods);
    res.set_header("Access-Control-Allow-Headers",
                   "Authorization, Content-Type, Accept, Mcp-Session-Id, MCP-Protocol-Version");
    res.set_header("Access-Control-Expose-Headers", "Mcp-Session-Id, MCP-Protocol-Version, WWW-Authenticate");
}

auth_result server::authorize_request(const httplib::Request& req,
                                      const std::string& session_id) const {
    auth_handler handler;
    detailed_auth_handler detailed_handler;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        handler = auth_handler_;
        detailed_handler = detailed_auth_handler_;
    }

    if (!handler && !detailed_handler) {
        return auth_result::allow();
    }

    const std::string auth = req.get_header_value("Authorization");
    constexpr const char* bearer_prefix = "Bearer ";
    if (!starts_with_case_insensitive(auth, bearer_prefix)) {
        return {auth_status::unauthorized, "", ""};
    }

    std::string token = auth.substr(std::string(bearer_prefix).size());
    if (token.empty()) {
        return {auth_status::unauthorized, "", ""};
    }

    try {
        if (detailed_handler) {
            return detailed_handler(token, session_id);
        }
        if (!handler(token, session_id)) {
            return auth_result::reject();
        }
    } catch (const std::exception& e) {
        LOG_WARNING("Auth handler rejected request with exception: ", e.what());
        return auth_result::reject();
    } catch (...) {
        LOG_WARNING("Auth handler rejected request with unknown exception");
        return auth_result::reject();
    }

    return auth_result::allow();
}

void server::reject_authorization(httplib::Response& res,
                                  const auth_result& result) const {
    const bool forbidden = result.status == auth_status::forbidden;
    res.status = forbidden ? 403 : 401;

    std::string challenge = "Bearer";
    const char* separator = " ";
    const auto add = [&](const char* name, const std::string& value) {
        if (value.empty()) return;
        challenge += separator + std::string(name) + "=" + quoted_auth_parameter(value);
        separator = ", ";
    };
    add("error", result.error);
    add("scope", result.scope);
    add("resource_metadata", auth_resource_metadata_url_);
    res.set_header("WWW-Authenticate", challenge);
    res.set_content(
        response::create_error(nullptr, error_code::invalid_request,
                               forbidden ? "Forbidden" : "Unauthorized")
            .to_json().dump(),
        "application/json");
}

std::pair<int, std::string>
server::validate_protocol_version_header(const httplib::Request& req,
                                         const std::string& session_id) const {
    std::string header = req.get_header_value("MCP-Protocol-Version");
    if (header.empty()) {
        // Spec compat: missing header implies 2025-03-26.
        return {200, ""};
    }
    if (!is_supported_version(header)) {
        return {400, "Unsupported MCP-Protocol-Version: " + header};
    }
    std::string negotiated = session_protocol_version(session_id);
    if (!negotiated.empty() && header != negotiated) {
        return {400,
            "MCP-Protocol-Version header (" + header +
            ") does not match negotiated session version (" + negotiated + ")"};
    }
    return {200, ""};
}

request server::parse_jsonrpc_message(const json& j) const {
    if (!j.is_object()) {
        throw mcp_exception(error_code::invalid_request, "JSON-RPC message must be an object");
    }

    request req;
    if (!j.contains("jsonrpc") || !j["jsonrpc"].is_string() ||
        j["jsonrpc"].get<std::string>() != "2.0") {
        throw mcp_exception(error_code::invalid_request, "Expected jsonrpc to be \"2.0\"");
    }
    req.jsonrpc = "2.0";

    if (j.contains("id") && !j["id"].is_null()) {
        if (!is_valid_jsonrpc_id(j["id"])) {
            throw mcp_exception(error_code::invalid_request,
                                "JSON-RPC id must be a string, integer, or null");
        }
        req.id = j["id"];
    }

    if (!j.contains("method") || !j["method"].is_string() ||
        j["method"].get<std::string>().empty()) {
        throw mcp_exception(error_code::invalid_request,
                            "Expected non-empty string for JSON-RPC method");
    }
    req.method = j["method"].get<std::string>();

    if (j.contains("params")) {
        if (!j["params"].is_object()) {
            throw mcp_exception(error_code::invalid_params,
                                "Expected object for JSON-RPC params");
        }
        req.params = j["params"];
    }
    return req;
}

void server::handle_mcp_post(const httplib::Request& req, httplib::Response& res) {
    if (!origin_is_allowed(req)) {
        res.status = 403;
        res.set_content("{\"error\":\"Forbidden origin\"}", "application/json");
        return;
    }

    set_cors_headers(req, res, "GET, POST, DELETE, OPTIONS");

    // Get or create session
    std::string session_id = req.get_header_value("Mcp-Session-Id");

    const auto authorization = authorize_request(req, session_id);
    if (authorization.status != auth_status::authorized) {
        reject_authorization(res, authorization);
        return;
    }
    touch_session(session_id, req.remote_addr);

    // Reflect the protocol version of this exchange on every response.
    {
        std::string ver = !session_id.empty() ? session_protocol_version(session_id) : "";
        if (ver.empty()) ver = LATEST_MCP_VERSION;
        res.set_header("MCP-Protocol-Version", ver);
    }

    // Parse JSON body. Refuse deep nesting first: parse, copy and dump would
    // recurse once per level.
    const auto too_deep = nesting_error(req.body);
    if (!too_deep.empty()) {
        res.status = 400;
        res.set_content(
            response::create_error(nullptr, error_code::parse_error, too_deep).to_json().dump(),
            "application/json");
        return;
    }
    json body;
    try {
        body = json::parse(req.body);
    } catch (const json::exception& e) {
        LOG_ERROR("Failed to parse JSON: ", e.what());
        res.status = 400;
        res.set_content(
            response::create_error(nullptr, error_code::parse_error, "Invalid JSON").to_json().dump(),
            "application/json");
        return;
    }

    if (!body.is_object()) {
        set_jsonrpc_error(res, 400, nullptr, error_code::invalid_request,
                          "JSON-RPC message must be an object");
        return;
    }

    // Check if this is an initialize request (no session needed)
    bool is_initialize = false;
    if (body.contains("method") && body["method"].is_string() && body["method"] == "initialize") {
        is_initialize = true;
    }

    // Reject re-initialization on an existing session
    if (is_initialize && !session_id.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (session_dispatchers_.find(session_id) != session_dispatchers_.end()) {
            res.status = 400;
            res.set_content("{\"error\":\"Session already initialized. Delete and re-create.\"}",
                            "application/json");
            return;
        }
    }

    // Validate session for non-initialize requests
    if (!is_initialize) {
        if (session_id.empty()) {
            res.status = 400;
            res.set_content("{\"error\":\"Missing Mcp-Session-Id header\"}", "application/json");
            return;
        }
        std::shared_ptr<event_dispatcher> dispatcher;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto dispatcher_it = session_dispatchers_.find(session_id);
            if (dispatcher_it == session_dispatchers_.end()) {
                // Session expired or invalid — client must re-initialize
                res.status = 404;
                res.set_content("{\"error\":\"Session not found\"}", "application/json");
                return;
            }
            dispatcher = dispatcher_it->second;
        }
        auto [vstatus, vmsg] = validate_protocol_version_header(req, session_id);
        if (vstatus != 200) {
            res.status = vstatus;
            res.set_content(
                response::create_error(nullptr, error_code::invalid_request, vmsg)
                    .to_json().dump(),
                "application/json");
            return;
        }
        dispatcher->update_activity();
    }

    // JSON-RPC responses sent by clients are accepted and ignored.
    if (!body.contains("method") && body.contains("id") &&
        (body.contains("result") || body.contains("error"))) {
        if (!session_id.empty()) {
            res.status = 202;
            return;
        }
        set_jsonrpc_error(res, 400, request_id_or_null(body), error_code::invalid_request,
                          "Missing Mcp-Session-Id header");
        return;
    }

    request mcp_req;
    try {
        mcp_req = parse_jsonrpc_message(body);
    } catch (const mcp_exception& e) {
        set_jsonrpc_error(res, 400, request_id_or_null(body), e.code(), e.what());
        return;
    } catch (const std::exception& e) {
        LOG_WARNING("Invalid JSON-RPC request: ", e.what());
        set_jsonrpc_error(res, 400, request_id_or_null(body), error_code::invalid_request,
                          "Invalid JSON-RPC request");
        return;
    }

    // Notifications (no id, or id=null): fire and forget.
    bool has_request_id = body.contains("id") && !body["id"].is_null();
    if (!has_request_id && is_initialize) {
        set_jsonrpc_error(res, 400, nullptr, error_code::invalid_request, "initialize must have an id");
        return;
    }
    if (!has_request_id) {
        if (!session_id.empty()) {
            process_request(mcp_req, session_id, req.remote_addr);
        }
        res.status = 202;
        return;
    }

    // Has requests — process and decide response format
    // For initialize: create session, return inline JSON with Mcp-Session-Id header
    if (is_initialize) {
        session_id = generate_session_id();
        auto session_dispatcher = std::make_shared<event_dispatcher>();
        session_dispatcher->update_activity();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!running_ || (max_sessions_ > 0 && session_dispatchers_.size() >= max_sessions_)) {
                res.status = 503;
                res.set_content("{\"error\":\"Too many sessions or server stopping\"}", "application/json");
                return;
            }
            session_dispatchers_[session_id] = session_dispatcher;
        }

        // Every unsuccessful initialize must release its reservation, including
        // exceptions thrown by validation or a host's session-open hook.
        json result;
        try {
            result = handle_initialize(mcp_req, session_id, req.remote_addr);
        } catch (...) {
            close_session(session_id);
            throw;
        }
        if (result.contains("error")) {
            close_session(session_id);
            res.set_content(wire(result), "application/json");
            return;
        }

        res.set_header("Mcp-Session-Id", session_id);
        // Override the placeholder set at the top of the handler now that we
        // know what version was negotiated.
        std::string negotiated = session_protocol_version(session_id);
        if (!negotiated.empty()) {
            res.headers.erase("MCP-Protocol-Version");
            res.set_header("MCP-Protocol-Version", negotiated);
        }
        res.set_header("Content-Type", "application/json");
        res.set_content(wire(result), "application/json");
        return;
    }

    // Non-initialize request with an id: process synchronously and return inline JSON.
    json result = process_request(mcp_req, session_id, req.remote_addr);
    res.set_header("Content-Type", "application/json");
    res.set_content(wire(result), "application/json");
}

void server::handle_mcp_get(const httplib::Request& req, httplib::Response& res) {
    if (!origin_is_allowed(req)) {
        res.status = 403;
        res.set_content("{\"error\":\"Forbidden origin\"}", "application/json");
        return;
    }
    set_cors_headers(req, res, "GET, OPTIONS");

    std::string session_id = req.get_header_value("Mcp-Session-Id");
    const auto authorization = authorize_request(req, session_id);
    if (authorization.status != auth_status::authorized) {
        reject_authorization(res, authorization);
        return;
    }
    touch_session(session_id, req.remote_addr);

    {
        std::string ver = !session_id.empty() ? session_protocol_version(session_id) : "";
        if (ver.empty()) ver = LATEST_MCP_VERSION;
        res.set_header("MCP-Protocol-Version", ver);
    }
    if (session_id.empty()) {
        res.status = 400;
        res.set_content("{\"error\":\"Missing Mcp-Session-Id header\"}", "application/json");
        return;
    }

    // Validate session
    std::shared_ptr<event_dispatcher> dispatcher;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = session_dispatchers_.find(session_id);
        if (it == session_dispatchers_.end()) {
            res.status = 404;
            res.set_content("{\"error\":\"Session not found\"}", "application/json");
            return;
        }
        dispatcher = it->second;
    }

    if (!is_session_initialized(session_id)) {
        res.status = 400;
        res.set_content("{\"error\":\"Session not initialized\"}", "application/json");
        return;
    }

    auto [vstatus, vmsg] = validate_protocol_version_header(req, session_id);
    if (vstatus != 200) {
        res.status = vstatus;
        res.set_content(
            response::create_error(nullptr, error_code::invalid_request, vmsg)
                .to_json().dump(),
            "application/json");
        return;
    }

    // Open SSE stream for server-initiated notifications (set_chunked_content_provider sets
    // Content-Type)
    res.set_header("Cache-Control", "no-cache");
    res.set_header("Connection", "keep-alive");

    // Emit an initial SSE comment immediately so clients know the stream is
    // established before the first keepalive interval elapses.
    auto sent_initial_comment = std::make_shared<std::atomic<bool>>(false);
    const auto stream = dispatcher->attach_stream();

    // Use chunked content provider — same pattern as legacy SSE
    res.set_chunked_content_provider(
        "text/event-stream",
        [this, session_id, dispatcher, sent_initial_comment, stream](size_t,
                                                                     httplib::DataSink& sink) {
            try {
                if (dispatcher->is_closed() || !running_) {
                    return false;
                }

                if (!sent_initial_comment->exchange(true, std::memory_order_acq_rel)) {
                    if (!sink.write(":\n\n", 3)) {
                        return false;
                    }
                }

                dispatcher->update_activity();
                bool result = dispatcher->wait_event(
                    &sink, std::chrono::milliseconds(MCP_SSE_KEEPALIVE_MS), stream);
                if (!result) {
                    return false;
                }
                dispatcher->update_activity();
                return true;
            } catch (...) {
                return false;
            }
        });
}

void server::handle_mcp_delete(const httplib::Request& req, httplib::Response& res) {
    if (!origin_is_allowed(req)) {
        res.status = 403;
        res.set_content("{\"error\":\"Forbidden origin\"}", "application/json");
        return;
    }
    set_cors_headers(req, res, "DELETE, OPTIONS");

    std::string session_id = req.get_header_value("Mcp-Session-Id");
    const auto authorization = authorize_request(req, session_id);
    if (authorization.status != auth_status::authorized) {
        reject_authorization(res, authorization);
        return;
    }
    touch_session(session_id, req.remote_addr);

    {
        std::string ver = !session_id.empty() ? session_protocol_version(session_id) : "";
        if (ver.empty()) ver = LATEST_MCP_VERSION;
        res.set_header("MCP-Protocol-Version", ver);
    }
    if (session_id.empty()) {
        res.status = 400;
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (session_dispatchers_.find(session_id) == session_dispatchers_.end()) {
            res.status = 404;
            return;
        }
    }

    auto [vstatus, vmsg] = validate_protocol_version_header(req, session_id);
    if (vstatus != 200) {
        res.status = vstatus;
        res.set_content(
            response::create_error(nullptr, error_code::invalid_request, vmsg)
                .to_json().dump(),
            "application/json");
        return;
    }

    close_session(session_id);
    res.status = 200;
}

json server::process_request(const request& req,
                             const std::string& session_id,
                             const std::string& remote_addr) {
    // Check if it is a notification
    if (req.is_notification()) {
        if (req.method == "notifications/initialized") {
            set_session_initialized(session_id, true);
        } else if (req.method == "notifications/cancelled") {
            // Only a running request can be cancelled. Ignoring other ids
            // keeps a stream of cancels from growing memory without bound.
            if (req.params.contains("requestId")) {
                const std::string rid = req.params["requestId"].dump();
                std::lock_guard<std::mutex> lock(mutex_);
                auto session = in_flight_requests_.find(session_id);
                if (session != in_flight_requests_.end()) {
                    auto running = session->second.find(rid);
                    if (running != session->second.end()) {
                        running->second = true;
                    }
                }
            }
        }

        // Dispatch to registered notification handlers
        notification_handler handler;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = notification_handlers_.find(req.method);
            if (it != notification_handlers_.end()) {
                handler = it->second;
            }
        }
        if (handler) {
            try {
                handler(req.params, session_id);
            } catch (const std::exception& e) {
                LOG_ERROR("Notification handler exception for ", req.method, ": ", e.what());
            } catch (...) {
                LOG_ERROR("Unknown notification handler exception for ", req.method);
            }
        }

        return json::object();
    }
    
    // Process method call
    try {
        LOG_INFO("Processing method call: ", req.method);
        
        // Special case: initialization
        if (req.method == "initialize") {
            // Only the legacy transport gets here; /mcp initializes sessions itself.
            return handle_initialize(req, session_id, remote_addr, true);
        } else if (req.method == "ping") {
            return response::create_success(req.id, json::object()).to_json();
        } else if (req.method == "logging/setLevel") {
            if (!req.params.contains("level") || !req.params["level"].is_string()) {
                return response::create_error(req.id, error_code::invalid_params,
                    "Missing or invalid 'level' parameter").to_json();
            }
            std::string level = req.params["level"].get<std::string>();
            if (level != "debug" && level != "info" && level != "notice" &&
                level != "warning" && level != "error" && level != "critical" &&
                level != "alert" && level != "emergency") {
                return response::create_error(req.id, error_code::invalid_params,
                    "Invalid log level").to_json();
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                // The session may have closed while this request waited; do not
                // recreate state that nothing would remove.
                if (session_dispatchers_.count(session_id) == 0) {
                    return response::create_error(req.id, error_code::invalid_request,
                                                  "Session not found").to_json();
                }
                session_log_levels_[session_id] = level;
            }
            LOG_INFO("Session ", session_id, " set log level to: ", level);
            return response::create_success(req.id, json::object()).to_json();
        }

        if (!is_session_initialized(session_id)) {
            LOG_WARNING("Session not initialized: ", session_id);
            return response::create_error(
                req.id,
                error_code::invalid_request,
                "Session not initialized"
            ).to_json();
        }
        
        // Find registered method handler
        context_method_handler handler;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = method_handlers_.find(req.method);
            if (it != method_handlers_.end()) {
                handler = it->second;
            }
        }
        
        if (handler) {
            const std::string rid = req.id.dump();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                in_flight_requests_[session_id].emplace(rid, false);
            }
            struct in_flight_guard {
                server& self;
                const std::string& session_id;
                const std::string& rid;
                ~in_flight_guard() {
                    std::lock_guard<std::mutex> lock(self.mutex_);
                    auto session = self.in_flight_requests_.find(session_id);
                    if (session != self.in_flight_requests_.end()) {
                        session->second.erase(rid);
                        if (session->second.empty()) {
                            self.in_flight_requests_.erase(session);
                        }
                    }
                }
            } guard{*this, session_id, rid};

            // Call handler
            LOG_INFO("Calling method handler: ", req.method);            
            json result = handler(req.params, make_request_context(req, session_id, remote_addr));
            
            // Create success response
            LOG_INFO("Method call successful: ", req.method);
            return response::create_success(req.id, result).to_json();
        }
        
        // Method not found
        LOG_WARNING("Method not found: ", req.method);
        return response::create_error(
            req.id,
            error_code::method_not_found,
            "Method not found: " + req.method
        ).to_json();
    } catch (const mcp_exception& e) {
        // MCP exception
        LOG_ERROR("MCP exception: ", e.what(), ", code: ", static_cast<int>(e.code()));
        return response::create_error(
            req.id,
            e.code(),
            mcp_exception_message(e, expose_error_details_, "Internal error")
        ).to_json();
    } catch (const std::exception& e) {
        // Other exceptions
        LOG_ERROR("Exception while processing request: ", e.what());
        return response::create_error(
            req.id,
            error_code::internal_error,
            expose_error_details_ ? "Internal error: " + std::string(e.what()) : "Internal error"
        ).to_json();
    } catch (...) {
        // Unknown exception
        LOG_ERROR("Unknown exception while processing request");
        return response::create_error(
            req.id,
            error_code::internal_error,
            "Unknown internal error"
        ).to_json();
    }
}

json server::handle_initialize(const request& req,
                               const std::string& session_id,
                               const std::string& remote_addr,
                               bool legacy_transport) {
    const json& params = req.params;

    // Version negotiation
    if (!params.contains("protocolVersion") || !params["protocolVersion"].is_string()) {
        LOG_ERROR("Missing or invalid protocolVersion parameter");
        return response::create_error(
            req.id, 
            error_code::invalid_params, 
            "Expected string for 'protocolVersion' parameter"
        ).to_json();
    }

    std::string requested_version = params["protocolVersion"].get<std::string>();
    LOG_INFO("Client requested protocol version: ", requested_version);

    // Spec: if the client requests a version we support, return that version;
    // otherwise return our latest supported version and let the client decide
    // whether to disconnect.
    std::string negotiated_version;
    if (is_supported_version(requested_version) ||
        (legacy_transport && requested_version == "2024-11-05")) { // The version that transport is from.
        negotiated_version = requested_version;
    } else {
        LOG_WARNING("Client requested unsupported version ", requested_version,
                    ", falling back to latest ", LATEST_MCP_VERSION);
        negotiated_version = LATEST_MCP_VERSION;
    }

    // Extract client info
    std::string client_name = "UnknownClient";
    std::string client_version = "UnknownVersion";
    
    if (params.contains("clientInfo")) {
        const auto& client = params["clientInfo"];
        if (!client.is_object() ||
            (client.contains("name") && !client["name"].is_string()) ||
            (client.contains("version") && !client["version"].is_string())) {
            return response::create_error(req.id, error_code::invalid_params,
                                          "Invalid clientInfo").to_json();
        }
        client_name = client.value("name", client_name);
        client_version = client.value("version", client_version);
    }

    // Handlers read this as an object. Null counts as absent: a default
    // constructed json is null, and our own sse_client sends it that way.
    auto client_capabilities = no_capabilities();
    if (params.contains("capabilities") && !params["capabilities"].is_null()) {
        if (!params["capabilities"].is_object()) {
            return response::create_error(req.id, error_code::invalid_params,
                                          "Invalid capabilities").to_json();
        }
        client_capabilities = std::make_shared<const json>(params["capabilities"]);
    }

    // Log connection
    LOG_INFO("Client connected: ", client_name, " ", client_version);
    
    // Return server info and capabilities
    json server_info;
    json capabilities;
    std::string instructions;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A concurrent stop/delete can remove the reservation during validation.
        if (!running_ || session_dispatchers_.count(session_id) == 0) {
            return response::create_error(req.id, error_code::internal_error,
                                          "Session closed during initialization").to_json();
        }
        server_info = {{"name", name_}, {"version", version_}};
        capabilities = capabilities_;
        instructions = instructions_;
        session_protocol_versions_[session_id] = negotiated_version;

        // clientInfo arrives once, here. Keeping it is what lets an operator
        // tell their own tooling apart from a client they did not start.
        auto& info = session_clients_[session_id];
        info.session_id = session_id;
        info.client_name = client_name;
        info.client_version = client_version;
        info.remote_addr = remote_addr;
        info.protocol_version = negotiated_version;
        info.client_capabilities = std::move(client_capabilities);
        info.connected_at_unix = unix_now();
        info.last_seen_unix = info.connected_at_unix;
    }

    // Announce the session now that session_clients_ holds it, so a handler
    // that calls get_sessions() sees the client it is being told about. Copied
    // under the lock and invoked outside it: a handler is host code and may do
    // arbitrary work, including calling back into this server.
    {
        std::map<std::string, session_open_handler> open_handlers_copy;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            open_handlers_copy = session_open_handler_;
        }
        for (const auto& entry : open_handlers_copy) {
            if (entry.second) {
                entry.second(session_id);
            }
        }
    }

    json result = {
        {"protocolVersion", negotiated_version},
        {"capabilities", capabilities},
        {"serverInfo", server_info}
    };

    if (!instructions.empty()) {
        result["instructions"] = instructions;
    }

    LOG_INFO("Initialization successful, waiting for notifications/initialized notification");
    
    return response::create_success(req.id, result).to_json();
}

void server::send_jsonrpc(const std::string& session_id, const json& message) {
    // Check if session ID is valid
    if (session_id.empty()) {
        LOG_WARNING("Cannot send message to empty session_id");
        return;
    }

    // Route stdio sessions directly to their newline-delimited writer.
    std::shared_ptr<stdio_sink> stdio_target;
    // Get session dispatcher
    std::shared_ptr<event_dispatcher> dispatcher;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (session_id == stdio_session_id_ && stdio_sink_) {
            stdio_target = stdio_sink_;
        } else {
            auto it = session_dispatchers_.find(session_id);
            if (it == session_dispatchers_.end()) {
                LOG_ERROR("Session not found: ", session_id);
                return;
            }
            dispatcher = it->second;
        }
    }

    if (stdio_target) {
        if (!stdio_target->write_line(wire(message))) {
            LOG_ERROR("Failed to write stdio message to session: ", session_id);
        }
        return;
    }
    
    // Confirm dispatcher is still valid
    if (!dispatcher || dispatcher->is_closed()) {
        LOG_WARNING("Cannot send to closed session: ", session_id);
        return;
    }
    
    // Send message
    bool result = dispatcher->send_event(sse_message(message));
    
    if (!result) {
        LOG_ERROR("Failed to send message to session: ", session_id);
    }
}

void server::send_request(const std::string& session_id, const request& req) {
    send_jsonrpc(session_id, req.to_json());
}

void server::broadcast_notification(const request& notification) {
    std::vector<std::string> sessions;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [sid, initialized] : session_initialized_) {
            if (initialized) {
                sessions.push_back(sid);
            }
        }
    }
    for (const auto& sid : sessions) {
        try {
            send_jsonrpc(sid, notification.to_json());
        } catch (...) {
            // Best-effort delivery; don't fail if one session is broken
        }
    }
}

// Log level ordering per MCP spec (syslog severity)
static int log_level_severity(const std::string& level) {
    if (level == "emergency") return 0;
    if (level == "alert") return 1;
    if (level == "critical") return 2;
    if (level == "error") return 3;
    if (level == "warning") return 4;
    if (level == "notice") return 5;
    if (level == "info") return 6;
    if (level == "debug") return 7;
    return 4; // default to warning
}

void server::send_log(const std::string& session_id, const std::string& level,
                      const std::string& logger, const json& data) {
    // Check if session accepts this log level
    std::string session_level;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = session_log_levels_.find(session_id);
        session_level = (it != session_log_levels_.end()) ? it->second : "warning";
    }
    if (log_level_severity(level) > log_level_severity(session_level)) {
        return; // Level too verbose for this session
    }

    json params = {{"level", level}, {"logger", logger}, {"data", data}};
    auto notif = request::create_notification("message");
    notif.params = params;
    send_jsonrpc(session_id, notif.to_json());
}

void server::broadcast_log(const std::string& level, const std::string& logger, const json& data) {
    std::vector<std::string> sessions;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [sid, initialized] : session_initialized_) {
            if (initialized) sessions.push_back(sid);
        }
    }
    for (const auto& sid : sessions) {
        try {
            send_log(sid, level, logger, data);
        } catch (...) {}
    }
}

std::vector<std::string> server::get_active_sessions() const {
    std::vector<std::string> sessions;
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [sid, initialized] : session_initialized_) {
        if (initialized) {
            sessions.push_back(sid);
        }
    }
    return sessions;
}

void server::send_progress(const std::string& session_id, const json& progress_token,
                           double progress, double total, const std::string& message) {
    if (!progress_token.is_string() && !progress_token.is_number_integer()) {
        return; // The client asked for no progress.
    }
    json params = {
        {"progressToken", progress_token},
        {"progress", progress}
    };
    if (total >= 0) {
        params["total"] = total;
    }
    if (!message.empty()) {
        params["message"] = message;
    }
    auto notif = request::create_notification("progress");
    notif.params = params;
    // Fix the method — create_notification prepends "notifications/"
    send_jsonrpc(session_id, notif.to_json());
}

bool server::is_cancelled(const json& request_id, const std::string& session_id) const {
    // A stopping server cancels everything: no notifications/cancelled can
    // still arrive, and stop() waits for these handlers to return.
    if (!running_) {
        return true;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto session = in_flight_requests_.find(session_id);
    if (session == in_flight_requests_.end()) {
        return false;
    }
    auto running = session->second.find(request_id.dump());
    return running != session->second.end() && running->second;
}

void server::send_log(const request_context& ctx, const std::string& level,
                      const std::string& logger, const json& data) {
    if (!ctx.log_level) {
        return; // This client asked for no log messages.
    }
    // Filter by the session's current level, not the one in ctx, so that a
    // logging/setLevel sent during a long request still applies.
    send_log(ctx.session_id, level, logger, data);
}

void server::send_progress(const request_context& ctx, const json& progress_token,
                           double progress, double total, const std::string& message) {
    send_progress(ctx.session_id, progress_token, progress, total, message);
}

bool server::is_cancelled(const request_context& ctx) const {
    return is_cancelled(ctx.request_id, ctx.session_id);
}

bool server::is_session_alive(const std::string& session_id) const {
    if (session_id.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return session_clients_.count(session_id) > 0;
}

request_context server::make_request_context(const request& req,
                                             const std::string& session_id,
                                             const std::string& remote_addr) const {
    request_context ctx;
    ctx.session_id = session_id;
    ctx.remote_addr = remote_addr;
    ctx.request_id = req.id;
    if (req.params.is_object() && req.params.contains("_meta") && req.params["_meta"].is_object()) {
        ctx.meta = req.params["_meta"];
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto client = session_clients_.find(session_id);
    if (client != session_clients_.end()) {
        ctx.protocol_version = client->second.protocol_version;
        ctx.client_name = client->second.client_name;
        ctx.client_version = client->second.client_version;
        ctx.client_capabilities = client->second.client_capabilities;
    }
    if (!session_id.empty()) {
        // Same default as send_log() for a session that never set a level.
        auto level = session_log_levels_.find(session_id);
        ctx.log_level = level != session_log_levels_.end() ? level->second : "warning";
    }
    return ctx;
}

std::string server::session_protocol_version(const std::string& session_id) const {
    if (session_id.empty()) {
        return "";
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = session_protocol_versions_.find(session_id);
    return it != session_protocol_versions_.end() ? it->second : "";
}

bool server::is_session_initialized(const std::string& session_id) const {
    // Check if session ID is valid
    if (session_id.empty()) {
        return false;
    }
    
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = session_initialized_.find(session_id);
        return (it != session_initialized_.end() && it->second);
    } catch (const std::exception& e) {
        LOG_ERROR("Exception checking if session is initialized: ", e.what());
        return false;
    }
}

void server::set_session_initialized(const std::string& session_id, bool initialized) {
    // Check if session ID is valid
    if (session_id.empty()) {
        LOG_WARNING("Cannot set initialization state for empty session_id");
        return;
    }

    try {
        std::lock_guard<std::mutex> lock(mutex_);
        // Check if session still exists (either SSE or HTTP mode)
        auto it = session_dispatchers_.find(session_id);
        bool has_dispatcher = (it != session_dispatchers_.end());

        // Both transports reserve a dispatcher. Never resurrect state after
        // a concurrent deletion or shutdown removed it.
        if (!has_dispatcher) {
            return;
        }

        session_initialized_[session_id] = initialized;
    } catch (const std::exception& e) {
        LOG_ERROR("Exception setting session initialization state: ", e.what());
    }
}

std::string server::generate_session_id() const {
    std::array<unsigned char, 16> bytes{};
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    arc4random_buf(bytes.data(), bytes.size());
#else
    std::random_device rd;
    for (auto& byte : bytes) {
        byte = static_cast<unsigned char>(rd() & 0xff);
    }
#endif

    // RFC 4122 version 4 UUID bits.
    bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0f) | 0x40);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3f) | 0x80);

    std::stringstream ss;
    ss << std::hex << std::setfill('0');
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            ss << "-";
        }
        ss << std::setw(2) << static_cast<int>(bytes[i]);
    }

    return ss.str();
}

void server::start_maintenance_thread() {
    // Reap completed heartbeat threads even when session expiry is disabled.
    std::lock_guard<std::mutex> lock(maintenance_mutex_);
    if (maintenance_thread_run_) {
        return;
    }

    maintenance_thread_run_ = true;
    maintenance_thread_ = std::make_unique<std::thread>([this]() {
        server_thread_scope scope(this);
        const auto check_interval =
            std::chrono::seconds(1);
        while (true) {
            // Reclaim completed threads promptly, including with expiry disabled.
            std::unique_lock<std::mutex> lock(maintenance_mutex_);
            auto should_exit = maintenance_cond_.wait_for(lock, check_interval, [this] {
                return !maintenance_thread_run_;
            });
            if (should_exit) {
                LOG_INFO("Maintenance thread exiting");
                return;
            }
            lock.unlock();

            try {
                check_inactive_sessions();
                reap_finished_sse_threads();
            } catch (const std::exception& e) {
                LOG_ERROR("Exception in maintenance thread: ", e.what());
            } catch (...) {
                LOG_ERROR("Unknown exception in maintenance thread");
            }
        }
    });
}

void server::stop_maintenance_thread() {
    std::unique_ptr<std::thread> thread_to_join;
    {
        std::lock_guard<std::mutex> lock(maintenance_mutex_);
        maintenance_thread_run_ = false;
        thread_to_join = std::move(maintenance_thread_);
    }

    maintenance_cond_.notify_one();

    if (thread_to_join && thread_to_join->joinable()) {
        try {
            thread_to_join->join();
        } catch (const std::exception& e) {
            LOG_ERROR("Failed to join maintenance thread: ", e.what());
        }
    }
}

void server::check_inactive_sessions() {
    if (!running_ || session_timeout_ == 0) return;

    const auto now = std::chrono::steady_clock::now();
    const auto timeout = std::chrono::seconds(session_timeout_);
    
    std::vector<std::string> sessions_to_close;
    
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [session_id, dispatcher] : session_dispatchers_) {
            if (now - dispatcher->last_activity() > timeout) {
                // Exceeded idle time limit
                sessions_to_close.push_back(session_id);
            }
        }
    }
    
    // Close inactive sessions
    for (const auto& session_id : sessions_to_close) {
        LOG_INFO("Closing inactive session: ", session_id);
        
        close_session(session_id);
    }
}

bool server::set_mount_point(const std::string& mount_point, const std::string& dir, httplib::Headers headers) {
    return http_server_->set_mount_point(mount_point, dir, headers);
}

void server::close_session(const std::string& session_id) {
    // Snapshot state under lock. Idempotent: second concurrent caller finds
    // nothing to clean up and returns silently. Thread ownership stays in
    // sse_threads_ so server::stop() can join on shutdown.
    std::shared_ptr<event_dispatcher> dispatcher_to_close;
    std::map<std::string, session_cleanup_handler> cleanup_handlers_copy;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        auto dispatcher_it = session_dispatchers_.find(session_id);
        if (dispatcher_it == session_dispatchers_.end()) {
            // Already cleaned up by another caller — nothing to do.
            return;
        }

        dispatcher_to_close = dispatcher_it->second;
        session_dispatchers_.erase(dispatcher_it);

        session_initialized_.erase(session_id);
        session_protocol_versions_.erase(session_id);
        session_clients_.erase(session_id);
        session_log_levels_.erase(session_id);
        in_flight_requests_.erase(session_id);
        session_subscriptions_.erase(session_id);
        // Copy cleanup handlers so we can invoke them without holding the lock.
        cleanup_handlers_copy = session_cleanup_handler_;
    }

    // Close dispatcher outside the lock so threads waiting in wait_event
    // can wake immediately without contending for mutex_.
    if (dispatcher_to_close && !dispatcher_to_close->is_closed()) {
        dispatcher_to_close->close();
    }

    // Invoke cleanup handlers outside the lock. Handlers may do arbitrary
    // work including callbacks that re-enter the server; holding mutex_
    // would deadlock.
    try {
        for (const auto& [key, handler] : cleanup_handlers_copy) {
            (void)key;
            try {
                handler(session_id);
            } catch (const std::exception& e) {
                LOG_WARNING("Session cleanup handler threw: ", session_id, ", ", e.what());
            } catch (...) {
                LOG_WARNING("Session cleanup handler threw unknown exception: ", session_id);
            }
        }
    } catch (...) {
        // Defensive — the inner try/catch should have caught everything.
    }

    // The heartbeat publishes completion after returning from cleanup. The
    // maintenance loop / next SSE admission reaps it; stop() joins the rest.
}

} // namespace mcp
