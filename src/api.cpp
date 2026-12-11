#include <hyperliquid/api.hpp>

#include "session_pool.hpp"

#include <algorithm>

namespace hyperliquid {

namespace {

std::string without_trailing_slashes(std::string_view url) {
    while (!url.empty() && url.back() == '/') {
        url.remove_suffix(1);
    }
    return std::string(url);
}

} // namespace

Api::Api(std::string_view base_url)
    : base_url_(without_trailing_slashes(base_url))
    , pool_(detail::SessionPool::make(base_url_, connection_))
{
}

void Api::set_connection_policy(const ConnectionPolicy& policy) {
    pool_ = detail::SessionPool::make(base_url_, policy);
    connection_ = policy;
    connection_.keep_alive_connections =    // report the size in force
        std::min(policy.keep_alive_connections, detail::SessionPool::max_connections);
}

nlohmann::json Api::post(std::string_view endpoint, const nlohmann::json& payload) {
    // /info only reads, so it is safe to send twice.
    auto resp = detail::SessionPool::post(pool_, endpoint, payload.dump(), endpoint == "/info");

    if (!resp.transport_error.empty()) {
        throw HttpError(0, "HTTP request failed: " + resp.transport_error);
    }
    if (!resp.is_ok()) {
        throw HttpError(
            static_cast<int>(resp.result_code),
            "HTTP " + std::to_string(resp.result_code) +
            " " + resp.reason + ": " + resp.result_text);
    }

    try {
        return nlohmann::json::parse(resp.result_text);
    } catch (const nlohmann::json::parse_error& e) {
        throw std::runtime_error(std::string("JSON parse error: ") + e.what() +
                                  " body: " + resp.result_text);
    }
}

} // namespace hyperliquid
