#include "session_pool.hpp"

#include <algorithm>
#include <bit>
#include <future>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/beast/version.hpp>
#include <slick/net/http_session.hpp>
#include <slick/net/logging.hpp>

namespace hyperliquid::detail {

namespace {

namespace asio = boost::asio;
using HttpSession = slick::net::HttpSession;
using clock = std::chrono::steady_clock;

constexpr const char* timed_out = "HTTP request timed out";    // HttpSession's own wording

uint64_t steady_now_ns() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now().time_since_epoch()).count());
}

// Splits `scheme://host[:port][/path]` into its origin and path. False when there is no scheme or
// host, or a query or fragment that cannot sit in front of a request path.
bool split_url(std::string_view url, std::string& origin, std::string& path) {
    const size_t scheme_end = url.find("://");
    if (scheme_end == std::string_view::npos || url.find_first_of("?#") != std::string_view::npos) {
        return false;
    }
    const size_t host_begin = scheme_end + 3;
    const size_t host_end = std::min(url.find('/', host_begin), url.size());
    if (host_end == host_begin) {
        return false;
    }
    origin.assign(url.substr(0, host_end));
    path.assign(url.substr(host_end));
    while (!path.empty() && path.back() == '/') {
        path.pop_back();
    }
    return true;
}

// The response for a request that got none.
Http::Response no_response(std::string why) {
    Http::Response response;
    response.transport_error = std::move(why);
    return response;
}

// HttpSession adds no User-Agent, and some proxies and edge rules refuse a request without one. Made
// per request, as async_request takes a copy anyway: a static would be built by the first request, so
// it would be destroyed before a static client that sends one last request from its destructor.
HttpSession::Headers json_headers() {
    return {{"Content-Type", "application/json"}, {"User-Agent", BOOST_BEAST_VERSION_STRING}};
}

// The transport's own thread. Response callbacks run here, and a call waits only on the calling
// thread, including one made from slick-net's callback thread. Nothing else runs here.
//
// Exit order: the first SessionPool starts it, just after that pool's first HttpSession. So it starts
// after slick-net's runtime and stops before it, and like it outlives the owning client, even a static
// one that sends from its destructor. Its io_context outlives both: slick-net may still deliver a
// callback after this thread has stopped, which is queued and dropped with the process.
class TransportRuntime {
public:
    static asio::io_context::executor_type executor() {
        static TransportRuntime runtime;
        return runtime.io_.get_executor();
    }

    ~TransportRuntime() {
        work_.reset();
        io_.stop();
        thread_.join();
    }

private:
    asio::io_context& io_ = *new asio::io_context(1);     // never destroyed, see above
    asio::executor_work_guard<asio::io_context::executor_type> work_{io_.get_executor()};
    std::thread thread_{[this] { io_.run(); }};
};

// The session's response, or nothing if none came by the deadline. HttpSession gives connecting and
// the exchange each the full timeout, so a slow TLS handshake then a slow response could take twice as
// long: the caller's thread holds the request to one deadline instead.
std::optional<Http::Response> request_by(HttpSession& session, clock::time_point deadline, std::string target,
                                         std::string body) {
    auto reply = std::make_shared<std::promise<Http::Response>>();
    auto future = reply->get_future();
    session.async_request("POST", std::move(target), std::move(body), json_headers(),
                          [reply](Http::Response response) { reply->set_value(std::move(response)); },
                          TransportRuntime::executor());
    if (future.wait_until(deadline) != std::future_status::ready) {
        return std::nullopt;
    }
    return future.get();
}

} // namespace

// Aligned so that threads on neighbouring slots do not share a line.
struct alignas(SessionPool::cache_line) SessionPool::Slot {
    std::shared_ptr<HttpSession> session;
    uint64_t last_used_ns = 0;      // when its last request returned
    bool open = false;              // the last request got a response, so the connection is likely up
    bool replace = false;           // closed at a deadline or idle too long: wants a new session
};

