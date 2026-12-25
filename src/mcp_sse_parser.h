/**
 * @file mcp_sse_parser.h
 * @brief Splits a server-sent event stream into events
 */

#ifndef MCP_SSE_PARSER_H
#define MCP_SSE_PARSER_H

#include <cstddef>
#include <string>

namespace mcp {

// Takes the stream in chunks of any size. Lines end in CR LF, LF or CR.
class sse_parser {
public:
    explicit sse_parser(size_t max_event_bytes) : max_event_bytes_(max_event_bytes) {}

    // Calls on_event(type, data) for each complete event. False means that an
    // event was too large, and the stream should be closed.
    template <typename F>
    bool feed(const char* bytes, size_t length, F&& on_event) {
        for (size_t i = 0; i < length; ++i) {
            const char c = bytes[i];
            const bool second_of_pair = c == '\n' && after_cr_;
            after_cr_ = c == '\r';
            if (second_of_pair) {
                continue;
            }
            if (c != '\r' && c != '\n') {
                if (line_.size() + data_.size() >= max_event_bytes_) return false;
                line_ += c;
            } else if (!line_.empty()) {
                take_field();
                line_.clear();
            } else {
                if (has_data_) on_event(type_.empty() ? "message" : type_, data_);
                type_.clear();
                data_.clear();
                has_data_ = false;
            }
        }
        return true;
    }

private:
    void take_field() {
        const auto colon = line_.find(':');
        const std::string name = line_.substr(0, colon); // Empty for a comment.
        std::string value;
        if (colon != std::string::npos) {
            const bool space = colon + 1 < line_.size() && line_[colon + 1] == ' ';
            value = line_.substr(colon + (space ? 2 : 1));
        }
        if (name == "event") {
            type_ = value;
        } else if (name == "data") {
            if (has_data_) data_ += '\n';
            data_ += value;
            has_data_ = true;
        }
    }

    size_t max_event_bytes_;
    std::string line_;
    std::string type_;
    std::string data_;
    bool has_data_ = false;
    bool after_cr_ = false;
};

} // namespace mcp

#endif // MCP_SSE_PARSER_H
