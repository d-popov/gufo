#include <tuple>

#include "src/serving/text/session_hint.hpp"
#include "tests/serving/api/http_server_test_helpers.hpp"
#include "tests/support/doctest.hpp"

namespace {

TEST_CASE("TestSessionClassRouting") {
  RunningServer server;
  using gufo::json::parse;
  const auto body = [](const std::string& response) {
    return parse(response.substr(response.find("\r\n\r\n") + 4));
  };
  server.backend->served = {{"main", 1000}, {"sub", 32}};
  const auto listing = body(server.Send("GET /v1/models HTTP/1.1\r\n\r\n"));
  const auto& models = listing.find("data")->items();
  assert(models.size() == 2);
  assert(models[0].member_str("id") == "main" &&
         models[0].member_size("context_length") == 1000);
  assert(models[1].member_str("id") == "sub" &&
         models[1].member_size("context_length") == 32);

  auto response =
      server.Post("/v1/completions", R"({"model":"sub","prompt":"hello"})");
  ExpectStatus(response, 200);
  assert(server.backend->LastCall().model == "sub");
  assert(body(response).member_str("model") == "sub");
  // A request without a model runs on the first class.
  ExpectStatus(server.Post("/v1/completions", R"({"prompt":"hello"})"), 200);
  assert(server.backend->LastCall().model == "main");

  response =
      server.Post("/v1/completions", R"({"model":"test","prompt":"hello"})");
  ExpectStatus(response, 404);
  assert(response.find("model_not_found") != std::string::npos);

  const std::string long_prompt(40, 'x');
  response = server.Post("/v1/completions", R"({"model":"sub","prompt":")" +
                                                long_prompt + R"("})");
  ExpectStatus(response, 400);
  assert(response.find("context_length_exceeded") != std::string::npos);
  ExpectStatus(server.Post("/v1/completions", R"({"model":"main","prompt":")" +
                                                  long_prompt + R"("})"),
               200);

  response = server.Post(
      "/v1/chat/completions",
      R"({"model":"sub","messages":[{"role":"user","content":"hi"}]})");
  ExpectStatus(response, 200);
  assert(server.backend->LastCall().chat.model == "sub");
  assert(body(response).member_str("model") == "sub");
  ExpectStatus(
      server.Post(
          "/v1/chat/completions",
          R"({"model":"other","messages":[{"role":"user","content":"hi"}]})"),
      404);

  server.backend->sessions.resize(2);
  server.backend->sessions[0].model = "main";
  server.backend->sessions[0].context = 1000;
  server.backend->sessions[1].model = "sub";
  server.backend->sessions[1].context = 32;
  const auto slots = body(server.Send("GET /slots HTTP/1.1\r\n\r\n"));
  assert(slots.items()[0].member_str("model") == "main" &&
         slots.items()[0].member_size("n_ctx") == 1000);
  assert(slots.items()[1].member_str("model") == "sub" &&
         slots.items()[1].member_size("n_ctx") == 32);
  const auto props = body(server.Send("GET /props?model=sub HTTP/1.1\r\n\r\n"));
  assert(props.member_str("model_alias") == "sub" &&
         props.member_size("total_slots") == 1 &&
         props.find("default_generation_settings")->member_size("n_ctx") == 32);
  const auto all = body(server.Send("GET /props HTTP/1.1\r\n\r\n"));
  assert(all.member_str("model_alias") == "test" &&
         all.member_size("total_slots") == 2);
  server.backend->sessions.clear();
  server.backend->served.clear();
}