// Holds a claimed slot, and the pool with it, until destroyed. Or a session for one request only.
class SessionPool::Lease {
public:
    Lease() noexcept = default;
    Lease(std::shared_ptr<SessionPool> pool, uint32_t index) noexcept
        : pool_(std::move(pool)), index_(index) {}
    explicit Lease(std::shared_ptr<HttpSession> own) noexcept : own_(std::move(own)) {}
    Lease(Lease&& other) noexcept = default;
    Lease& operator=(Lease&&) = delete;
    ~Lease() {
        if (in_flight_ && *this) {     // a moved-from lease keeps the flag but holds nothing
            abandon();                  // left by an exception
        }
        if (pool_) {
            pool_->release(index_, open_);
        }
    }

    explicit operator bool() const noexcept { return pool_ || own_; }
    // The session's connection was left open by an earlier lease. Set only on release, so it holds
    // for the whole lease.
    bool reused() const noexcept { return pool_ && pool_->slots_[index_].open; }

    // The response, or a timeout when none came by the deadline. Closing the session then ends the
    // request still on it, so nothing more is sent or read for it.
    Http::Response post(clock::time_point deadline, std::string target, std::string body) {
        in_flight_ = true;
        open_ = false;
        auto reply = request_by(*session(), deadline, std::move(target), std::move(body));
        in_flight_ = false;
        if (!reply) {
            abandon();
            return no_response(timed_out);
        }
        open_ = reply->transport_error.empty();
        return std::move(*reply);
    }

private:
    const std::shared_ptr<HttpSession>& session() const noexcept {
        return own_ ? own_ : pool_->slots_[index_].session;
    }

    void abandon() noexcept {
        session()->close();
        if (pool_) {
            pool_->slots_[index_].replace = true;
        }
    }

    std::shared_ptr<SessionPool> pool_;
    uint32_t index_ = 0;
    std::shared_ptr<HttpSession> own_;
    bool open_ = false;
    bool in_flight_ = false;
};

SessionPool::SessionPool(std::string_view base_url, const ConnectionPolicy& policy)
    : idle_refresh_ns_(static_cast<uint64_t>(policy.idle_refresh_ms) * 1'000'000ull)
    , timeout_ms_(policy.request_timeout_ms)
{
    // Built now rather than on first use: the first session starts slick-net's I/O runtime, and
    // TransportRuntime follows. Both are function-local statics, so they then outlive the owning
    // client even when that client is a static itself. With no pooled sessions, a throwaway one
    // still lets HttpSession refuse the origin here, once, rather than on every request.
    std::shared_ptr<HttpSession> first;
    if (!split_url(base_url, origin_, prefix_)) {
        refused_ = "base URL must be scheme://host[:port][/path] with no query or fragment";
    }
    else {
        first = try_open(refused_);
    }
    if (!first) {
        refused_ = "cannot send requests to " + std::string(base_url) + ": " + refused_;
        return;
    }
    TransportRuntime::executor();

    const uint32_t wanted = std::min(policy.keep_alive_connections, max_connections);
    if (wanted == 0) {
        return;
    }
    slots_ = std::make_unique<Slot[]>(wanted);
    slots_[0].session = std::move(first);
    uint32_t opened = 1;
    for (; opened < wanted; ++opened) {
        std::string why;
        slots_[opened].session = try_open(why);
        if (!slots_[opened].session) {
            LOG_WARN("hyperliquid REST client pools {} of {} connections to {}: {}", opened, wanted, origin_, why);
            break;      // a smaller pool still works
        }
    }
    constexpr uint32_t mask_bits = std::numeric_limits<uint64_t>::digits;
    static_assert(max_connections <= mask_bits);
    all_mask_ = ~0ull >> (mask_bits - opened);
}

SessionPool::~SessionPool() = default;

std::shared_ptr<SessionPool> SessionPool::make(std::string_view base_url, const ConnectionPolicy& policy) {
    if (policy.request_timeout_ms == 0) {
        throw std::invalid_argument("hyperliquid ConnectionPolicy::request_timeout_ms must be positive");
    }
    return std::make_shared<SessionPool>(base_url, policy);
}

