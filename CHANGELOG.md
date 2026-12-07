# [v4.3.1] - 2026-12-07

Fixes `HttpSession` in GCC builds.

## Fixed
- Every `HttpSession` request crashed in a GCC build, whether `http://` or `https://`. `HttpSession` picked the stream with `tls ? co_await ... : co_await ...`, and GCC awaits both arms of that conditional ([PR 98691](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=98691)), so each request also ran on the null stream. GCC 15 Debug builds aborted on libstdc++'s null `unique_ptr` assertion. Optimized builds crashed. Clang and MSVC builds were unaffected.

# [v4.3.0] - 2026-12-06

Adds `HttpSession`, one keep-alive HTTP connection reused across requests, and response headers on `Http::Response`.

## Added
- `HttpSession` (`<slick/net/http_session.hpp>`): one persistent HTTP/1.1 connection to an origin, reused by every request made through it, one request at a time in call order. Three ways to call it: blocking `request()`, callback `async_request()`, coroutine `co_request()`. `close()` ends the session early. `Options` sets the timeout (30 s, for name lookup, connect, handshake and the exchange), the body limit (16 MiB) and two optional pacing hooks, `reserve_connection` and `reserve_request`, each returning the earliest time its step may start. A request is never replayed, not even when the peer had already closed what looked like an idle keep-alive connection. Thread-safe.
- `Http::Response::headers`: the response headers, in the order the server sent them, filled by `Http`, `HttpSession` and the `HttpStream` `onResponse` callback.
- `Http::Response::transport_error`: why a request produced no HTTP response, such as a timeout or a closed session. `HttpSession` fills it in and leaves `result_code` at 0.
- `HttpStream` takes an optional `onResponse(const Http::Response&)` as its last constructor argument. It runs once the response header has arrived, with the status code, reason and headers, before the body is read. For a status other than 200 it also carries the error body, capped at 64 KiB and read with a 30 s deadline of its own, since a stream has no read timeout. The session then reports the failure through `onError` instead of `onConnected`.

## Changed
- A Debug install of the static library goes to `debug/lib` and a Release install to `lib`, so a Debug and a Release install can share one prefix.
- Boost.Context is no longer a declared dependency. slick-net never used it, so `find_package(Boost ...)` asks for `beast` only. Boost.Asio's own CMake target can still pull it in where it is installed.

# [v4.2.0] - 2026-12-05

Builds are faster, and the public API is unchanged.

## Changed
- The WebSocket session is compiled once in the library instead of once per buffer type. This cuts library and custom-buffer compile times and roughly halves the Debug library size.
- `detail/websocket_impl.hpp`, also reached through `SLICK_NET_WEBSOCKET_HEADER_ONLY`, no longer pulls in `<slick/net/tls.hpp>` or Beast's WebSocket, HTTP or SSL headers, or declares the global `beast`, `asio`, `http`, `websocket`, `ssl` and `tcp` aliases. Add them yourself if your code relied on them.
- A message over the read buffer's `max_size()` still reports a `buffer overflow` error, and the connection now ends with a close handshake (code 1009) instead of being dropped.
- **Dependency bump**: `slick-stream-buffer-multiplexer` 2.2.1 is now required (was 2.2.0), which raises the floors to `slick-stream-buffer` 2.1.1 and `slick-queue` 2.5.0.
- Inherited from those releases: creating a named shared-memory segment works again on Windows x86, and a record queue or queue producer name that collides with a `slick::spsc_queue` segment now fails with a dedicated error.
- The examples build against `slick-logger` 2.4.1 (was 2.2.1).

## Fixed
- The 30 s connect timeout now applies to `wss://`, as it already did to `ws://`.
- `close()` during DNS resolution now ends the session before it connects to the server.
- An exception thrown by `onData` now reports through `onError` and closes the session (code 1011). Before, reading stopped while `status()` stayed `CONNECTED`, and a shared-buffer websocket could not reconnect.

# [v4.1.1] - 2026-10-14

