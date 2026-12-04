#include <slick/net/detail/websocket_impl.hpp>
#include <slick/net/detail/write_chain_gate.hpp>
#include <slick/net/tls.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <slick/queue.hpp>

#include <algorithm>
#include <cstring>
#include <format>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace beast = boost::beast;
namespace asio = boost::asio;
namespace http = beast::http;
namespace websocket = beast::websocket;
namespace ssl = boost::asio::ssl;
using tcp = boost::asio::ip::tcp;

namespace slick::net::detail {

namespace {
    using plain_stream = websocket::stream<beast::tcp_stream>;
    using tls_stream = websocket::stream<ssl::stream<beast::tcp_stream>>;

    // The most Beast's async_read() asks for when it is not already inside a larger frame
    constexpr std::size_t read_chunk_size = 1536;

    // Errors that only mean the connection is going or gone
    bool is_expected_close_error(const beast::error_code& ec) {
        return ec == websocket::error::closed ||
               ec == asio::error::eof ||
               ec == asio::error::operation_aborted ||
               ec == ssl::error::stream_truncated ||
               (ec.value() == 995 && ec.category() == boost::system::system_category());
    }
}

// Everything but the lifecycle flags. Handlers keep the owner, and with it this object, alive.
struct websocket_core::transport {
    transport(websocket_core& owner, std::size_t write_buffer_size)
        : owner_(owner)
        , w_buffer_(write_buffer_size) {
    }

    // Calls f with whichever of the two streams this session uses
    template<typename F>
    decltype(auto) with_stream(F&& f) {
        if (use_ssl_) {
            return f(*wss_);
        }
        return f(*ws_);
    }

    std::shared_ptr<websocket_core> keep_alive() {
        return owner_.shared_from_this();
    }

    // True once the session should stop connecting. Ends CONNECTING as a side effect.
    bool abort_connect() {
        if (owner_.status() == Status::CONNECTING && !owner_.open_cancelled() && !owner_.is_detached()) {
            return false;
        }
        LOG_DEBUG("Abort connect. WebSocket {} is not CONNECTING", owner_.url_);
        owner_.end_connecting();
        return true;
    }

    template<typename Stream>
    asio::awaitable<void> run_session(Stream& stream);
    bool close(websocket::close_code code);
    void read_message();
    void read_some();
    void on_read_some(beast::error_code ec, std::size_t bytes_transferred);
    void on_read(beast::error_code ec);
    void on_data_failed(const char* what);
    void do_write();
    std::pair<char*, std::uint32_t> next_queued_write();
    void maybe_start_queued_write();
    void on_write(beast::error_code ec, std::size_t bytes_transferred);
    void on_close(beast::error_code ec);

    // Binds a member function as a completion handler that keeps the session alive
    template<typename F>
    auto bind(F f) {
        return [this, f, self = keep_alive()](auto&&... args) {
            (this->*f)(std::forward<decltype(args)>(args)...);
        };
    }

