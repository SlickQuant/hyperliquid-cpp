// Process-level checks of the REST transport at exit, one per run.
//
// No argument: another HttpSession starts slick-net first, and a request is still in flight when
// main() returns, so slick-net delivers its callback after the transport's own thread has stopped.
// The process must exit cleanly; a crash fails the test.
//
// "static-destructor": a static object that made its pool before any request sends one from its
// destructor, and must get the reply.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>

#include <slick/net/http_session.hpp>
#include "http_test_server.hpp"
#include "session_pool.hpp"

namespace {

using namespace std::chrono_literals;
using hyperliquid::detail::SessionPool;
using hyperliquid::tests::http_test_server;

bool post_ok(const std::shared_ptr<SessionPool>& pool) {
    return SessionPool::post(pool, "/exchange", "{}", false).is_ok();
}

// Like a trading client held by a static, cancelling its orders at exit.
struct PostAtExit {
    http_test_server server;
    std::shared_ptr<SessionPool> pool =
        SessionPool::make(server.base_url(), {.keep_alive_connections = 1, .request_timeout_ms = 3000});

    ~PostAtExit() {
        const auto response = SessionPool::post(pool, "/exchange", "{}", false);
        if (!response.is_ok()) {
            std::fprintf(stderr, "post from a static destructor failed: %s\n", response.transport_error.c_str());
            std::_Exit(3);      // main() has returned, so this is the only way left to fail
        }
    }
};

int post_from_static_destructor() {
    static PostAtExit at_exit;
    return post_ok(at_exit.pool) ? 0 : 2;
}

// Answers the first request at once and holds the rest. Built after slick-net's runtime and before
// the transport's thread, it is torn down between the two: it then answers the held request, and
// slick-net hands that reply to a transport that has already stopped.
struct ReplyAtExit {
    std::atomic<bool> release{false};
    std::atomic<int> answered{0};
    http_test_server server{[this](const http_test_server::request&) {
        if (answered++ > 0) {
            while (!release.load()) {
                std::this_thread::sleep_for(1ms);
            }
        }
        return http_test_server::reply{};
    }};

    static ReplyAtExit& instance() {
        static ReplyAtExit value;
        return value;
    }

    ~ReplyAtExit() {
        release = true;
        std::this_thread::sleep_for(500ms);    // slick-net receives the reply and delivers it meanwhile
    }
};

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "static-destructor") {
        return post_from_static_destructor();
    }

    slick::net::HttpSession other("http://127.0.0.1:1");    // starts slick-net's runtime
    auto& exit_reply = ReplyAtExit::instance();
    auto pool = SessionPool::make(exit_reply.server.base_url(), {.keep_alive_connections = 1});

    // One full exchange first, so no code runs for the first time, making a static, while the process
    // exits: on MSVC that deadlocks on the CRT's exit lock.
    if (!post_ok(pool)) {
        return 2;
    }

    // Held by the server until exit. This thread would wait out the 30 s timeout; the process ends first.
    std::thread([pool] { SessionPool::post(pool, "/exchange", "{}", false); }).detach();
    while (exit_reply.server.requests().size() < 2) {
        std::this_thread::sleep_for(1ms);
    }
    return 0;
}