Tracks the slick-stream-buffer-multiplexer v2.2.0 release. No code in this library changed, and no behaviour changes for existing `Websocket<>` backends.

## Changed
- **Dependency bump**: `slick-stream-buffer-multiplexer` 2.2.0 is now required (was 2.1.0), in the build's `find_package()` / `FetchContent` pin and in the installed config's `find_dependency()` call. Its own floors are unchanged: `slick-stream-buffer` 2.1.0 and `slick-queue` 2.3.0.
- Inherited from that release: the multiplexer can also take `slick::queue<uint8_t>` byte-queue producers (`add_queue_producer()` / `producer_queue`), merged into the same ordered stream as `stream_buffer` producers. Record and shared-memory formats are unchanged, and a producer registration that throws no longer leaves a half-registered producer behind.

# [v4.1.0] - 2026-10-10

Tracks the slick-stream-buffer-multiplexer v2.1.0 release. No code in this library changed; the behaviour change below arrives through the raised dependency floor.

## Changed
- **Dependency bump**: `slick-stream-buffer-multiplexer` 2.1.0 is now required (was 2.0.0), in the build's `find_package()` / `FetchContent` pin and in the installed config's `find_dependency()` call. It in turn requires `slick-stream-buffer` 2.1.0 and `slick-queue` 2.3.0.
- **Behaviour change (POSIX), inherited from those releases:** a shared-memory segment is no longer unlinked on destruction, not even by the instance that created it. This only concerns a `Websocket<>` whose backend is a *named* shared-memory `slick::stream_buffer` or `slick::stream_buffer_multiplexer`: its segments now stay in `/dev/shm` after exit and the next run attaches to them instead of starting fresh. Call `remove(name)` at startup to start clean, or at shutdown once no peer will attach again. Local-memory backends — the default `flat_buffer` and the unnamed buffers in the README and examples — and Windows are unaffected, and the shared-memory formats did not change.
- Each dependency floor is defined once in `CMakeLists.txt` (`SLICK_NET_STREAM_BUFFER_MULTIPLEXER_MIN_VERSION`, `SLICK_NET_DYNAMIC_BUFFER_MIN_VERSION`) and used by `find_package()`, the `FetchContent` tag and — through `cmake/slick-net-config.cmake.in` — the installed package's `find_dependency()`, so the build and the installed package can no longer require different versions.
- The examples build against `slick-logger` 2.2.1 (was 1.1.1).

## Tests
- `package_consumer` — the first test of the *installed* package. It installs the build tree to a scratch prefix inside the build directory, then configures, builds and runs the stand-alone project in `tests/package_consumer` against it with nothing but `find_package(slick-net)`: the config file, the exported `slick::net` target and its transitive dependencies, and a `Websocket<>` over each slick backend, with no network access. It also fails if the installed config asks for a different dependency floor than the build used. Runs as part of `ctest` with single- and multi-config generators, whether the slick dependencies were found or fetched; not registered when `ENABLE_ASAN` is on.

