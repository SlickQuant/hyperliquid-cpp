#pragma once

#include <hyperliquid/connection.hpp>

#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace hyperliquid {

// Base HTTP client. Sends JSON POST requests to a Hyperliquid API endpoint over
// keep-alive connections (see ConnectionPolicy). Copies share the connections.
class Api {
public:
    // A base URL that cannot be used (no host, a query, an unknown scheme) does not
    // throw here: every post() then throws Api::HttpError with status 0.
    explicit Api(std::string_view base_url);
    virtual ~Api() = default;

    // POST `endpoint` (e.g. "/info" or "/exchange") with `payload` as JSON body.
    // Throws Api::HttpError on HTTP 4xx/5xx, or with status 0 when no response came
    // (network failure or ConnectionPolicy::request_timeout_ms passed).
    // Throws std::runtime_error on a malformed JSON response.
    // An /info request that got no response on a reused connection is sent once
    // more if time remains. Nothing else is resent: an /exchange action may have
    // reached Hyperliquid.
    virtual nlohmann::json post(std::string_view endpoint, const nlohmann::json& payload);

    const ConnectionPolicy& connections() const noexcept { return connection_; }
    // Replaces the connections. Throws std::invalid_argument on a zero
    // request_timeout_ms, leaving this client unchanged. Not thread-safe: do not
    // call it while post() may run.
    void set_connection_policy(const ConnectionPolicy& policy);

    struct HttpError : std::runtime_error {
        int status_code;
        HttpError(int code, const std::string& msg)
            : std::runtime_error(msg), status_code(code) {}
    };

protected:
    std::string base_url_;

private:
    ConnectionPolicy connection_;
    std::shared_ptr<detail::SessionPool> pool_;
};

} // namespace hyperliquid
