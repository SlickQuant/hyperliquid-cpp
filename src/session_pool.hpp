#pragma once

// Internal: the REST transport. Every Api::post goes out through a SessionPool, a set of keep-alive
// slick-net HttpSessions to one origin, claimed lock-free.

#include <hyperliquid/connection.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <slick/net/http.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace slick::net {
class HttpSession;
}

namespace hyperliquid::detail {

using Http = slick::net::Http;

// Keep-alive sessions to the origin of one base URL. A request claims an idle session by setting its
// bit in one atomic mask (a CAS, no lock) and has it to itself until its lease releases it. When every
// session is busy the request goes out on a one-off session instead of waiting.
class SessionPool {
public:
    static constexpr uint32_t max_connections = 64;     // the busy mask is one 64-bit word
    static constexpr size_t cache_line = 64;            // for Slot's alignment, so public

    // Never throws for a bad URL: every request then fails with the reason.
    SessionPool(std::string_view base_url, const ConnectionPolicy& policy);
    ~SessionPool();
    SessionPool(const SessionPool&) = delete;
    SessionPool& operator=(const SessionPool&) = delete;

    // Throws std::invalid_argument on a zero request_timeout_ms.
    static std::shared_ptr<SessionPool> make(std::string_view base_url, const ConnectionPolicy& policy);

    // POSTs body as JSON to the base URL's path + path, within request_timeout_ms from the call. When
    // resend_safe, a request that got no response on a connection its last request left open is sent
    // once more on a new one if time remains: the server most likely closed it while idle. A failure
    // on a new connection would only repeat. Without resend_safe nothing is resent, as the request
    // may have reached the server.
    static Http::Response post(const std::shared_ptr<SessionPool>& pool, std::string_view path, std::string body,
                               bool resend_safe);

private:
    using clock = std::chrono::steady_clock;
    struct Slot;
    class Lease;

    static Lease acquire(const std::shared_ptr<SessionPool>& pool, std::string& refused);
    static Lease try_acquire(const std::shared_ptr<SessionPool>& pool);
    std::shared_ptr<slick::net::HttpSession> try_open(std::string& refused) const;
    void renew_if_stale(Slot& s);
    void release(uint32_t index, bool open) noexcept;

    std::string origin_;        // scheme://host[:port]
    std::string prefix_;        // the base URL's path, put in front of every request path
    std::string refused_;       // why no request can be sent, empty when they can
    uint64_t idle_refresh_ns_;
    uint32_t timeout_ms_;
    uint64_t all_mask_ = 0;     // one bit per pooled session
    std::unique_ptr<Slot[]> slots_;
    alignas(cache_line) std::atomic<uint64_t> busy_{0};    // CASed, so off the read-mostly line
};

} // namespace hyperliquid::detail
