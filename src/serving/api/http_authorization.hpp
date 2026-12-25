#ifndef GUFO_SERVER_HTTP_AUTHORIZATION_HPP_
#define GUFO_SERVER_HTTP_AUTHORIZATION_HPP_

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "src/serving/api/api_keys.hpp"

namespace gufo::server {

/// What the credentials of one request allow.
struct Authorization {
  /// The key that matched; null when none did or authentication is off.
  std::shared_ptr<const ApiKey> key;
  /// Nonzero when the request is refused, with its error body's fields.
  int status{0};
  std::string message;
  std::string type;
  std::string code;
};

/// The request line and credentials `AuthorizeRequest` reads.
struct AuthorizationRequest {
  std::string_view method;
  std::string_view path;
  /// The first Authorization header, and how many the request has.
  std::string_view authorization;
  std::size_t authorizations{0};
};

/// Authenticates a request against `keys` and applies the matching key's
/// access and model limits. `route_model` names the served model the
/// request's route dispatches to, or "" for none; a model a client puts in
/// its query cannot steer it. With authentication off every request passes.
Authorization AuthorizeRequest(const ApiKeyAuthority& keys,
                               const AuthorizationRequest& request,
                               const std::function<std::string()>& route_model);

/// The key of a single `Authorization: Bearer` credential among `count`
/// headers, or null for none, several, another scheme or no match.
std::shared_ptr<const ApiKey> MatchBearer(const ApiKeyAuthority& keys,
                                          std::string_view authorization,
                                          std::size_t count);

}  // namespace gufo::server

#endif  // GUFO_SERVER_HTTP_AUTHORIZATION_HPP_
