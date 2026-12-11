#pragma once

#include <cstdint>

namespace hyperliquid {

// Keep-alive connection reuse for REST requests. A request takes an idle pooled connection, or goes
// out on a one-off connection when every pooled one is busy, so no request waits for a slot. Socket
// I/O and TLS run on slick-net's I/O thread, and response hand-off on one thread of this library's
// own, shared by all clients. The calling thread waits for the response, holds the deadline and parses the JSON.
struct ConnectionPolicy {
    // Pooled connections per client, at most 64. 0 opens a new connection for every request.
    uint32_t keep_alive_connections = 8;
    // A connection idle this long is replaced before its next request. Keep it below the idle timeout
    // of the server and anything in between, or an order can go out on a closed connection and fail.
    // 0 never replaces one.
    uint32_t idle_refresh_ms = 60'000;
    // Deadline for one call, an /info resend included: connect, TLS handshake, send and the whole
    // response. Must be positive.
    uint32_t request_timeout_ms = 30'000;
};

namespace detail {
class SessionPool;
}

} // namespace hyperliquid
