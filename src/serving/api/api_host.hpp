#ifndef GUFO_SERVING_API_API_HOST_HPP_
#define GUFO_SERVING_API_API_HOST_HPP_

#include <gufo/api.h>

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "src/serving/api/api_keys.hpp"
#include "src/serving/text/text_generation_backend.hpp"

namespace gufo::server {

class VideoJobService;
class TtsService;
class AsrService;
class ImageService;

/// The models one server answers for; the ones it does not serve are null.
struct ServedModels {
  std::shared_ptr<TextGenerationBackend> backend{};
  std::shared_ptr<VideoJobService> video_jobs{};
  std::shared_ptr<TtsService> tts{};
  std::shared_ptr<AsrService> asr{};
  std::shared_ptr<ImageService> images{};
  /// What these four point to outlives the server.
  GufoApiModelRunner embeddings{};
  GufoApiModelRunner rerank{};
  GufoApiDecisionRunner decisions{};
  const GufoMediaService* media{};
};

/// The limits of a server that its models depend on.
struct ApiLimits {
  std::size_t max_request_body_bytes{0};
  std::size_t max_connections{0};
};

/// Who may use a server: the single `--api-key`, the named keys of an
/// `--api-key-file`, which are re-read when the file changes, or anyone when
/// both are empty.
struct ApiAccess {
  std::string api_key;
  std::filesystem::path api_key_file;
};

class CacheEvents;
struct TextHostContext;

/// The C++ side of the Rust routes (router/include/gufo/api.h): the served
/// models, their metrics, the log and the trace.
class ApiHost {
public:
  /// `on_device_lost` is called once, on the listener or a request thread,
  /// when a model reports a lost device. Health, readiness and generation
  /// answer 503 `device_lost` from then on; the hook decides how the process
  /// exits.
  /// Throws std::invalid_argument when `access` sets both a key and a key
  /// file, or when the key file does not load.
  ApiHost(ServedModels models, const ApiLimits& limits,
          std::function<void()> on_device_lost = {},
          const ApiAccess& access = {});
  ~ApiHost();

  ApiHost(const ApiHost&) = delete;
  ApiHost& operator=(const ApiHost&) = delete;
  ApiHost(ApiHost&&) = delete;
  ApiHost& operator=(ApiHost&&) = delete;

  /// The callbacks of the routes; valid while this lives.
  [[nodiscard]] GufoApiHost Table() const;

private:
  /// The ID of a model that can serve now, if any; like `device_lost`, without
  /// the models whose Rust service the routes ask. `lost` is what those say.
  std::optional<std::string> ready_model() const;
  bool device_lost(bool lost);
  /// The served model of the service the route of `path` dispatches to, or
  /// "" when that service is not configured. Text routes run on the served
  /// model their JSON body names (session classes), or on the first one.
  /// `service_model` is the model of the Rust service a route reaches, which
  /// the router names.
  [[nodiscard]] std::string route_model(std::string_view path,
                                        std::string_view body,
                                        std::string_view service_model) const;
  /// The admin view of queued, running and finished requests, as JSON.
  [[nodiscard]] std::string admin_sessions() const;

  ServedModels models_;
  std::function<void()> on_device_lost_;
  /// What the Rust text routes call; set with a text model.
  std::unique_ptr<TextHostContext> text_host_;
  /// Set with --cache-events.
  std::unique_ptr<CacheEvents> cache_events_;
  std::function<std::string()> metrics_;
  ApiKeyAuthority api_keys_;
  std::atomic<bool> device_lost_reported_{false};
};

}  // namespace gufo::server

#endif  // GUFO_SERVING_API_API_HOST_HPP_