// A client may name the conversation behind a request with `prompt_cache_key`;
// only a short string counts, and a hint never outlives its request's scope.
TEST_CASE("TestSessionHint") {
  using gufo::server::SessionHint;
  const auto read = [](const std::string& text) {
    SessionHint::FromBody(gufo::json::parse(text));
    return SessionHint::Current();
  };
  const SessionHint::Scope outer;
  assert(SessionHint::Current().empty());
  assert(read(R"({"prompt_cache_key":"agent-7"})") == "agent-7");
  {
    const SessionHint::Scope inner;
    assert(SessionHint::Current().empty());
    assert(read(R"({"prompt_cache_key":5})").empty());
    assert(read(R"({"prompt_cache_key":""})").empty());
    assert(read(R"({"model":"x"})").empty());
    assert(read(R"({"prompt_cache_key":")" + std::string(129, 'a') + R"("})")
               .empty());
    assert(read(R"({"prompt_cache_key":")" + std::string(128, 'a') + R"("})")
               .size() == 128);
  }
  assert(SessionHint::Current() == "agent-7");
}

TEST_CASE("TestApiKeyFileParsing") {
  using gufo::server::ApiKeyAccess;
  using gufo::server::ApiKeyDigest;
  using gufo::server::ApiKeyTable;
  const std::string alice = ApiKeyDigest("alice-secret");
  std::string upper_bob = ApiKeyDigest("bob-secret");
  for (char& c : upper_bob)
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  std::string error;
  const auto table = ApiKeyTable::Parse(
      "# name credential options\n\n  alice sha256:" + alice +
          " models=fn,fn-sub\r\nbob\tsha256:" + upper_bob +
          "\nwatch sha256:" + ApiKeyDigest("watch-secret") +
          " access=monitor\nboss sha256:" + ApiKeyDigest("boss-secret") +
          " access=admin\n",
      &error);
  assert(table.has_value());
  assert(table->size() == 4);
  const auto* key = table->match("alice-secret");
  assert(key != nullptr && key->name == "alice");
  assert(key->access == ApiKeyAccess::kInference);
  assert(key->allows_model("fn-sub") && !key->allows_model("other"));
  // Uppercase hex matches, and a key without models allows every model.
  key = table->match("bob-secret");
  assert(key != nullptr && key->allows_model("anything"));
  assert(table->match("watch-secret")->access == ApiKeyAccess::kMonitor);
  assert(table->match("boss-secret")->access == ApiKeyAccess::kAdmin);
  assert(table->match("alice-secret ") == nullptr);
  assert(table->match("") == nullptr);

  const std::string good = " sha256:" + alice;
  for (const auto& [text, message] :
       std::vector<std::pair<std::string, std::string>>{
           {"", "no keys"},
           {"# only a comment\n", "no keys"},
           {"alice", "line 1: expected"},
           {"al ice" + good, "line 1: credential"},
           {"al/ice" + good, "line 1: key name"},
           {"alice sha256:abc", "line 1: credential"},
           {"alice plain-secret", "line 1: credential"},
           {"alice" + good + " access=root", "line 1: access"},
           {"alice" + good + " colour=red", "line 1: unknown or repeated"},
           {"alice" + good + " models=a models=b",
            "line 1: unknown or repeated"},
           {"alice" + good + " models=a,,b", "line 1: models"},
           {"alice" + good + " models=", "line 1: models"},
           {"alice" + good + " models=a,", "line 1: models"},
           {"alice" + good + " access=monitor models=a", "line 1: a monitor"},
           {"alice" + good + " access=admin models=a",
            "line 1: a monitor or admin"},
           {"alice" + good + "\nalice sha256:" + ApiKeyDigest("x"),
            "line 2: duplicate key name"},
           {"alice" + good + "\nbob" + good, "line 2: credential of 'bob'"},
       }) {
    error.clear();
    assert(!ApiKeyTable::Parse(text, &error).has_value());
    if (!error.starts_with(message)) {
      std::cerr << text << " -> " << error << '\n';
      std::abort();
    }
  }
}