## Documentation
- README: the [Dependencies](README.md#dependencies) list names the slick libraries and their minimum versions, and a new [Run Tests](README.md#run-tests) section covers `ctest` and the `package_consumer` test.

# [v4.0.0] - 2026-09-19

## Security
- TLS certificate verification is now enforced for `https://` and `wss://`. `Http` and `HttpStream` used `verify_none` and `Websocket` never verified at all, leaving every TLS connection open to man-in-the-middle interception. Handshakes now verify the chain against the system trust roots and require the certificate to match the URL host name or IP address.

## Breaking
- **TLS verification** (above): connections to hosts with a private CA or a self-signed certificate now fail. Trust them explicitly with `tls_context().load_verify_file("corp-root-ca.pem")`.
- **Signal handlers are no longer installed.** `HttpStream` and `Websocket` installed process-wide `SIGINT`/`SIGTERM` handlers that called `shutdown()` — logging, stopping an `io_context` and joining a thread — from signal context, none of it async-signal-safe, never restored, and `HttpStream` swallowed the application's Ctrl-C. Record the signal in your own handler and call `shutdown()` from normal code (see README); services are still shut down at normal program exit.
- **`HttpStream` delivers a decoded body.** `onData` previously received raw transfer-coding framing; chunk sizes, extensions and trailers are now decoded by Beast's parser. Remove any de-chunking of your own.
- **`Http` callbacks no longer run on the I/O thread.** Callbacks of callback-based `async_*()` requests run on a dedicated callback thread (1 by default), so a slow callback cannot hold up another request's I/O. `set_callback_threads(0)` restores the old inline behaviour.
- **URL schemes are validated.** A scheme other than the pair a client supports (`http`/`https` for `Http` and `HttpStream`, `ws`/`wss` for `Websocket`) was silently treated as plaintext on port 443; it is now rejected with `std::invalid_argument`, as are a port outside 1-65535 and an unterminated `[`.
- **Dependency bumps**: `slick-stream-buffer-multiplexer` 2.0.0 and `slick-dynamic-buffer` 1.0.2 are now required.
- Removed `detail::websocket_ssl_context()` in favour of `tls_context()`.

## Added
- `slick::net::tls_context()` (`<slick/net/tls.hpp>`) — the TLS client context shared by all three clients, created lock-free on first use with `verify_peer` and the system trust roots (`SSL_CERT_FILE`/`SSL_CERT_DIR`, otherwise the Windows `ROOT` store or the OS CA bundle plus OpenSSL defaults). Use it to trust a private CA.
- `Http::set_callback_threads()` / `Http::callback_threads()`, and `async_*()` overloads taking a `boost::asio::any_io_executor` that post the callback to an executor of yours — a strand, a `thread_pool`, or an `io_context` you run.
- `HttpStream` constructor taking an executor, so a stream can run off the shared service entirely, plus `HttpStream::set_service_threads()` / `service_threads()` for the shared service (default 1).
- `Websocket<>::set_busy_poll(bool)` / `busy_poll()` — opt-in busy polling of the shared service thread, spinning a core to avoid kernel wake-up latency. Off by default, lock-free, switchable while running.
- `SLICK_NET_ENABLE_NATIVE_ARCH` CMake option to opt into `-march=native` for Release builds (off by default; the resulting binaries are not portable).
- `BUILD_SLICK_NET_BENCH` CMake option and `bench/write_chain_bench` — an A/B of the WebSocket send wakeup paths, with results and caveats in `bench/README.md`. Off by default.
- Hermetic test suites, all against local servers: `tls_tests` (runtime-generated certificates, all three clients), `signal_tests`, `websocket_service_tests`, `write_chain_gate_tests`, and loopback-server coverage in `http_tests` for concurrent synchronous requests, chunked and SSE streaming, cut-off bodies and idle streams.

## Changed
- `Websocket<>::send()` coalesces service-thread wakeups: the first send of a burst starts a write chain that drains the queue, so a burst of a thousand messages costs one wakeup instead of a thousand.
- Synchronous `Http` methods each run on an `io_context` taken from a lock-free pool of idle contexts, so concurrent callers share no state and never lock.
- URL parsing accepts `[scheme://]host[:port][/path][?query]` with name, IPv4 or bracketed IPv6 hosts, matches the scheme case-insensitively, defaults to `https`/`wss`, and drops `#fragment`.
- The `Host` header of `Http` and `HttpStream` requests carries the port only when it is not the connection's default (80, or 443 with TLS).
- `HttpStream` has no idle timeout — the 2-second read timeout that disconnected quiet streams is gone. `close()` cancels the pending connect, handshake or I/O immediately, `open()` is idempotent while `CONNECTING`/`CONNECTED`, and a stream runs one session at a time so two sessions' callbacks never interleave.
- SSE parsing is faster, and the parse buffer is cleared between responses.
- Request headers and bodies are moved rather than copied.
- TLS handshake failures report `TLS handshake failed (<verification reason>)`; SNI is not sent for IP-literal hosts (RFC 6066), which are verified against the certificate's iPAddress SANs.
- `slick-net` links `crypt32` on Windows, and `<slick/net/detail/websocket_impl.hpp>` no longer includes `<boost/asio/signal_set.hpp>` or `<csignal>`.

## Fixed
- Synchronous `Http` methods are now safe to call concurrently. They shared one `io_context` and called `restart()`/`run()` on it without serialization, so a call could return an empty response (`result_code` 0) or have its response written through a dangling reference after returning. A fast request also no longer waits for a concurrent slow one.
- `Websocket<>::shutdown()` is safe from a callback and from several threads at once. Callbacks run on the service thread, so a `shutdown()` from one self-joined — `join()` threw, left the thread object joinable, and the process terminated during static teardown — while concurrent calls from other threads raced to join the same `std::thread`. Ownership of the thread now moves through an atomic state machine: a call from the service thread only requests the stop, and exactly one caller joins.
- An idle `Websocket` service thread no longer spins a core. With no outstanding work `run()` returned immediately and the loop restarted it forever; an executor work guard now keeps it blocked until `shutdown()`.
- `HttpStream::open()` after `shutdown()` restarts the shared service instead of doing nothing.
- `Http::shutdown()` drops the callbacks of the requests it abandons even if a later request restarts the service, so a resumed request can never post into an executor whose context the caller has already destroyed.
- Log handlers can be installed, replaced or cleared from any thread while others are logging. The handler and its level getter are now one immutable pair swapped atomically, so a reader never sees a half-installed handler or a new handler paired with the old getter. `clear_log_handler()` does not wait for a handler already running, and a replaced handler is retained for the life of the process, so whatever it captures must outlive the last call that can reach it.
- HTTPS responses fill in `Response::reason`, which only plain HTTP responses carried.
- `HttpStream` reports a chunked or `Content-Length` body that ends early through `onError`.
- Release builds no longer lose `NDEBUG`. `CMakeLists.txt` replaced `CMAKE_CXX_FLAGS_RELEASE` wholesale, discarding CMake's `/DNDEBUG` — and because `slick::default_queue_traits` follows `NDEBUG`, an installed Release `slick-net` failed to link against a normal Release consumer.

# [v3.1.0] - 2026-07-07

## Added
- Source-location capture in `LOG_*` macros: file name and line number are now forwarded to the log handler when `SLICK_NET_ENABLE_SOURCE_LOCATION=1` (default ON). Controlled via the new CMake option `SLICK_NET_ENABLE_SOURCE_LOCATION`.
- `LogHandlerWithLocation` handler type — `void(LogLevel, uint32_t line, const char* file_name, bool is_static_file_name, const char* format_text, std::format_args)` — and `set_log_handler_with_location()` to register it.
- `file_name_from_path()` constexpr helper that extracts the basename from `__FILE__` at compile time; used as fallback when the compiler does not provide `__FILE_NAME__`.

## Changed
- `log_message_internal` signature extended with `uint32_t line`, `const char* file_name`, and `bool is_static_file_name` parameters; the existing `set_log_handler(LogHandler)` path continues to work unchanged (location parameters are silently discarded by the compatibility shim).
- Bumped slick-logger example dependency from v1.0.9 to v1.1.1 to match the new location-aware `log_to_sink_with_location` API.
- `BUILD_SLICK_NET_TESTS` and `BUILD_SLICK_NET_EXAMPLES` CMake options moved to after `project()` so `${PROJECT_IS_TOP_LEVEL}` is available when their defaults are evaluated.
- Bump min cmake version to 3.21 required by PROJECT_IS_TOP_LEVEL
- Refactor CMake configuration: streamline dependency checks and remove redundant fetch logic for slick-queue and slick-stream-buffer
- Refactor websocket service internals: move `ioc_`, `ctx_`, `run_`, `service_thread_`, and `init_service_thread_` from `extern` globals in `slick::net::detail` into anonymous-namespace locals in `websocket.cpp`; replace direct access with the accessor functions `websocket_ioc()`, `websocket_ssl_context()`, and `websocket_running()`, and the lifecycle functions `start_websocket_service()` / `stop_websocket_service()`. This hides internal state from the header and eliminates ODR-unsafe `extern` declarations.
- Signal handler now chains to the previously installed `SIGINT`/`SIGTERM` handler (re-raises with `SIG_DFL` for default handlers) instead of unconditionally overwriting it; previous handler pointers are reset to `SIG_DFL` in `stop_websocket_service()`.

# [v3.0.0] - 2026-06-16

## Added
- `Websocket<BufferT>` is now a class template parameterized on the read-buffer
  type. Default is `boost::beast::flat_buffer`, and the library explicitly
  instantiates the supported slick stream-buffer backends.
- New constructor overload accepting a `std::shared_ptr<BackendT>`:
  ```cpp
  Websocket<slick::dynamic_buffer<slick::stream_buffer>> ws(url, callbacks..., sb);
  Websocket<slick::dynamic_buffer<producer_buffer>>      ws(url, callbacks..., pb);
  ```
  This allows `slick::dynamic_buffer<stream_buffer>` and
  `slick::dynamic_buffer<stream_buffer_multiplexer::producer_buffer>` as read-buffer
  backends for lock-free zero-copy streaming while keeping application code on the
  public `<slick/net/websocket.hpp>` include.
- Shared-backend reconnect: for slick dynamic-buffer types the same backend is
  reused across `open()` cycles — records from all sessions accumulate in the ring.
  For `flat_buffer` each reconnect starts a fresh buffer.
- `slick_buffer_tests` — new test binary exercising the `stream_buffer` and
  `producer_buffer` paths end-to-end (construction, data round-trip, reconnect).
- Additional same-object reconnect tests covering deferred reconnect while
  disconnecting, rapid reconnect buffer handoff, and cancellation of a pending
  deferred open.
- Custom buffer types can opt into template definitions by defining
  `SLICK_NET_WEBSOCKET_HEADER_ONLY` before including `<slick/net/websocket.hpp>`.
- `websocket_with_custom_buffer_example` demonstrates the custom-buffer opt-in path.

## Changed
- **BREAKING:** `Websocket::reset_callbacks()` was replaced by `Websocket::detach()`.
- `Websocket::open()` now defers a same-object reconnect until the previous
  session's read loop releases the shared backend (shared-buffer path only;
  `flat_buffer` starts immediately).
