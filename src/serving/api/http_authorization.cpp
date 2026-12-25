#include "src/serving/api/http_authorization.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <string_view>
#include <utility>

namespace gufo::server {
namespace {

std::string ToLower(std::string_view s) {
  std::string out(s);
  for (auto& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

Authorization Refuse(std::shared_ptr<const ApiKey> key, int status,
                     std::string message, const char* type, const char* code) {
  return {.key = std::move(key),
          .status = status,
          .message = std::move(message),
          .type = type,
          .code = code};
}

/// The credential of a single `Authorization: Bearer` header, or nullopt for
/// none, several, or another scheme.
std::optional<std::string_view> BearerCredential(std::string_view credential,
                                                 std::size_t count) {
  if (count != 1)
    return std::nullopt;
  const auto space = credential.find(' ');
  if (space == std::string_view::npos ||
      ToLower(credential.substr(0, space)) != "bearer") {
    return std::nullopt;
  }
  credential.remove_prefix(space + 1);
  while (credential.starts_with(' ')) {
    credential.remove_prefix(1);
  }
  return credential;
}

/// Routes a monitoring key may read: health, readiness, models, props, slots
/// and metrics. None of them submits work or returns generated content.
bool IsMonitoringRoute(const AuthorizationRequest& request) {
  if (request.method != "GET")
    return false;
  static constexpr std::array<std::string_view, 13> kPaths = {
      "/health",   "/v1/health", "/healthz",   "/ready", "/v1/ready",
      "/readyz",   "/models",    "/v1/models", "/props", "/slots",
      "/v1/slots", "/metrics",   "/v1/metrics"};
  return std::ranges::find(kPaths, request.path) != kPaths.end();
}

/// The route that returns request content. Only an admin key may read it;
/// the route checks that too, so a server without keys never serves it.
bool IsAdminRoute(const AuthorizationRequest& request) {
  return request.method == "GET" && request.path == "/v1/admin/sessions";
}

}  // namespace

std::shared_ptr<const ApiKey> MatchBearer(const ApiKeyAuthority& keys,
                                          std::string_view authorization,
                                          std::size_t count) {
  auto table = keys.table();
  if (table == nullptr)
    return nullptr;
  const auto credential = BearerCredential(authorization, count);
  const ApiKey* key = credential ? table->match(*credential) : nullptr;
  if (key == nullptr)
    return nullptr;
  // The key keeps the table alive while it is held.
  return {std::move(table), key};
}

Authorization AuthorizeRequest(
    const ApiKeyAuthority& keys, const AuthorizationRequest& request,
    const std::function<std::string()>& route_model) {
  if (keys.table() == nullptr)
    return {};
  auto key = MatchBearer(keys, request.authorization, request.authorizations);
  if (key == nullptr) {
    return Refuse(nullptr, 401, "missing or invalid API key",
                  "authentication_error", "invalid_api_key");
  }
  if (key->access == ApiKeyAccess::kMonitor && !IsMonitoringRoute(request)) {
    return Refuse(std::move(key), 403,
                  "this API key may only read health, models, props, slots "
                  "and metrics",
                  "permission_error", "permission_denied");
  }
  if (key->access == ApiKeyAccess::kAdmin && !IsMonitoringRoute(request) &&
      !IsAdminRoute(request)) {
    return Refuse(std::move(key), 403,
                  "this API key may only read health, models, props, slots, "
                  "metrics and admin sessions",
                  "permission_error", "permission_denied");
  }
  if (!key->models.empty() && !IsMonitoringRoute(request)) {
    // Every other route reaches a model, WebSocket upgrades included. Each
    // service serves one model, so check the model of the service the route
    // dispatches to.
    const std::string model = route_model();
    if (!model.empty() && !key->allows_model(model)) {
      return Refuse(std::move(key), 403,
                    "this API key may not use model '" + model + "'",
                    "permission_error", "model_not_allowed");
    }
  }
  return {.key = std::move(key)};
}

}  // namespace gufo::server
