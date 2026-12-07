#include <slick/net/http_session.hpp>
#include <slick/net/detail/url.hpp>
#include <slick/net/tls.hpp>
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast.hpp>
#include <deque>
#include <atomic>
#include <future>
#include <thread>

namespace slick::net {
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;
namespace {
struct Runtime {
    asio::io_context io;
    asio::executor_work_guard<asio::io_context::executor_type> work{io.get_executor()};
    asio::thread_pool callbacks{1};  // one thread keeps a session's callbacks in request order
    std::thread thread{[this] { io.run(); }};
    ~Runtime() { work.reset(); io.stop(); thread.join(); callbacks.join(); }
};
Runtime& runtime() { static Runtime value; return value; }
Http::Response failure(std::string message) {
    Http::Response r;
    r.transport_error = std::move(message);
    return r;
}
}
struct HttpSession::Impl : std::enable_shared_from_this<Impl> {
    struct Job { std::string method, target, body; Headers headers; Callback done; };
    asio::strand<asio::io_context::executor_type> strand{asio::make_strand(runtime().io)};
    tcp::resolver resolver{strand};
    asio::steady_timer timer{strand}, deadline{strand};
    detail::url_parts origin;
    Options options;
    std::unique_ptr<beast::tcp_stream> plain;
    std::unique_ptr<asio::ssl::stream<beast::tcp_stream>> tls;
    beast::flat_buffer buffer;
    std::deque<Job> queue;
    bool pumping = false, expired = false;
    std::atomic<bool> closed{false};
    std::uint64_t generation = 0;
    Impl(std::string url, Options opts) : origin(detail::parse_url_parts(url, "http", "https")), options(std::move(opts)) {
        if (origin.host.empty() || origin.target != "/" || url.find_first_of("?#") != std::string::npos) {
            throw std::invalid_argument("HTTP session requires an origin without path, query or fragment");
        }
        if (options.timeout.count() <= 0 || !options.body_limit) {
            throw std::invalid_argument("Invalid HTTP session limits");
        }
    }
    void cancel_io() {
        resolver.cancel();
        boost::system::error_code ignored;
        if (plain) {
            plain->socket().close(ignored);
        }
        if (tls) {
            beast::get_lowest_layer(*tls).socket().close(ignored);
        }
    }
    void reset() { cancel_io(); plain.reset(); tls.reset(); buffer.consume(buffer.size()); }
    void check() const {
        if (closed.load()) {
            throw std::runtime_error("HTTP session closed");
        }
        if (expired) {
            throw std::runtime_error("HTTP request timed out");
        }
    }
    void arm_deadline() {
        expired = false;
        const auto epoch = ++generation;
        deadline.expires_after(options.timeout);
        deadline.async_wait([self = shared_from_this(), epoch](auto ec) {
            if (!ec && self->generation == epoch) {
                self->expired = true;
                self->cancel_io();
            }
        });
    }
    void disarm_deadline() { ++generation; deadline.cancel(); }
    asio::awaitable<void> connect() {
        if (options.reserve_connection) {
            timer.expires_at(options.reserve_connection());
            co_await timer.async_wait(asio::use_awaitable);
        }
        check();
        arm_deadline();
        auto endpoints = co_await resolver.async_resolve(origin.host, std::to_string(origin.port), asio::use_awaitable);
        check();
        if (origin.use_ssl) {
            tls = std::make_unique<asio::ssl::stream<beast::tcp_stream>>(strand, tls_context());
            if (auto ec = detail::set_tls_peer_host(tls->native_handle(), origin.host)) {
                throw boost::system::system_error(ec);
            }
            co_await beast::get_lowest_layer(*tls).async_connect(endpoints, asio::use_awaitable);
            check();
            co_await tls->async_handshake(asio::ssl::stream_base::client, asio::use_awaitable);
        } else {
            plain = std::make_unique<beast::tcp_stream>(strand);
            co_await plain->async_connect(endpoints, asio::use_awaitable);
        }
        check();
    }
    // Why the job cannot be sent, empty when it can. Runs before anything connects, so a rejected request
    // never opens a connection, and a CR/LF in a header cannot inject extra headers or requests.
    static std::string validate(const Job& job) {
        const auto has_crlf = [](const std::string& text) { return text.find_first_of("\r\n") != std::string::npos; };
        if (http::string_to_verb(job.method) == http::verb::unknown || job.target.empty() || job.target.front() != '/' ||
            has_crlf(job.target) || job.target.find(' ') != std::string::npos) {
            return "Invalid HTTP request";
        }
        for (const auto& [key, value] : job.headers) {
            if (key.empty() || has_crlf(key) || key.find(':') != std::string::npos || has_crlf(value)) {
                return "Invalid HTTP header";
            }
        }
        return {};
    }
    template<class Stream> asio::awaitable<Http::Response> exchange(Stream& stream, Job& job) {
        const auto method = http::string_to_verb(job.method);
        http::request<http::string_body> req{method, job.target, 11};
        req.set(http::field::host, detail::format_host_header(origin));
        for (const auto& [key, value] : job.headers) {
            req.set(key, value);
        }
        req.body() = std::move(job.body);
        req.prepare_payload();
        co_await http::async_write(stream, req, asio::use_awaitable);
        check();
        http::response_parser<http::string_body> parser;
        parser.body_limit(options.body_limit);
        if (method == http::verb::head) {
            parser.skip(true);  // a HEAD response has headers (with a Content-Length) but no body
        }
        co_await http::async_read(stream, buffer, parser, asio::use_awaitable);
        check();
        auto& res = parser.get();
        Http::Response result{static_cast<std::uint32_t>(res.result_int()), std::string(res.reason()), std::move(res.body())};
        for (const auto& field : res.base()) {
            result.headers.emplace_back(field.name_string(), field.value());
        }
        // need_eof: the body ended with the connection, which the peer has closed
        if (!res.keep_alive() || res.need_eof() || !req.keep_alive()) {
            reset();
        }
        co_return result;
    }
    // self keeps the Impl alive while the coroutine is suspended, even after the HttpSession is destroyed
    asio::awaitable<void> pump([[maybe_unused]] std::shared_ptr<Impl> self) {
        while (!queue.empty()) {
            auto job = std::move(queue.front());
            queue.pop_front();
            Http::Response result;
            expired = false;
            if (auto problem = validate(job); !problem.empty()) {
                try {
                    job.done(failure(std::move(problem)));
                } catch (...) { /* consumer exceptions cannot stop transport */ }
                continue;
            }
            try {
                check();
                // Pacing is outside the network deadline.
                if (!plain && !tls) co_await connect();
                check();
                disarm_deadline();
                if (options.reserve_request) {
                    timer.expires_at(options.reserve_request());
                    co_await timer.async_wait(asio::use_awaitable);
                    check();
                }
                arm_deadline();
                // Keep this an if/else: GCC awaits both arms of a `tls ? co_await ... : co_await ...`
                // conditional (PR 98691), so the request also ran on the null stream.
                if (tls) {
                    result = co_await exchange(*tls, job);
                } else {
                    result = co_await exchange(*plain, job);
                }
            } catch (const std::exception& e) {
                result = failure(closed.load() ? "HTTP session closed" : expired ? "HTTP request timed out" : e.what());
                reset();
            }
            disarm_deadline();
            try {
                job.done(std::move(result));
            } catch (...) { /* consumer exceptions cannot stop transport */ }
        }
        pumping = false;
    }
    void submit(Job job) {
        asio::post(strand, [self = shared_from_this(), job = std::move(job)]() mutable {
            self->queue.push_back(std::move(job));
            if (!self->pumping) {
                self->pumping = true;
                asio::co_spawn(self->strand, self->pump(self), asio::detached);
            }
        });
    }
    void close() {
        closed.store(true);
        asio::post(strand, [self = shared_from_this()] { self->timer.cancel(); self->cancel_io(); });
    }
};
HttpSession::HttpSession(std::string origin) : HttpSession(std::move(origin), Options{}) {}
HttpSession::HttpSession(std::string origin, Options options) : impl_(std::make_shared<Impl>(std::move(origin), std::move(options))) {}
HttpSession::~HttpSession() { close(); }
void HttpSession::close() { impl_->close(); }
Http::Response HttpSession::request(std::string method, std::string target, std::string body, Headers headers) {
    auto promise = std::make_shared<std::promise<Http::Response>>();
    auto future = promise->get_future();
    impl_->submit({std::move(method), std::move(target), std::move(body), std::move(headers),
        [promise](auto response) { promise->set_value(std::move(response)); }});
    return future.get();
}
void HttpSession::async_request(std::string method, std::string target, std::string body, Headers headers,
                                Callback callback, asio::any_io_executor executor) {
    if (!executor) executor = runtime().callbacks.get_executor();
    impl_->submit({std::move(method), std::move(target), std::move(body), std::move(headers),
        [callback = std::move(callback), executor](auto response) mutable {
            asio::post(executor, [callback = std::move(callback), response = std::move(response)]() mutable {
                try {
                    callback(std::move(response));
                } catch (...) {}
            });
        }});
}
asio::awaitable<Http::Response> HttpSession::co_request(std::string method, std::string target, std::string body, Headers headers) {
    // async_initiate owns the job and the impl before the coroutine first suspends.
    return asio::async_initiate<decltype(asio::use_awaitable), void(Http::Response)>(
        [impl = impl_, job = Impl::Job{std::move(method), std::move(target), std::move(body), std::move(headers), {}}](auto handler) mutable {
            auto executor = asio::get_associated_executor(handler);
            auto completion = std::make_shared<decltype(handler)>(std::move(handler));
            job.done = [executor, completion](auto response) mutable {
                asio::post(executor, [completion, response = std::move(response)]() mutable { (*completion)(std::move(response)); });
            };
            impl->submit(std::move(job));
        }, asio::use_awaitable);
}
}