TEST_CASE("TestAuthorization") {
  RunningServer secured({.api_key = "test-secret"});
  for (const std::string path :
       {"/health", "/ready", "/v1/models", "/v1/chat/completions",
        "/v1/responses", "/v1/messages", "/v1/audio/speech",
        "/v1/audio/transcriptions", "/v1/video/generations", "/echo"}) {
    ExpectStatus(secured.Send("POST " + path + " HTTP/1.1\r\n\r\n"), 401);
  }
  for (const std::string header :
       {"", "Authorization: Bearer wrong\r\n",
        "Authorization: Basic test-secret\r\n",
        "Authorization: Bearer test-secret\r\nAuthorization: Bearer "
        "test-secret\r\n"}) {
    const auto response =
        secured.Send("GET /v1/models HTTP/1.1\r\n" + header + "\r\n");
    ExpectStatus(response, 401);
    // The transport lowercases header names.
    std::string lowered = response;
    for (auto& c : lowered)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    assert(lowered.find("www-authenticate: bearer") != std::string::npos);
    assert(response.find("test-secret") == std::string::npos);
  }
  assert(secured.backend->calls == 0);
  ExpectStatus(secured.Send("GET /v1/models HTTP/1.1\r\naUtHoRiZaTiOn: bEaReR  "
                            "test-secret\r\n\r\n"),
               200);
  ExpectStatus(secured.Send("OPTIONS /v1/chat/completions HTTP/1.1\r\n\r\n"),
               204);
  const std::string body = R"({"prompt":"hi","max_tokens":1})";
  ExpectStatus(secured.Send("POST /v1/completions HTTP/1.1\r\nAuthorization: "
                            "Bearer test-secret\r\n"
                            "Content-Length: " +
                            std::to_string(body.size()) + "\r\n\r\n" + body),
               200);
  assert(secured.backend->calls == 1);
  // The single --api-key has full inference access but no admin access, and
  // a server without keys has none to give: neither serves request content.
  secured.backend->peeks.emplace_back();
  secured.backend->peeks.back().prompt = "secret question";
  const auto keyed = secured.Send(
      "GET /v1/admin/sessions HTTP/1.1\r\nAuthorization: Bearer "
      "test-secret\r\n\r\n");
  ExpectStatus(keyed, 403);
  assert(keyed.find("secret question") == std::string::npos);
  RunningServer open;
  open.backend->peeks.emplace_back();
  open.backend->peeks.back().prompt = "secret question";
  const auto unkeyed = open.Send("GET /v1/admin/sessions HTTP/1.1\r\n\r\n");
  ExpectStatus(unkeyed, 403);
  assert(unkeyed.find("secret question") == std::string::npos);
}

