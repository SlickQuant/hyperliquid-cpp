// Offline tests of the keep-alive REST transport, against a loopback server that answers /info and
// /exchange like Hyperliquid.

#include <gtest/gtest.h>

#include <hyperliquid/api.hpp>
#include <hyperliquid/info.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <latch>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <slick/net/http_session.hpp>
#include <slick/net/tls.hpp>

#include "http_test_server.hpp"

namespace hyperliquid::tests {

namespace {

using namespace std::chrono_literals;
using json = nlohmann::json;
using reply = http_test_server::reply;

constexpr auto slow_delay = 400ms;
constexpr const char* mids_body = R"({"BTC":"60000.0","ETH":"2000.0"})";

// slick-net checks every peer against its shared TLS context, so it has to trust the loopback
// certificate before an HTTPS test connects.
void trust_loopback_certificate() {
    static const bool trusted = [] {
        slick::net::tls_context().add_certificate_authority(
            boost::asio::buffer(test_certificate::loopback().cert_pem));
        return true;
    }();
    (void)trusted;
}

// A loopback Hyperliquid. The switches change how later requests are answered.
struct FakeHyperliquid {
    // Close the connection after each reply without announcing it, as a server does to a keep-alive
    // connection it timed out.
    std::atomic<bool> drop{false};
    // Close the connection instead of replying.
    std::atomic<bool> hang_up{false};
    std::atomic<int> reply_delay_ms{0};
    std::atomic<unsigned> status{200};

    http_test_server server;

    explicit FakeHyperliquid(http_test_server::scheme served = http_test_server::scheme::http)
        : server([this](const http_test_server::request& req) { return answer(req); }, served) {
        if (served == http_test_server::scheme::https) {
            trust_loopback_certificate();
        }
    }

    std::string base_url() const { return server.base_url(); }

    size_t requests_to(std::string_view target) const {
        const auto seen = server.requests();
        return static_cast<size_t>(std::count_if(seen.begin(), seen.end(),
            [&](const http_test_server::request& r) { return r.target == target; }));
    }

private:
    reply answer(const http_test_server::request& req) const {
        reply r;
        r.status = status.load();
        r.drop_after = drop.load();
        r.hang_up = hang_up.load();
        r.delay = std::chrono::milliseconds(reply_delay_ms.load());
        r.body = req.target.ends_with("/info") ? mids_body : R"({"status":"ok"})";
        return r;
    }
};

json order_action() {
    return {{"action", {{"type", "order"}}}, {"nonce", 1}};
}

json all_mids() {
    return {{"type", "allMids"}};
}

// The status of the HttpError a call throws, or -1 if it does not throw one.
template <typename Call>
int error_status(Call&& call, std::string* message = nullptr) {
    try {
        call();
    } catch (const Api::HttpError& e) {
        if (message) {
            *message = e.what();
        }
        return e.status_code;
    }
    return -1;
}

} // namespace

TEST(RestSession, SequentialRequestsShareOneConnection) {
    FakeHyperliquid hl;
    Info info(hl.base_url(), /*skip_ws=*/true);

    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(info.all_mids().at("BTC"), "60000.0");
    }
    EXPECT_EQ(hl.server.connections(), 1u);
    EXPECT_EQ(hl.requests_to("/info"), 3u);
    EXPECT_EQ(hl.server.requests().back().body, all_mids().dump());
}

TEST(RestSession, BaseUrlPathPrefixReachesTheServer) {
    FakeHyperliquid hl;
    for (const char* suffix : {"/proxy", "/proxy/"}) {
        SCOPED_TRACE(suffix);
        Api api(hl.base_url() + suffix);
        EXPECT_EQ(api.post("/exchange", order_action()).at("status"), "ok");
        EXPECT_EQ(hl.server.requests().back().target, "/proxy/exchange");
    }
}

TEST(RestSession, ZeroConnectionsOpensOnePerRequest) {
    FakeHyperliquid hl;
    Api api(hl.base_url());
    api.set_connection_policy({.keep_alive_connections = 0});

    for (int i = 0; i < 3; ++i) {
        api.post("/info", all_mids());
    }
    EXPECT_EQ(hl.server.connections(), 3u);
}