- `Websocket::close()` can now cancel a pending deferred `open()` before the new
  session starts.
- `Websocket::send()` and `Websocket::send_binary_data()` now accept an optional
  `suppress_log` flag.
- GoogleTest discovery now runs in `PRE_TEST` mode to avoid slow first-launch
  failures during the build step.

## Fixed
- Rapid same-object reconnect no longer allows overlapping producers to touch the
  shared read buffer.
- Detached or superseded WebSocket sessions now suppress stale error and disconnect
  callbacks during teardown.
- Partial read data from an interrupted session is discarded before the next session
  starts reading on the shared buffer.
- Queued sends made while a connection is still handshaking no longer repost
  writes in a tight loop before the socket reaches `CONNECTED`.
- URL parsing now handles normal short `host:port` forms such as `abc:9000`
  instead of treating the colon as part of the host.

# [v2.1.0] - 2026-06-04

## Added
- **Same-object WebSocket reconnect**: `Websocket::open()` can now be called again on the same object after a disconnect, without creating a new instance. Each call to `open()` on a DISCONNECTED websocket creates a fresh internal session (new TCP stream, SSL context, read/write buffers) while reusing the original URL and callbacks.
  - Safe to call from within any callback (`onConnected`, `onDisconnected`, `onData`, `onError`) — the new connection is posted asynchronously and does not block the service thread.
  - If called while the previous session is still DISCONNECTING (rapid reconnect), the outgoing close completes in the background but its `onDisconnected` callback is suppressed, so only the new session's events reach the caller.