TEST_CASE("TestApiKeyFile") {
  using gufo::server::ApiKeyDigest;
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("gufo-keys-" + std::to_string(gufo::platform::ProcessId()));
  std::filesystem::create_directories(directory);
  const auto path = directory / "keys";
  const auto write = [&](const std::string& text) {
    // Replace atomically, as an editor or admin tool would.
    const auto temporary = directory / "keys.tmp";
    std::ofstream(temporary) << text;
    std::filesystem::rename(temporary, path);
  };
  write("alice sha256:" + ApiKeyDigest("alice-secret") + " models=test\n" +
        "bob sha256:" + ApiKeyDigest("bob-secret") + " models=other\n" +
        "watch sha256:" + ApiKeyDigest("watch-secret") + " access=monitor\n" +
        "boss sha256:" + ApiKeyDigest("boss-secret") + " access=admin\n");

  bool rejected = false;
  try {
    HttpServer both("127.0.0.1", 0, nullptr, nullptr, nullptr, nullptr,
                    {.api_key = "x", .api_key_file = path});
  } catch (const std::invalid_argument&) {
    rejected = true;
  }
  assert(rejected);

  const LogLevel previous = Logger::Level();
  Logger::SetLevel(LogLevel::kInfo);
  std::ostringstream logs;
  auto* previous_sink = std::clog.rdbuf(logs.rdbuf());
  {
    RunningServer server({.api_key_file = path});
    const auto send = [&](const std::string& key, const std::string& method,
                          const std::string& target,
                          const std::string& body = "") {
      return server.Send(method + " " + target +
                         " HTTP/1.1\r\nAuthorization: Bearer " + key +
                         "\r\nContent-Length: " + std::to_string(body.size()) +
                         "\r\n\r\n" + body);
    };
    const std::string completion = R"({"prompt":"hi","max_tokens":1})";
    ExpectStatus(server.Post("/v1/completions", completion), 401);
    ExpectStatus(send("nobody", "GET", "/health"), 401);
    assert(server.backend->calls == 0);

    // The key's name is its client identity for scheduling and logs.
    const auto peer = send("alice-secret", "GET", "/peer");
    ExpectStatus(peer, 200);
    assert(peer.ends_with("\r\n\r\nalice"));
    // The text service's model is `test`, which alice may use.
    ExpectStatus(send("alice-secret", "POST", "/v1/completions", completion),
                 200);
    assert(server.backend->calls == 1);

    // bob may only use `other`, which this server does not serve. A request
    // naming no model runs on `test` and is refused; one naming `other` passes
    // the key check and the route reports the model is not loaded. A query
    // `?model=` does not select the model and cannot steer the check.
    for (
        const auto& [target, body, status] :
        std::vector<std::tuple<std::string, std::string, int>>{
            {"/v1/completions", completion, 403},
            {"/v1/completions",
             R"({"model":"other","prompt":"hi","max_tokens":1})", 404},
            {"/v1/completions?model=other", completion, 403},
            {"/completion", R"({"model":"other","prompt":"hi"})", 404},
            {"/v1/chat/completions",
             R"({"model":"other","messages":[{"role":"user","content":"hi"}]})",
             404},
            {"/peer", "", 403}}) {
      const auto response =
          send("bob-secret", body.empty() ? "GET" : "POST", target, body);
      ExpectStatus(response, status);
      if (status == 403)
        assert(response.find("model_not_allowed") != std::string::npos);
    }
    assert(server.backend->calls == 1);
    // A monitoring key reads status routes and nothing else.
    for (const std::string target :
         {"/health", "/ready", "/v1/models", "/props", "/slots", "/metrics"}) {
      ExpectStatus(send("watch-secret", "GET", target), 200);
    }
    for (const auto& [method, target] :
         std::vector<std::pair<std::string, std::string>>{
             {"POST", "/v1/completions"},
             {"POST", "/v1/chat/completions"},
             {"GET", "/peer"},
             {"POST", "/metrics"}}) {
      const auto response = send("watch-secret", method, target, completion);
      ExpectStatus(response, 403);
      assert(response.find("permission_denied") != std::string::npos);
    }
    assert(server.backend->calls == 1);

    // Request content is for an admin key alone: not a monitoring key, not an
    // inference key, and not an admin key's way to submit work.
    gufo::server::TextGenerationBackend::SessionPeek peek;
    peek.state =
        gufo::server::TextGenerationBackend::SessionPeek::State::kRunning;
    peek.request_id = 7;  // the scheduler's number, not an HTTP id
    peek.http_request = "r93";
    peek.client = "alice";
    peek.prompt = "secret question";
    peek.output = "partial answ";
    server.backend->peeks = {peek};
    for (const std::string key : {"watch-secret", "alice-secret"}) {
      const auto response = send(key, "GET", "/v1/admin/sessions");
      ExpectStatus(response, 403);
      assert(response.find("permission_denied") != std::string::npos);
      assert(response.find("secret question") == std::string::npos);
    }
    const auto admin = send("boss-secret", "GET", "/v1/admin/sessions");
    ExpectStatus(admin, 200);
    assert(admin.find("\"request\":\"r93\"") != std::string::npos);
    assert(admin.find("\"generation\":7") != std::string::npos);
    assert(admin.find("\"request\":\"r7\"") == std::string::npos);
    assert(admin.find("\"state\":\"running\"") != std::string::npos);
    assert(admin.find("secret question") != std::string::npos);
    assert(admin.find("partial answ") != std::string::npos);
    ExpectStatus(send("boss-secret", "GET", "/slots"), 200);
    ExpectStatus(send("boss-secret", "POST", "/v1/completions", completion),
                 403);
    ExpectStatus(send("boss-secret", "GET", "/peer"), 403);

    // Polls take HTTP request ids too. The id the client gets in
    // X-Request-ID after them is the one the backend's work is bound to, which
    // is what a peek entry's `request` carries to match logs and the monitor.
    ExpectStatus(send("alice-secret", "GET", "/health"), 200);
    ExpectStatus(send("alice-secret", "GET", "/metrics"), 200);
    const auto generated =
        send("alice-secret", "POST", "/v1/completions", completion);
    ExpectStatus(generated, 200);
    const auto request_id = HeaderField(generated, "X-Request-ID");
    assert(!request_id.empty());
    assert(request_id == server.backend->LastCall().trace_request);

    // Edits apply without a restart: alice is revoked, carol added.
    write("carol sha256:" + ApiKeyDigest("carol-secret") + "\n");
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (send("carol-secret", "GET", "/health").starts_with("HTTP/1.1 401")) {
      assert(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ExpectStatus(send("alice-secret", "GET", "/health"), 401);

    // A broken file keeps the previous keys rather than locking everyone out
    // or opening the server.
    write("carol not-a-digest\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(2'500));
    ExpectStatus(send("carol-secret", "GET", "/health"), 200);
    ExpectStatus(server.Send("GET /health HTTP/1.1\r\n\r\n"), 401);
  }
  std::clog.rdbuf(previous_sink);
  Logger::SetLevel(previous);
  const std::string log = logs.str();
  assert(log.find("auth=key_file keys=4") != std::string::npos);
  assert(log.find("event=received method=POST path=/v1/completions "
                  "body_bytes=30 key=alice") != std::string::npos);
  // The completion line names the key just before the memory fields.
  assert(log.find("key=alice rss_mib=") != std::string::npos);
  assert(log.find("error_code=model_not_allowed key=bob") != std::string::npos);
  assert(log.find("event=api_keys_reloaded keys=1") != std::string::npos);
  assert(log.find("event=api_keys_reload_failed") != std::string::npos);
  for (const std::string secret : {"alice-secret", "bob-secret", "watch-secret",
                                   "carol-secret", "boss-secret"})
    assert(log.find(secret) == std::string::npos);
  std::filesystem::remove_all(directory);
}

TEST_CASE("TestApiKeyFileSessionClasses") {
  using gufo::server::ApiKeyDigest;
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("gufo-class-keys-" + std::to_string(gufo::platform::ProcessId()));
  std::filesystem::create_directories(directory);
  const auto path = directory / "keys";
  std::ofstream(path) << "sub sha256:" << ApiKeyDigest("sub-secret")
                      << " models=sub\nowner sha256:"
                      << ApiKeyDigest("owner-secret") << "\n";
  {
    RunningServer server({.api_key_file = path});
    server.backend->served = {{"main", 1000}, {"sub", 32}};
    const auto send = [&](const std::string& key, const std::string& body) {
      return server.Send(
          "POST /v1/completions HTTP/1.1\r\nAuthorization: Bearer " + key +
          "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
          body);
    };
    const auto body = [](const std::string& model) {
      return (model.empty() ? std::string("{")
                            : R"({"model":")" + model + "\",") +
             R"("prompt":"hi","max_tokens":1})";
    };
    ExpectStatus(send("sub-secret", body("sub")), 200);
    // The first class runs a request without a model.
    for (const std::string model : {"main", "", "nope"}) {
      const auto response = send("sub-secret", body(model));
      ExpectStatus(response, 403);
      assert(response.find("model_not_allowed") != std::string::npos);
    }
    ExpectStatus(send("owner-secret", body("main")), 200);
    ExpectStatus(send("owner-secret", body("nope")), 404);
    assert(server.backend->calls == 2);
  }
  std::filesystem::remove_all(directory);
}

}  // namespace
