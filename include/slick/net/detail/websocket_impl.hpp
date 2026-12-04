#pragma once

// Websocket<BufferT> member definitions. Only what depends on BufferT lives here; the session itself is
// detail::websocket_core, compiled into the library. Include Beast's WebSocket headers there, not here.

#include <slick/net/websocket.hpp>
#include <slick/net/logging.hpp>
#include <slick/net/detail/url.hpp>
#include <slick/net/detail/websocket_core.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <boost/asio/io_context.hpp>

#include <string>
#include <string_view>
#include <utility>

namespace slick::net::detail {

boost::asio::io_context& websocket_ioc() noexcept;
bool websocket_running() noexcept;
void start_websocket_service();
void stop_websocket_service();
void set_websocket_busy_poll(bool enable) noexcept;
bool websocket_busy_poll() noexcept;
// Turns of the service thread's loop: one per poll() while busy polling, one per stop() otherwise
std::uint64_t websocket_service_loop_iterations() noexcept;
// Wakeups send() has posted to start a write chain, counted on the service thread as each one runs.
// A send() that finds a chain already scheduled posts none.
void count_websocket_write_wakeup() noexcept;
std::uint64_t websocket_write_wakeups() noexcept;

struct websocket_url_parts {
    std::string host;
    std::string path;
    uint_fast16_t port;
    bool use_ssl;
};

inline websocket_url_parts parse_websocket_url(const std::string& url) {
    auto parts = parse_url_parts(url, "ws", "wss");
    return {std::move(parts.host), std::move(parts.target), parts.port, parts.use_ssl};
}

} // namespace slick::net::detail

namespace slick::net {

// Structural concept: detects slick::dynamic_buffer<T> by the presence of
// buffer_ptr()/buffer() accessors. No slick headers required in the library.
template<typename T>
concept is_shared_buffer = requires(T& b) { b.buffer_ptr(); b.buffer(); };

template<typename BufferT>
struct Websocket<BufferT>::Impl final : detail::websocket_core {
    using Status = typename Websocket<BufferT>::Status;
    using core_status = detail::websocket_core::Status;
    static_assert(static_cast<int>(Status::CONNECTING) == static_cast<int>(core_status::CONNECTING) &&
                  static_cast<int>(Status::CONNECTED) == static_cast<int>(core_status::CONNECTED) &&
                  static_cast<int>(Status::DISCONNECTING) == static_cast<int>(core_status::DISCONNECTING) &&
                  static_cast<int>(Status::DISCONNECTED) == static_cast<int>(core_status::DISCONNECTED));

    Impl(std::string url,
         std::function<void()> onConnectedCallback,
         std::function<void()> onDisconnectedCallback,
         std::function<void(const char*, std::size_t)> onDataCallback,
         std::function<void(std::string &&err)> onErrorCallback,
         std::size_t write_buffer_size,
         std::shared_ptr<BufferT> r_buffer)
        : detail::websocket_core(std::move(url), std::move(onConnectedCallback), std::move(onDisconnectedCallback),
                                 std::move(onDataCallback), std::move(onErrorCallback), write_buffer_size,
                                 is_shared_buffer<BufferT>)
        , r_buffer_(std::move(r_buffer)) {
    }

    Status status() const noexcept {
        return static_cast<Status>(detail::websocket_core::status());
    }

private:
    std::size_t read_room() const override {
        return r_buffer_->max_size() - r_buffer_->size();
    }

    // The first buffer is enough: a shorter one only means another read
    boost::asio::mutable_buffer prepare(std::size_t n) override {
        auto buffers = r_buffer_->prepare(n);
        return boost::asio::mutable_buffer(*boost::asio::buffer_sequence_begin(buffers));
    }

    void commit(std::size_t n) override {
        r_buffer_->commit(n);
    }

    void deliver(std::size_t n) override {
        LOG_TRACE("<-- {}", std::string_view(static_cast<const char*>(r_buffer_->data().data()), n));
        if constexpr (is_shared_buffer<BufferT>) {
            // slick: consume() publishes a record and returns {data, length}
            auto record = r_buffer_->consume(n);
            this->on_data_((const char*)record.data, record.length);
        } else {
            // flat_buffer: read data before consume() discards it
            this->on_data_(static_cast<const char*>(r_buffer_->data().data()), n);
            r_buffer_->consume(n);
        }
    }

    void clear_read_buffer() override {
        if constexpr (requires(BufferT& b) { b.clear(); }) {
            r_buffer_->clear();
        } else {
            r_buffer_->consume(r_buffer_->size());
        }
    }