## Changed
- `Websocket` constructor defers `Impl` creation to `open()`. URL and callbacks are now stored on the outer `Websocket` object so they survive across reconnect cycles.
- `Websocket::Impl` constructor parameters changed from rvalue references to by-value to support passing copies of stored callbacks on each `open()`.
- All `Websocket` public methods (`close()`, `send()`, `send_binary_data()`, `status()`, `reset_callbacks()`) now guard against a null `impl_` (the state before the first `open()` call). `send()` before `open()` logs a warning and drops the message instead of crashing.
- Several tests that unnecessarily heap-allocated `Websocket` via `make_shared` simplified to stack-allocated instances.
- `LINK_STATICALLY` cmake option is now available on all platforms, not just MSVC.
  - Windows: sets `VCPKG_TARGET_TRIPLET` to `x64-windows-static`.
  - macOS: sets `VCPKG_TARGET_TRIPLET` to `arm64-osx-static` or `x64-osx-static` based on architecture.
  - Linux: no triplet change needed — `x64-linux` is already static by default.
- `OPENSSL_MSVC_STATIC_RT` is now only set on MSVC (was incorrectly set on all platforms when `LINK_STATICALLY` was on).
- Non-MSVC release builds skip `-march=native` when cross-compiling.

## Tests
- Added 9 same-object reconnect tests, each pairing an existing new-object test:
  - `Reconnect_AfterGracefulClose_Connects` — basic reconnect after clean close
  - `Reconnect_MultipleConsecutiveCycles_AllConnect` — 3 reconnect cycles with echo verification
  - `Reconnect_FromWithinDisconnectCallback_Connects` — reconnect from inside `onDisconnected`
  - `Reconnect_FromWithinErrorCallback_Connects` — reconnect from inside `onError`
  - `Reconnect_AfterDisconnectInDataCallback_Connects` — reconnect after `close()` called from `onData`
  - `Reconnect_AfterServerSideClose_Connects` — reconnect after `close()` called from `onConnected`
  - `Reconnect_SameObject_DataIntegrity_NoBleedBetweenSessions` — no stale data across sessions
  - `Reconnect_SameObject_RapidSuccessiveCycles_ServiceThreadRemainsFunctional` — 5 rapid close/open cycles, write pipeline verified on final session
  - `Reconnect_SameObject_CallbacksFireInCorrectOrder` — `connected → data → disconnected` ordering verified across 3 sessions