std::shared_ptr<HttpSession> SessionPool::try_open(std::string& refused) const {
    try {
        HttpSession::Options options;
        options.timeout = std::chrono::milliseconds(timeout_ms_);
        return std::make_shared<HttpSession>(origin_, std::move(options));
    }
    catch (const std::bad_alloc&) {
        throw;      // not a reason to refuse the origin for good
    }
    catch (const std::exception& e) {
        refused = e.what();
        return nullptr;
    }
}

SessionPool::Lease SessionPool::try_acquire(const std::shared_ptr<SessionPool>& pool) {
    SessionPool& p = *pool;
    uint64_t busy = p.busy_.load(std::memory_order_relaxed);
    for (;;) {
        const uint64_t idle = ~busy & p.all_mask_;
        if (idle == 0) {
            return {};
        }
        // Lowest first: slot 0 takes most of the traffic, so it is the likeliest to be warm.
        const uint64_t bit = idle & (~idle + 1);
        if (p.busy_.compare_exchange_weak(busy, busy | bit, std::memory_order_acquire,
                                          std::memory_order_relaxed)) {
            const auto index = static_cast<uint32_t>(std::countr_zero(bit));
            Lease claimed(pool, index);
            p.renew_if_stale(p.slots_[index]);
            return claimed;
        }
    }
}

SessionPool::Lease SessionPool::acquire(const std::shared_ptr<SessionPool>& pool, std::string& refused) {
    if (auto pooled = try_acquire(pool)) {
        return pooled;
    }
    // Keep-alive is off or every pooled session is busy: a session for this request only, so a
    // failure is reported exactly as on a pooled one.
    if (auto own = pool->try_open(refused)) {
        return Lease(std::move(own));
    }
    return {};
}

// Replaces a session closed at a deadline, or one whose connection sat idle past the refresh time: the
// server may have closed it without the session noticing, and a request sent on it would fail with
// nothing to say whether it got through. If a new session cannot be made, the old one stays for now.
void SessionPool::renew_if_stale(Slot& s) {
    if (s.open && idle_refresh_ns_ != 0 && steady_now_ns() - s.last_used_ns >= idle_refresh_ns_) {
        s.replace = true;       // set before opening, so it holds if that throws
    }
    if (!s.replace) {
        return;
    }
    std::string refused;
    if (auto fresh = try_open(refused)) {
        s.session = std::move(fresh);   // the old one closes its connection on destruction
        s.open = false;
        s.replace = false;
    }
    else {
        LOG_WARN("hyperliquid REST client kept an old connection to {}: {}", origin_, refused);
    }
}

void SessionPool::release(uint32_t index, bool open) noexcept {
    Slot& s = slots_[index];
    s.last_used_ns = steady_now_ns();
    s.open = open;
    busy_.fetch_and(~(1ull << index), std::memory_order_release);
}

Http::Response SessionPool::post(const std::shared_ptr<SessionPool>& pool, std::string_view path, std::string body,
                                 bool resend_safe) {
    if (!pool->refused_.empty()) {
        return no_response(pool->refused_);
    }
    const auto deadline = clock::now() + std::chrono::milliseconds(pool->timeout_ms_);
    std::string target = pool->prefix_;
    target.append(path);

    std::string refused;
    auto lease = acquire(pool, refused);
    if (!lease) {
        return no_response(std::move(refused));
    }
    if (resend_safe && lease.reused()) {
        auto response = lease.post(deadline, target, body);
        // The same session goes again: after a failure it connects anew. Not past the deadline, where
        // the request would be sent only to be cut off.
        if (response.transport_error.empty() || clock::now() >= deadline) {
            return response;
        }
        LOG_WARN("POST {}{} got no response: {}. Resending", pool->origin_, target, response.transport_error);
    }
    return lease.post(deadline, std::move(target), std::move(body));
}

} // namespace hyperliquid::detail
