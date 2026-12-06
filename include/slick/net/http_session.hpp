#pragma once

#include <slick/net/http.hpp>
#include <chrono>
#include <memory>

namespace slick::net {

// One persistent HTTP/1.1 connection to a single origin, shared by the requests made through this object,
// which run one at a time. Nothing is retried, not even when the peer had closed what looked like an idle
// keep-alive connection. Safe to call from any thread.
class HttpSession {
public:
    using Headers = std::vector<std::pair<std::string, std::string>>;
    using Callback = std::function<void(Http::Response)>;
    struct Options {
        std::chrono::milliseconds timeout{30000};
        std::size_t body_limit = 16 * 1024 * 1024;
        // Pacing hooks, each returns the earliest time the step it guards may start: reserve_connection
        // before a new connection, reserve_request before a request.
        std::function<std::chrono::steady_clock::time_point()> reserve_connection;
        std::function<std::chrono::steady_clock::time_point()> reserve_request;
    };
    explicit HttpSession(std::string origin);
    HttpSession(std::string origin, Options options);
    ~HttpSession();
    HttpSession(const HttpSession&) = delete;
    HttpSession& operator=(const HttpSession&) = delete;
    Http::Response request(std::string method, std::string target, std::string body = {}, Headers headers = {});
    void async_request(std::string method, std::string target, std::string body,
                       Headers headers, Callback callback, boost::asio::any_io_executor executor = {});
    // Arguments are moved into the job before the coroutine first suspends. The handler resumes on the
    // coroutine's executor, which must stay alive until the request completes.
    boost::asio::awaitable<Http::Response> co_request(std::string method, std::string target,
                                                    std::string body = {}, Headers headers = {});
    void close();
private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
}