    std::shared_ptr<BufferT> r_buffer_;
};

// ─── Websocket<BufferT> outer class method bodies ────────────────────────────

template<typename BufferT>
Websocket<BufferT>::Websocket(
    std::string url,
    std::function<void()> &&onConnectedCallback,
    std::function<void()> &&onDiconnectedCallback,
    std::function<void(const char*, std::size_t)> &&onDataCallback,
    std::function<void(std::string &&err)> &&onErrorCallback,
    uint32_t write_buffer_size)
requires std::default_initializable<BufferT>
    : url_(std::move(url))
    , on_connected_(std::move(onConnectedCallback))
    , on_diconnected_(std::move(onDiconnectedCallback))
    , on_data_(std::move(onDataCallback))
    , on_error_(std::move(onErrorCallback))
    , write_buffer_size_(write_buffer_size)
    , r_buffer_(std::make_shared<BufferT>())
    {}

template<typename BufferT>
template<typename BackendT>
    requires std::constructible_from<BufferT, std::shared_ptr<BackendT>>
Websocket<BufferT>::Websocket(
    std::string url,
    std::function<void()> &&onConnectedCallback,
    std::function<void()> &&onDiconnectedCallback,
    std::function<void(const char*, std::size_t)> &&onDataCallback,
    std::function<void(std::string &&err)> &&onErrorCallback,
    std::shared_ptr<BackendT> r_backend,
    uint32_t write_buffer_size)
    : url_(std::move(url))
    , on_connected_(std::move(onConnectedCallback))
    , on_diconnected_(std::move(onDiconnectedCallback))
    , on_data_(std::move(onDataCallback))
    , on_error_(std::move(onErrorCallback))
    , write_buffer_size_(write_buffer_size)
    , r_buffer_(std::make_shared<BufferT>(std::move(r_backend)))
    {}

template<typename BufferT>
Websocket<BufferT>::~Websocket() {
    if (impl_) {
        impl_->detach();
        impl_->cancel_open();
        if (impl_->session_started()) {
            impl_->close();
        }
    }
}

template<typename BufferT>
inline void Websocket<BufferT>::open() {
    if (impl_) {
        if (!impl_->session_started()) {
            if (!impl_->open_cancelled()) {
                LOG_INFO("WebSocket {} is connecting", url_);
                return;
            }
        }
        else if (impl_->status() == Status::CONNECTED) {
            LOG_INFO("WebSocket {} already connected", url_);
            return;
        }
        else if (impl_->status() == Status::CONNECTING) {
            LOG_INFO("WebSocket {} is connecting", url_);
            return;
        }
        auto old = std::move(impl_);
        old->detach();
        if (old->session_started()) {
            old->close();
        }
        if constexpr (is_shared_buffer<BufferT>) {
            // Shared backend: the new session reuses the same buffer; it must wait
            // until the old session's read loop releases it.
            impl_ = std::make_shared<Impl>(url_, on_connected_, on_diconnected_, on_data_,
                                           on_error_, write_buffer_size_, r_buffer_);
            impl_->mark_pending_open();
            old->set_on_buffer_released([new_impl = impl_]() { new_impl->open(); });
        } else {
            // Non-shared (flat_buffer): each session gets a fresh buffer immediately.
            impl_ = std::make_shared<Impl>(url_, on_connected_, on_diconnected_, on_data_,
                                           on_error_, write_buffer_size_, std::make_shared<BufferT>());
            impl_->open();
        }
        return;
    }
    impl_ = std::make_shared<Impl>(url_, on_connected_, on_diconnected_, on_data_,
                                   on_error_, write_buffer_size_, r_buffer_);
    impl_->open();
}

template<typename BufferT>
bool Websocket<BufferT>::close() {
    if (impl_) {
        if (!impl_->session_started()) {
            impl_->cancel_open();
            return true;
        }
        return impl_->close();
    }
    return true;
}

template<typename BufferT>
void Websocket<BufferT>::send(const char* buffer, std::size_t len, bool is_binary, bool suppress_log) {
    if (impl_) {
        impl_->send(buffer, len, is_binary, suppress_log);
    } else {
        LOG_WARN("WebSocket not initialized, cannot send data.");
    }
}

template<typename BufferT>
void Websocket<BufferT>::send_binary_data(const char* buffer, std::size_t len, bool suppress_log) {
    if (impl_) {
        impl_->send(buffer, len, true, suppress_log);
    } else {
        LOG_WARN("WebSocket not initialized, cannot send binary data.");
    }
}

template<typename BufferT>
typename Websocket<BufferT>::Status Websocket<BufferT>::status() const noexcept {
    if (impl_) {
        return impl_->status();
    }
    return Status::DISCONNECTED;
}

template<typename BufferT>
bool Websocket<BufferT>::is_running() noexcept {
    return detail::websocket_running();
}

template<typename BufferT>
void Websocket<BufferT>::shutdown() {
    detail::stop_websocket_service();
}

template<typename BufferT>
void Websocket<BufferT>::set_busy_poll(bool enable) noexcept {
    detail::set_websocket_busy_poll(enable);
}

template<typename BufferT>
bool Websocket<BufferT>::busy_poll() noexcept {
    return detail::websocket_busy_poll();
}

template<typename BufferT>
void Websocket<BufferT>::detach() {
    if (impl_) {
        impl_->detach();
    }
}

} // namespace slick::net
