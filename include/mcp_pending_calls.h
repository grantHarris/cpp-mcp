/**
 * @file mcp_pending_calls.h
 * @brief The requests a client has sent and is waiting on
 */

#ifndef MCP_PENDING_CALLS_H
#define MCP_PENDING_CALLS_H

#include "mcp_message.h"

#include <cstdint>
#include <future>
#include <map>
#include <mutex>
#include <string>

namespace mcp {

/**
 * @class pending_calls
 * @brief Matches responses to requests over the life of one connection
 *
 * A client adds a request before it sends it, so that a fast answer finds it.
 * Whatever reads the connection opens the calls when it is usable, and closes
 * them when it ends: no answer can come after that, so every caller is told at
 * once, and later ones are refused. Each opening is a new generation.
 */
class pending_calls {
public:
    // Accept requests, for a new connection. Returns its generation, never 0.
    uint64_t open() {
        std::lock_guard<std::mutex> lock(mutex_);
        open_ = true;
        return ++generation_;
    }

    // Fail every waiting request, and refuse new ones until open().
    void close(const std::string& reason) {
        std::map<json, std::promise<json>> failed;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            open_ = false;
            failed.swap(calls_);
        }
        for (auto& call : failed) {
            fail(call.second, error_code::internal_error, reason);
        }
    }

    // Wait for an answer to `id`. A generation other than 0 must be current.
    std::future<json> add(const json& id, uint64_t generation = 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!open_ || (generation != 0 && generation != generation_)) {
            throw mcp_exception(error_code::internal_error, "Connection to the server closed");
        }
        std::promise<json> promise;
        auto answer = promise.get_future();
        calls_[id] = std::move(promise);
        return answer;
    }

    // Stop waiting, for a request that timed out or was never sent.
    void forget(const json& id) {
        std::lock_guard<std::mutex> lock(mutex_);
        calls_.erase(id);
    }

    void fail(const json& id, const std::string& reason) {
        std::promise<json> promise;
        if (take(id, promise)) {
            fail(promise, error_code::internal_error, reason);
        }
    }

    // Deliver a response object. False if nobody waits for it.
    bool complete(const json& response) {
        std::promise<json> promise;
        if (!take(response.at("id"), promise)) {
            return false;
        }
        const auto error = response.find("error");
        if (error == response.end()) {
            promise.set_value(response.value("result", json::object()));
            return true;
        }
        // A server may get the error's shape wrong; the caller must still hear.
        auto code = error_code::internal_error;
        std::string message = "Server returned an error";
        if (error->is_object()) {
            const auto given_code = error->find("code");
            if (given_code != error->end() && given_code->is_number_integer()) {
                code = static_cast<error_code>(given_code->get<int>());
            }
            const auto given_message = error->find("message");
            if (given_message != error->end() && given_message->is_string()) {
                message = given_message->get<std::string>();
            }
        }
        fail(promise, code, message);
        return true;
    }

private:
    static void fail(std::promise<json>& promise, error_code code, const std::string& message) {
        promise.set_exception(std::make_exception_ptr(mcp_exception(code, message)));
    }

    bool take(const json& id, std::promise<json>& promise) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = calls_.find(id);
        if (it == calls_.end()) {
            return false;
        }
        promise = std::move(it->second);
        calls_.erase(it);
        return true;
    }

    std::mutex mutex_;
    std::map<json, std::promise<json>> calls_;
    bool open_ = false;
    uint64_t generation_ = 0;
};

} // namespace mcp

#endif // MCP_PENDING_CALLS_H