    websocket_core& owner_;
    std::unique_ptr<tls_stream> wss_;
    std::unique_ptr<plain_stream> ws_;
    std::string host_;
    std::string path_;
    uint_fast16_t port_ = 0;
    bool use_ssl_ = true;
    slick::queue<char> w_buffer_;
    std::uint64_t w_cursor_{0};
    // Held while a write chain exists: a posted wakeup, a frame being written, or a chain parked
    // until CONNECTED. A send() that finds it held posts no wakeup of its own.
    write_chain_gate write_chain_;
    // The write chain stopped before CONNECTED and waits for maybe_start_queued_write().
    // Service thread only, like the members below.
    bool write_parked_{false};
    bool read_started_{false};
    std::size_t message_size_{0};  // Bytes of the message being read
};

websocket_core::websocket_core(
    std::string url,
    std::function<void()> on_connected,
    std::function<void()> on_disconnected,
    std::function<void(const char*, std::size_t)> on_data,
    std::function<void(std::string &&err)> on_error,
    std::size_t write_buffer_size,
    bool shared_backend)
    : on_data_(std::move(on_data))
    , url_(std::move(url))
    , on_connected_(std::move(on_connected))
    , on_diconnected_(std::move(on_disconnected))
    , on_error_(std::move(on_error))
    , shared_backend_(shared_backend)
    , io_(std::make_unique<transport>(*this, write_buffer_size))
{
    auto parts = parse_websocket_url(url_);
    io_->host_ = std::move(parts.host);
    io_->path_ = std::move(parts.path);
    io_->port_ = parts.port;
    io_->use_ssl_ = parts.use_ssl;

    if (io_->use_ssl_) {
        io_->wss_ = std::make_unique<tls_stream>(asio::make_strand(websocket_ioc()), tls_context());
    } else {
        io_->ws_ = std::make_unique<plain_stream>(asio::make_strand(websocket_ioc()));
    }
}

websocket_core::~websocket_core() = default;

void websocket_core::set_on_buffer_released(std::function<void()> cb) {
    if (!shared_backend_) {
        cb();
        return;
    }
    on_buffer_released_ = std::move(cb);
    auto expected = ReleaseState::kActive;
    if (!release_state_.compare_exchange_strong(expected, ReleaseState::kCallbackSet,
                                                std::memory_order_release,
                                                std::memory_order_acquire)) {
        on_buffer_released_();
    }
}

void websocket_core::release_buffer() noexcept {
    if (shared_backend_) {
        auto prev = release_state_.exchange(ReleaseState::kReleased, std::memory_order_acq_rel);
        if (prev == ReleaseState::kCallbackSet) {
            on_buffer_released_();
        }
    }
}

void websocket_core::end_connecting() noexcept {
    Status expected = Status::CONNECTING;
    status_.compare_exchange_strong(expected, Status::DISCONNECTED,
                                    std::memory_order_acq_rel, std::memory_order_relaxed);
}

void websocket_core::open() {
    if (open_cancelled() || is_detached()) {
        // Deferred open that was cancelled or abandoned: forward buffer ownership.
        end_connecting();
        release_buffer();
        return;
    }
    Status expected = Status::DISCONNECTED;
    if (!status_.compare_exchange_strong(expected, Status::CONNECTING, std::memory_order_acq_rel)) {
        if (expected != Status::CONNECTING || session_started_.exchange(true, std::memory_order_acq_rel)) {
            if (expected == Status::CONNECTED) {
                LOG_DEBUG("open: WebSocket {} already connected", url_);
            }
            else if (expected == Status::CONNECTING) {
                LOG_DEBUG("open: WebSocket {} is connecting", url_);
            }
            else {
                LOG_DEBUG("open: WebSocket {} is disconnecting", url_);
            }
            return;
        }
        // mark_pending_open() pre-set CONNECTING and we won the session_started_ exchange.
    }
    else {
        session_started_.store(true, std::memory_order_release);
    }
    LOG_INFO("Opening WebSocket {}", url_);
    asio::co_spawn(websocket_ioc(),
        io_->with_stream([this](auto& stream) { return io_->run_session(stream); }),
        [self = shared_from_this()](std::exception_ptr eptr) {
            std::string err;
            bool failed = false;
            if (eptr) {
                try {
                    std::rethrow_exception(eptr);
                } catch (const std::exception& e) {
                    failed = true;
                    err = e.what();
                }
            }
            if (self->io_->read_started_) {
                if (failed) {
                    self->close();
                    self->status_.store(Status::DISCONNECTED, std::memory_order_release);
                    if (websocket_running() && !self->is_detached()) {
                        self->on_error_(std::move(err));
                        self->on_diconnected_();
                    }
                }
                return;
            }
            const auto prev = self->status_.exchange(Status::DISCONNECTED, std::memory_order_acq_rel);
            if (websocket_running() && !self->is_detached()) {
                if (failed && prev != Status::DISCONNECTING) {
                    self->on_error_(std::move(err));
                }
                if (failed || prev == Status::DISCONNECTING) {
                    self->on_diconnected_();
                }
            }
            self->release_buffer();
        });

    start_websocket_service();
}

// Connects, handshakes and starts the read loop
template<typename Stream>
asio::awaitable<void> websocket_core::transport::run_session(Stream& stream) {
    try {
        if (abort_connect()) {
            co_return;
        }
        tcp::resolver resolver(asio::make_strand(websocket_ioc()));
        auto result = co_await resolver.async_resolve(host_, std::to_string(port_), asio::use_awaitable);
        // close() has no socket to cancel while resolving
        if (abort_connect()) {
            co_return;
        }

        if constexpr (std::is_same_v<Stream, tls_stream>) {
            // Set SNI and the host name/IP the server certificate must match
            if (auto ec = set_tls_peer_host(stream.next_layer().native_handle(), host_)) {
                throw beast::system_error{ec};
            }
        }

        beast::get_lowest_layer(stream).expires_after(std::chrono::seconds(30));
        auto ep = co_await beast::get_lowest_layer(stream).async_connect(result, asio::use_awaitable);
        // Keep host_ unchanged for reconnects; build the host header with the actual port.
        const auto host_header = format_authority(host_, ep.port());

        if constexpr (std::is_same_v<Stream, tls_stream>) {
            beast::get_lowest_layer(stream).expires_after(std::chrono::seconds(30));
            if (auto [ec] = co_await stream.next_layer().async_handshake(
                    ssl::stream_base::client, asio::as_tuple(asio::use_awaitable)); ec) {
                throw_tls_handshake_error(stream.next_layer().native_handle(), ec);
            }
        }

        beast::get_lowest_layer(stream).expires_never();
        stream.set_option(websocket::stream_base::timeout::suggested(beast::role_type::client));
        stream.set_option(websocket::stream_base::decorator(
            [](websocket::request_type& req) {
                req.set(http::field::user_agent,
                    std::string(BOOST_BEAST_VERSION_STRING) + " websocket-client-coro");
            }));

        co_await stream.async_handshake(host_header, path_, asio::use_awaitable);

        if (!websocket_running() || owner_.open_cancelled() || owner_.is_detached()) [[unlikely]] {
            owner_.end_connecting();
            co_return;
        }

        Status expected = Status::CONNECTING;
        if (!owner_.status_.compare_exchange_strong(expected, Status::CONNECTED,
                                                    std::memory_order_acq_rel, std::memory_order_relaxed)) [[unlikely]] {
            co_return;
        }

        if (!owner_.is_detached()) {
            owner_.on_connected_();
        }

        if (owner_.status() != Status::CONNECTED || owner_.is_detached()) {
            co_return;
        }

        // Discard any partial bytes a previous session left committed-but-unpublished.
        owner_.clear_read_buffer();
        maybe_start_queued_write();
        read_started_ = true;
        read_message();
    }
    catch (beast::system_error const& se) {
        if (se.code() != websocket::error::closed) {
            throw;
        }
    }
}

// Reads one whole message into the owner's buffer, as Beast's async_read() does, but through the
// async_read_some() overload for a plain buffer, which does not depend on the buffer type
void websocket_core::transport::read_message() {
    message_size_ = 0;
    read_some();
}

void websocket_core::transport::read_some() {
    with_stream([this](auto& stream) {
        const auto room = owner_.read_room();
        const std::size_t size = room == 0 ? 1 : stream.read_size_hint(std::size_t{(std::min)(room, read_chunk_size)});
        asio::mutable_buffer buffer;
        try {
            buffer = owner_.prepare(size);
        }
        catch (const std::length_error&) {
            asio::post(stream.get_executor(), [this, self = keep_alive()]() {
                on_read(websocket::error::buffer_overflow);
            });
            return;
        }
        stream.async_read_some(buffer, bind(&transport::on_read_some));
    });
}

void websocket_core::transport::on_read_some(beast::error_code ec, std::size_t bytes_transferred) {
    owner_.commit(bytes_transferred);
    message_size_ += bytes_transferred;
    if (!ec && !with_stream([](auto& stream) { return stream.is_message_done(); })) {
        read_some();
        return;
    }
    on_read(ec);
}

void websocket_core::transport::on_read(beast::error_code ec) {
    if (ec) {
        if (websocket_running() && owner_.status() == Status::CONNECTED && !is_expected_close_error(ec)) {
            if (!owner_.is_detached()) {
                owner_.on_error_(std::format("Failed to read {}", ec.message()));
            }
            close(ec == websocket::error::buffer_overflow ? websocket::close_code::too_big
                                                          : websocket::close_code::normal);
        }
        else if (owner_.status() == Status::CONNECTED) {
            owner_.status_.store(Status::DISCONNECTED, std::memory_order_release);
            if (!owner_.is_detached()) {
                owner_.on_diconnected_();
            }
        }
        // Read loop terminated, hand the backend to the next session
        owner_.release_buffer();
        return;
    }

    if (websocket_running() && owner_.status() == Status::CONNECTED && !owner_.is_detached()) {
        try {
            owner_.deliver(message_size_);
        }
        catch (const std::exception& e) {
            on_data_failed(e.what());
            return;
        }
        catch (...) {
            on_data_failed("unknown exception");
            return;
        }
        read_message();
    }
    else {
        owner_.release_buffer();
    }
}

// onData threw: end the session rather than leave it CONNECTED with nothing reading
void websocket_core::transport::on_data_failed(const char* what) {
    LOG_ERROR("WebSocket {} onData callback error: {}", owner_.url_, what);
    // Closing first keeps a throwing onError from leaving the session open, and lets onError reconnect
    close(websocket::close_code::internal_error);
    if (websocket_running() && !owner_.is_detached()) {
        owner_.on_error_(std::format("onData callback error: {}", what));
    }
    owner_.release_buffer();
}

void websocket_core::transport::do_write() {
    if (owner_.status() != Status::CONNECTED) [[unlikely]] {
        // Park with the write chain still owned, so sends queued while CONNECTING post no wakeups;
        // maybe_start_queued_write() resumes the chain once the handshake reaches CONNECTED.
        write_parked_ = true;
        return;
    }
    auto [msg, len] = next_queued_write();
    if (msg) {
        const bool is_binary = msg[0];
        const bool suppress_log = msg[1];
        msg += 2;
        len -= 2;

        if (!suppress_log) {
            LOG_DEBUG("--> {}", std::string_view(msg, len));
        }

        with_stream([this, msg, len, is_binary](auto& stream) {
            stream.binary(is_binary);
            stream.async_write(asio::buffer(msg, len), bind(&transport::on_write));
        });
    }
}

// The next record for the write chain, or {nullptr, 0} once the queue is drained and the chain has ended.
std::pair<char*, std::uint32_t> websocket_core::transport::next_queued_write() {
    auto record = w_buffer_.read(w_cursor_);
    if (record.first) {
        return record;
    }
    // The queue ran dry, so end the chain and look once more. Probing off a copy of the cursor keeps
    // w_cursor_ on this record for the wakeup of a send() that claims the gate ahead of this probe.
    auto cursor = w_cursor_;
    if (!write_chain_.ended_or_reclaimed([&]() {
            record = w_buffer_.read(cursor);
            return record.first != nullptr;
        })) {
        return {nullptr, 0};
    }
    w_cursor_ = cursor;
    return record;
}

void websocket_core::transport::maybe_start_queued_write() {
    // Only a parked chain is resumed here. The gate may also be owned by a send() whose wakeup has not
    // run yet; that wakeup starts the chain itself, and posting another would start a second one.
    if (write_parked_) {
        write_parked_ = false;
        with_stream([this](auto& stream) {
            asio::post(stream.get_executor(), [this, self = keep_alive()]() {
                do_write();
            });
        });
    }
}

void websocket_core::transport::on_write(beast::error_code ec, std::size_t) {
    if (ec) {
        if (websocket_running() && owner_.status() == Status::CONNECTED && !is_expected_close_error(ec)) {
            if (!owner_.is_detached()) {
                owner_.on_error_(std::format("Failed to write {}", ec.message()));
            }
            owner_.close();
        }
        // The connection is going down, so end the chain without draining; a later send() starts a new one
        write_chain_.abandon();
        return;
    }
    do_write();
}

void websocket_core::transport::on_close(beast::error_code ec) {
    if (ec && websocket_running() && !is_expected_close_error(ec)) {
        if (!owner_.is_detached()) {
            owner_.on_error_(ec.message());
        }
    }

    LOG_INFO("Websocket {} closed", owner_.url_);
    owner_.status_.store(Status::DISCONNECTED, std::memory_order_release);
    if (!owner_.is_detached()) {
        owner_.on_diconnected_();
    }
}

bool websocket_core::close() {
    return io_->close(websocket::close_code::normal);
}

bool websocket_core::transport::close(websocket::close_code code) {
    Status expected = owner_.status_.load(std::memory_order_relaxed);
    do {
        if (expected >= Status::DISCONNECTING) {
            return false;
        }
    } while (!owner_.status_.compare_exchange_weak(expected, Status::DISCONNECTING,
                                                  std::memory_order_acq_rel, std::memory_order_relaxed));
    LOG_INFO("Closing {}", owner_.url_);
    with_stream([this, code, was = expected](auto& stream) {
        asio::post(stream.get_executor(), [this, &stream, code, was, self = keep_alive()]() {
            if (was == Status::CONNECTING) {
                beast::get_lowest_layer(stream).close();
                return;
            }
            stream.async_close(code, bind(&transport::on_close));
        });
    });
    return true;
}

void websocket_core::send(const char* buffer, std::size_t len, bool is_binary, bool suppress_log) {
    if (status_.load(std::memory_order_relaxed) > Status::CONNECTED) {
        LOG_WARN("WebSocket not connected, cannot send data.");
        return;
    }
    if (len > static_cast<std::size_t>((std::numeric_limits<std::uint32_t>::max)()) - 2u) {
        const std::string err = "WebSocket send payload exceeds the maximum queue record size";
        LOG_ERROR("{}", err);
        if (!is_detached()) {
            on_error_(std::string(err));
        }
        return;
    }
    auto& queue = io_->w_buffer_;
    auto l = static_cast<std::uint32_t>(len) + 2;
    auto index = queue.reserve(l);
    *queue[index] = static_cast<char>(is_binary);
    *queue[index + 1] = static_cast<char>(suppress_log);
    std::memcpy(queue[index + 2], buffer, len);
    queue.publish(index, l);

    // Coalesce wakeups: only the send that finds no write chain posts one, and the chain drains every
    // record queued behind it. write_chain_gate keeps it safe to hand the record to a running chain
    // that may end on its heels. See the protocol note on the class.
    if (io_->write_chain_.claim_after_publish()) {
        io_->with_stream([this](auto& stream) {
            asio::post(stream.get_executor(), [this, self = shared_from_this()]() {
                count_websocket_write_wakeup();
                io_->do_write();
            });
        });
    }
}

} // namespace slick::net::detail