## Documentation
- `open()` declaration in `websocket.hpp` annotated with reconnect semantics, the DISCONNECTING suppression behavior, and callback-safety guarantee.
- README: new [Reconnect](#reconnect) section under the Websocket API with a code example and an ASCII diagram illustrating when `onDisconnected` fires versus is suppressed in the rapid-reconnect edge case.

# [v2.0.3] - 2026-05-07

## Added
- `Websocket::reset_callbacks()` — public API to silence all callbacks (sets each to a no-op), useful when the caller wants to tear down a `Websocket` without receiving further events.

## Fixed
- `Websocket` destructor now explicitly calls `reset_callbacks()` followed by `close()` instead of defaulting, preventing spurious callbacks from firing into already-destroyed caller state during object destruction.

# [v2.0.2] - 2026-05-04

## Added
- Added reason in Http::Response

## Fixed
- HTTP response body is now always returned in `result_text` regardless of status code. Previously, non-2xx responses (e.g. 400 Bad Request) set `result_text` to the HTTP reason phrase instead of the response body, discarding any JSON error payload sent by the server.

# [v2.0.1] - 2026-04-30

## Chaged
- Updated SSE endpoint in excamples and tests
- Added timeout handling in HTTP stream sessions

## Fixed
- WebSocket `co_spawn` completion handler now guards `on_error_()` with a `run_` check, suppressing spurious error callbacks after shutdown.
- Fixed use-after-free in WebSocket tests where `[&]` lambda captures referenced destroyed stack variables when async callbacks fired via IOCP after the test function returned. Affected tests (`ConnectToEchoServer`, `InvalidHostnameError`, `MultipleErrorCallbacks`, `ReconnectAfterError`, `PlainWebsocket_UrlParsing`) now use `shared_ptr` captures to extend captured variable lifetimes.
- normalize CRLF in SSE chunk parsing

## Tests
- Added 10 comprehensive `Reconnect_*` tests verifying correct behavior when reconnecting by creating a new `Websocket` instance during normal operation (service thread always running):
  - Graceful close → new-object reconnect
  - Three consecutive reconnect cycles with data verification
  - Reconnect initiated from within `on_disconnected_` callback (deadlock check)
  - Reconnect initiated from within `on_error_` callback
  - Reconnect after closing from within `on_data_` callback
  - Reconnect after simulated server-side close
  - Cross-session data integrity (no bleed via shared `io_context`/SSL context)
  - Rapid successive cycles (service thread stability)
  - Callback ordering across sessions (`connected` → `data` → `disconnected`)
  - Concurrent dual-instance connect (shared SSL context)

# [v2.0.0] - 2026-02-15

## Changed
- **BREAKING:** Switched `slick::net` from header-only to static-library
  - Normalized header files to .hpp
  - Separated HttpStream to its own header `http_stream.hpp`
  - Added compiled sources under `src/` (`http_stream.cpp`, `http.cpp`, `websocket.cpp`, `websocket_session.cpp`, `logging.cpp`)
  - Reduced downstream compile-time pressure by moving heavy Boost/OpenSSL implementation out of public headers
  - Websocket is nolonger derived from std::enabled_shared_from_this
- Added PIMPL-based slim public headers for `Websocket`
- Added runtime logging hook API in `include/slick/net/logging.hpp`
  - `set_log_handler(LogHandler)`
  - `clear_log_handler()`
- Added `logging_tests` for runtime logging hook dispatch behavior

# [v1.2.4] - 2026-02-08

## Fixed
- WebSocket error handling now properly ignores SSL stream_truncated errors
  - Added `ssl::error::stream_truncated` to the list of benign errors in read/write/close handlers
  - Prevents spurious error callbacks when SSL connections are closed without proper shutdown handshake
  - Improved code formatting for better readability of error condition checks
- WebSocket read handler now uses `memory_order_release` when setting DISCONNECTED state for proper memory synchronization

## Changed
- Removed INTERFACE precompiled headers to improve downstream project build times
  - Downstream projects are no longer forced to precompile Boost.Beast/Asio and OpenSSL headers
  - Projects can now opt-in to their own PCH strategy if desired
  - Library functionality remains unchanged

# [v1.2.3] - 2026-01-29

## Fixed
- WebSocket open now rejects DISCONNECTING state to avoid overlapping reconnect/close races.
- WebSocket handshake no longer mutates the stored host with an appended port, preventing host corruption on reconnect.
- WebSocket write errors are now surfaced while connected instead of being ignored.
- Async HTTP request accounting now decrements even when the coroutine fails, allowing the service thread to stop.

## Changed
- Updated slick-net-config.cmake.in file to remove cmake config warning.

# [v1.2.2] - 2026-01-13
- Upgraded to slick-queue v1.2.2
- Renamed repository from slick_net to slick-net (hyphenated naming follows recommended convention)
- Changed export name from slick_net, slick::slick_net to slick::net
- Refactored repository name in CMake configuration files
- Updated documentation and build references to use new repository name
- Added release GitHub Workflow
- Updated license copyright years
- Improved Websocket unittest

# [v1.2.1] - 2025-01-25

## New Features
- **vcpkg Package Manager Support**: Full integration with vcpkg for easy installation and dependency management
  - Created CMake config files for proper package discovery
  - Ready for submission to official vcpkg registry

## Improvements
- **WebSocket Message Queueing**: Enhanced `send()` method to properly queue messages sent immediately after `open()`
  - Messages are now queued during `CONNECTING` state and sent after connection is established
  - Ensures messages sent right after `open()` are not lost and are delivered in order
  - Updated status check to allow queueing during both `DISCONNECTED` and `CONNECTING` states

## Testing
- Added comprehensive WebSocket unit tests for send-after-open scenarios:
  - `SendImmediatelyAfterOpen_MessageQueuedAndSentAfterConnect` - Single message test
  - `SendImmediatelyAfterOpen_MultipleMessages` - Multiple messages queuing test
  - `SendImmediatelyAfterOpen_VerifyOrderPreserved` - Message ordering verification
  - `SendImmediatelyAfterOpen_LargeMessage` - Large message (5KB) queueing test

## Build System
- Added CMake installation rules for proper package export
- Created `slick_net-config.cmake.in` template for downstream projects
- Added version compatibility checking (SameMajorVersion policy)
- Improved CMake target exports with proper namespace (`slick::slick_net`)

## CI/CD
- Updated GitHub Actions CI to use GCC 14 on Linux for full C++20 coroutine support
- Removed GCC 13 compatibility workarounds for awaitable HTTP tests

# [v1.2.0] - 2025-01-18

## New Features
- **C++20 Coroutine Awaitable HTTP API**: Added modern async/await interface for all HTTP methods
  - `asio::awaitable<Response> async_get(url, headers)` - Awaitable GET request
  - `asio::awaitable<Response> async_post(url, data, headers)` - Awaitable POST request
  - `asio::awaitable<Response> async_put(url, data, headers)` - Awaitable PUT request
  - `asio::awaitable<Response> async_patch(url, data, headers)` - Awaitable PATCH request
  - `asio::awaitable<Response> async_del(url, data, headers)` - Awaitable DELETE request
  - Clean async/await syntax using `co_await` for sequential or parallel HTTP operations
  - Uses caller's executor context (no service thread management required)
  - Supports both HTTP and HTTPS protocols
  - **Note**: GCC 13 has a known compiler bug with coroutine lambdas. Awaitable tests are disabled on GCC 13. Use GCC 14+ or Clang for full awaitable support.

# [v1.1.2] - 2025-11-13
- Remove unnecessary slick_logger from slick_net link dependencies
- Update CMakeLists to link slick_logger with example executables

# [v1.1.1] - 2025-10-22
- Fix slick_queue header include
- Fix GitHub CI builds
- Change Version to 3 digits

# [v1.1.0.1] - 2025-10-21

- Update slick_queue to v1.1.0.2
- Change namespace from slick_net to slick::net
- Change include folder structure from include/slick_net to include/slick/net

# [v1.1.0.0] - 2025-10-19

- Added plain WebSocket (ws://) and plain Http (http://) protocol support
- Added Comprehensive test coverage for plain HTTP (non-SSL) client

## [v1.0.0] - 2025-10-11

- Initial release of slick_net
- HTTP/HTTPS client with full SSL/TLS support
  - Synchronous methods: GET, POST, PUT, PATCH, DELETE
  - Asynchronous methods with callback-based API
  - Custom header support
- WebSocket/WebSocket Secure (WSS) client
  - Built on Boost.Beast and Boost.Asio coroutines
  - Full SSL/TLS support for wss:// connections
  - Non-SSL support for ws:// connections
  - Event-driven callback API (onConnected, onDisconnected, onData, onError)
  - Binary and text message support
  - Thread-safe concurrent operations
- HTTP Streaming support (HttpStream)
  - Server-Sent Events (SSE) support
  - Chunked response streaming
  - Custom header support
- Comprehensive test suite using Google Test
  - HTTP client tests (sync and async)
  - WebSocket client tests (connection lifecycle, messaging, error handling)
  - HTTP streaming tests
- Example applications
  - websocket_client_example
  - http_client_example
  - http_stream_client_example
