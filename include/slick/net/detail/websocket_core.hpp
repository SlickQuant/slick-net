#pragma once

// Buffer-independent half of Websocket<BufferT>::Impl. It is compiled once, in the library, so that a new
// buffer type does not instantiate Boost.Beast's WebSocket stack again. Keep Beast and SSL includes out of here.

#include <boost/asio/buffer.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace slick::net::detail {

class websocket_core : public std::enable_shared_from_this<websocket_core> {
public:
    // Same values as Websocket<BufferT>::Status
    enum class Status : std::uint8_t {
        CONNECTING,
        CONNECTED,
        DISCONNECTING,
        DISCONNECTED,
    };

    // shared_backend: the read buffer's backend outlives this session and is reused by the next one
    websocket_core(std::string url,
                   std::function<void()> on_connected,
                   std::function<void()> on_disconnected,
                   std::function<void(const char*, std::size_t)> on_data,
                   std::function<void(std::string &&err)> on_error,
                   std::size_t write_buffer_size,
                   bool shared_backend);
    virtual ~websocket_core();

    websocket_core(const websocket_core&) = delete;
    websocket_core& operator=(const websocket_core&) = delete;

    void open();
    bool close();
    void send(const char* buffer, std::size_t len, bool is_binary, bool suppress_log);

    Status status() const noexcept {
        return status_.load(std::memory_order_relaxed);
    }

    void detach() noexcept {
        detached_.store(true, std::memory_order_release);
    }

    bool is_detached() const noexcept {
        return detached_.load(std::memory_order_relaxed);
    }

    bool session_started() const noexcept {
        return session_started_.load(std::memory_order_acquire);
    }

    bool open_cancelled() const noexcept {
        return open_cancelled_.load(std::memory_order_acquire);
    }

    void cancel_open() noexcept {
        open_cancelled_.store(true, std::memory_order_release);
    }

    void mark_pending_open() noexcept {
        status_.store(Status::CONNECTING, std::memory_order_release);
    }

    // Register a continuation to run once this session can no longer touch the shared backend (its read
    // loop has terminated). Without a shared backend there is no ordering constraint between sessions,
    // so cb() runs immediately.
    void set_on_buffer_released(std::function<void()> cb);

protected:
    // The read buffer, used on the service thread only
    virtual std::size_t read_room() const = 0;                      // max_size() - size()
    virtual boost::asio::mutable_buffer prepare(std::size_t n) = 0; // throws std::length_error
    virtual void commit(std::size_t n) = 0;
    virtual void deliver(std::size_t n) = 0;                        // pass the n byte message to on_data_
    virtual void clear_read_buffer() = 0;

    std::function<void(const char*, std::size_t)> on_data_;

private:
    struct transport;  // Beast streams, write queue and I/O; defined in websocket_session.cpp

    // CONNECTING to DISCONNECTED; any other status stays
    void end_connecting() noexcept;

    // Mark the shared backend free for the next session. No-op without a shared backend.
    void release_buffer() noexcept;

    enum class ReleaseState : std::uint8_t { kActive, kCallbackSet, kReleased };

    std::string url_;
    std::function<void()> on_connected_;
    std::function<void()> on_diconnected_;
    std::function<void(std::string &&err)> on_error_;
    std::atomic<Status> status_{ Status::DISCONNECTED };
    std::atomic_bool detached_{false};
    std::atomic<ReleaseState> release_state_{ ReleaseState::kActive };
    std::function<void()> on_buffer_released_;
    std::atomic_bool session_started_{false};
    std::atomic_bool open_cancelled_{false};
    const bool shared_backend_;
    std::unique_ptr<transport> io_;
};

} // namespace slick::net::detail