TEST(RestSession, PoolSizeIsClampedAndReportedAsInForce) {
    FakeHyperliquid hl;
    Api api(hl.base_url());
    api.set_connection_policy({.keep_alive_connections = 100});

    EXPECT_EQ(api.connections().keep_alive_connections, 64u);
    EXPECT_EQ(api.post("/info", all_mids()).at("BTC"), "60000.0");
}

TEST(RestSession, CopiesShareTheConnections) {
    FakeHyperliquid hl;
    Api api(hl.base_url());
    api.post("/info", all_mids());
    Api copy = api;
    copy.post("/info", all_mids());
    EXPECT_EQ(hl.server.connections(), 1u);
}

TEST(RestSession, HttpsConnectionIsReused) {
    FakeHyperliquid hl(http_test_server::scheme::https);
    Api api(hl.base_url());
    for (int i = 0; i < 2; ++i) {
        api.post("/exchange", order_action());
    }
    EXPECT_EQ(hl.server.connections(), 1u);
}

// Requests never queue behind a busy connection: the overflow goes out on one-off connections, in
// parallel with the pooled ones.
TEST(RestSession, BusyPoolSendsTheOverflowOnOneOffConnections) {
    FakeHyperliquid hl;
    Api api(hl.base_url());
    api.set_connection_policy({.keep_alive_connections = 2});
    hl.reply_delay_ms = static_cast<int>(slow_delay.count());

    constexpr int callers = 4;
    std::latch start(callers);
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    const auto begin = std::chrono::steady_clock::now();
    for (int i = 0; i < callers; ++i) {
        threads.emplace_back([&] {
            start.arrive_and_wait();
            try {
                api.post("/info", all_mids());
            } catch (const std::exception&) {
                ++failures;
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    const auto elapsed = std::chrono::steady_clock::now() - begin;

    EXPECT_EQ(failures.load(), 0);
    // Queued two deep behind the pooled connections, they would take two delays.
    EXPECT_LT(elapsed, 2 * slow_delay);
    EXPECT_EQ(hl.server.connections(), static_cast<uint32_t>(callers));

    // The pooled connections stayed open and are reused.
    hl.reply_delay_ms = 0;
    api.post("/info", all_mids());
    EXPECT_EQ(hl.server.connections(), static_cast<uint32_t>(callers));
}

// The server closes the connection after each reply. Past the refresh time the next order goes out
// on a new connection rather than the dead one, so it does not fail.
TEST(RestSession, IdleConnectionIsReplacedBeforeItsNextRequest) {
    FakeHyperliquid hl;
    hl.drop = true;
    Api api(hl.base_url());
    api.set_connection_policy({.keep_alive_connections = 1, .idle_refresh_ms = 100});

    api.post("/exchange", order_action());
    std::this_thread::sleep_for(250ms);
    EXPECT_EQ(api.post("/exchange", order_action()).at("status"), "ok");
    EXPECT_EQ(hl.server.connections(), 2u);
    EXPECT_EQ(hl.server.requests().size(), 2u);
}

// Without the refresh, an order sent on a connection the server already closed gets no response. It
// may have reached the server, so it must fail, naming the transport error, rather than go out twice.
TEST(RestSession, ExchangeWithNoResponseFailsAndIsNotResent) {
    FakeHyperliquid hl;
    hl.drop = true;
    Api api(hl.base_url());
    api.set_connection_policy({.keep_alive_connections = 1, .idle_refresh_ms = 0});

    api.post("/exchange", order_action());
    std::this_thread::sleep_for(100ms);     // let the close reach the client
    std::string message;
    EXPECT_EQ(error_status([&] { api.post("/exchange", order_action()); }, &message), 0);
    EXPECT_GT(message.size(), std::string_view("HTTP request failed: ").size()) << message;
    EXPECT_EQ(hl.server.connections(), 1u);
    EXPECT_EQ(hl.server.requests().size(), 1u);

    // The session reconnects for the next request.
    EXPECT_EQ(api.post("/exchange", order_action()).at("status"), "ok");
    EXPECT_EQ(hl.server.connections(), 2u);
}

// /info only reads, so a request lost on a connection the server closed while idle is resent at once.
TEST(RestSession, InfoWithNoResponseOnAReusedConnectionIsResent) {
    FakeHyperliquid hl;
    Info info(hl.base_url(), /*skip_ws=*/true);
    info.set_connection_policy({.keep_alive_connections = 1, .idle_refresh_ms = 0});

    hl.drop = true;
    info.all_mids();
    hl.drop = false;
    std::this_thread::sleep_for(100ms);     // let the close reach the client

    EXPECT_EQ(info.all_mids().at("ETH"), "2000.0");
    EXPECT_EQ(hl.server.connections(), 2u);
    EXPECT_EQ(hl.requests_to("/info"), 2u);
}

// A failure on a new connection says nothing about a stale one, and would only repeat: it is final.
// On a reused connection it is resent once, not again.
TEST(RestSession, InfoFailureIsResentOnlyOnceAndOnlyFromAReusedConnection) {
    FakeHyperliquid hl;
    Api api(hl.base_url());
    api.set_connection_policy({.keep_alive_connections = 1, .idle_refresh_ms = 0});

    hl.hang_up = true;
    EXPECT_EQ(error_status([&] { api.post("/info", all_mids()); }), 0);
    EXPECT_EQ(hl.server.requests().size(), 1u);

    hl.hang_up = false;
    api.post("/info", all_mids());
    hl.hang_up = true;
    EXPECT_EQ(error_status([&] { api.post("/info", all_mids()); }), 0);
    EXPECT_EQ(hl.server.requests().size(), 4u);
}

TEST(RestSession, RequestTimeoutApplies) {
    FakeHyperliquid hl;
    for (const uint32_t pooled : {1u, 0u}) {
        SCOPED_TRACE("pooled=" + std::to_string(pooled));
        Api api(hl.base_url());
        api.set_connection_policy({.keep_alive_connections = pooled, .request_timeout_ms = 200});
        api.post("/info", all_mids());      // a reused connection, so only the deadline stops a resend
        hl.reply_delay_ms = 3000;
        const auto sent = hl.requests_to("/info");

        std::string message;
        const auto begin = std::chrono::steady_clock::now();
        EXPECT_EQ(error_status([&] { api.post("/info", all_mids()); }, &message), 0);
        EXPECT_LT(std::chrono::steady_clock::now() - begin, 1000ms);
        EXPECT_NE(message.find("timed out"), std::string::npos) << message;
        // The timeout covers the whole call, so a request that used it up is not resent.
        EXPECT_EQ(hl.requests_to("/info") - sent, 1u);
        hl.reply_delay_ms = 0;
    }
}

// HttpSession times connecting and the exchange separately, each against the full timeout. A slow
// TLS handshake then a slow response, each within the timeout but not both, must still fail at the
// one deadline. The session closed there is replaced, so the next request succeeds.
TEST(RestSession, OneDeadlineCoversHandshakeAndResponse) {
    FakeHyperliquid hl(http_test_server::scheme::https);
    constexpr auto timeout = 500ms;
    constexpr auto step = 350ms;

    for (const uint32_t pooled : {1u, 0u}) {
        SCOPED_TRACE("pooled=" + std::to_string(pooled));
        Api api(hl.base_url());
        api.set_connection_policy(
            {.keep_alive_connections = pooled, .request_timeout_ms = static_cast<uint32_t>(timeout.count())});
        hl.server.set_handshake_delay(step);
        hl.reply_delay_ms = static_cast<int>(step.count());

        std::string message;
        const auto begin = std::chrono::steady_clock::now();
        EXPECT_EQ(error_status([&] { api.post("/exchange", order_action()); }, &message), 0);
        const auto elapsed = std::chrono::steady_clock::now() - begin;
        EXPECT_EQ(message, "HTTP request failed: HTTP request timed out");
        EXPECT_GE(elapsed, timeout - 50ms);
        EXPECT_LT(elapsed, 2 * step);

        hl.server.set_handshake_delay(0ms);
        hl.reply_delay_ms = 0;
        EXPECT_EQ(api.post("/exchange", order_action()).at("status"), "ok");
    }
}

// A call made on slick-net's callback thread, as from an HttpSession::async_request callback, gets its
// response at once: completions run on the transport's own thread.
TEST(RestSession, BlockingCallOnSlickNetCallbackThreadCompletes) {
    FakeHyperliquid hl;
    Info info(hl.base_url(), /*skip_ws=*/true);
    info.set_connection_policy({.request_timeout_ms = 3000});
    slick::net::HttpSession other(hl.base_url());

    std::promise<json> inner;
    auto mids = inner.get_future();
    const auto begin = std::chrono::steady_clock::now();
    other.async_request("POST", "/info", all_mids().dump(), {{"Content-Type", "application/json"}},
                        [&](slick::net::Http::Response) { inner.set_value(info.all_mids()); });

    EXPECT_EQ(mids.get().at("BTC"), "60000.0");
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 1000ms);
}

TEST(RestSession, RequestsNameAUserAgent) {
    FakeHyperliquid hl;
    Api api(hl.base_url());
    api.post("/info", all_mids());
    EXPECT_FALSE(hl.server.requests().back().user_agent.empty());
}

TEST(RestSession, NonJsonResponseThrowsAParseError) {
    http_test_server server{[](const http_test_server::request&) { return reply{.body = "not json"}; }};
    Api api(server.base_url());

    std::string message;
    try {
        api.post("/info", all_mids());
    } catch (const std::runtime_error& e) {
        EXPECT_EQ(dynamic_cast<const Api::HttpError*>(&e), nullptr);    // the status was fine
        message = e.what();
    }
    EXPECT_NE(message.find("JSON parse error"), std::string::npos) << message;
}

TEST(RestSession, HttpErrorCarriesStatusAndBody) {
    FakeHyperliquid hl;
    hl.status = 429;
    Api api(hl.base_url());

    std::string message;
    EXPECT_EQ(error_status([&] { api.post("/info", all_mids()); }, &message), 429);
    EXPECT_NE(message.find("60000.0"), std::string::npos) << message;
    EXPECT_EQ(hl.server.requests().size(), 1u);

    // An error status is still a response, so the connection stays.
    EXPECT_EQ(error_status([&] { api.post("/info", all_mids()); }), 429);
    EXPECT_EQ(hl.server.connections(), 1u);
}

TEST(RestSession, ZeroTimeoutIsRefusedAndLeavesTheClientAsItWas) {
    FakeHyperliquid hl;
    Api api(hl.base_url());
    api.set_connection_policy({.keep_alive_connections = 3});

    EXPECT_THROW(api.set_connection_policy({.request_timeout_ms = 0}), std::invalid_argument);
    EXPECT_EQ(api.connections().keep_alive_connections, 3u);
    EXPECT_EQ(api.connections().request_timeout_ms, ConnectionPolicy{}.request_timeout_ms);
    EXPECT_EQ(api.post("/exchange", order_action()).at("status"), "ok");
}

// An unusable base URL does not throw at construction: every request fails with the reason.
TEST(RestSession, UnusableBaseUrlFailsEveryRequestWithoutThrowing) {
    for (const char* url : {"http://127.0.0.1:1/?x=1", "ftp://127.0.0.1:1", "http://"}) {
        SCOPED_TRACE(url);
        std::unique_ptr<Api> api;
        ASSERT_NO_THROW(api = std::make_unique<Api>(url));
        for (int i = 0; i < 2; ++i) {
            std::string message;
            EXPECT_EQ(error_status([&] { api->post("/info", all_mids()); }, &message), 0);
            EXPECT_NE(message.find("cannot send requests to"), std::string::npos) << message;
        }
    }
}

} // namespace hyperliquid::tests
