#include "src/serving/text/text_generation_scheduler.hpp"
#include "tests/serving/text/component_text_cache_test_support.hpp"
#include "tests/support/doctest.hpp"

namespace {

std::vector<TextRunnerToken> Labelled(TextRunnerToken label, std::size_t size) {
  std::vector<TextRunnerToken> prompt(size);
  std::iota(prompt.begin(), prompt.end(), label * 1000);
  prompt.front() = label;
  return prompt;
}
TEST_CASE("SessionClassesNeverShareCachedState") {
  auto runner = std::make_shared<ClassRunner>();
  TextRunnerPool pool(runner,
                      std::vector<TextSessionClass>{
                          {.name = "large", .count = 1, .max_context = 4096},
                          {.name = "small", .count = 1, .max_context = 64}});
  assert(pool.capacity() == 2);
  const auto prompt = Labelled(1, 40);
  {
    auto request = pool.Acquire(prompt);
    Prefill(request);
    (void)Generate(request);
    (void)request.Commit();
  }
  // The large class's frontier and checkpoints serve only the large class.
  assert(pool.CachedPrefixTokens(prompt, nullptr, 0) > 0);
  assert(pool.CachedPrefixTokens(prompt, nullptr, 1) == 0);
  {
    auto request = pool.Acquire(prompt, {}, {}, {}, true, 0, true, 1);
    assert(!request.cache_hit());
    Prefill(request);
    (void)request.Commit();
  }
  auto again = pool.Acquire(prompt, {}, {}, {}, true, 0, true, 0);
  assert(again.cache_hit());
  again.Invalidate();
  // A prompt beyond the small class is refused before any slot is leased,
  // even though the large class retains its prefix.
  const auto deep = Labelled(1, 100);
  bool refused = false;
  try {
    (void)pool.Acquire(deep, {}, {}, {}, true, 0, true, 1);
  } catch (const std::length_error&) {
    refused = true;
  }
  assert(refused);
}
TEST_CASE("CacheEventsReportRamCheckpointsForEverySessionClass") {
  const std::vector<TextSessionClass> classes{
      {.name = "main", .count = 1, .max_context = 64},
      {.name = "sub", .count = 1, .max_context = 64}};
  std::array<cache::CompatibilityDigest, 2> partitions;
  for (std::size_t i = 0; i < classes.size(); ++i) {
    FakeAdapter adapter;
    auto identity = OnThisDevice(adapter);
    const auto suffix =
        "\nsession_class=" + classes[i].name +
        "\nsession_context=" + std::to_string(classes[i].max_context) + '\n';
    identity.insert(identity.end(), suffix.begin(), suffix.end());
    crypto::Sha256Hasher hash;
    hash.Update(identity);
    partitions[i] = hash.Finish();
  }
  assert(partitions[0] != partitions[1]);
  auto log = std::make_shared<cache::CheckpointEventLog>();
  cache::CheckpointEventLog::SetActive(log);
  {
    auto runner = std::make_shared<ClassRunner>();
    TextRunnerPool pool(runner, classes);
    const auto prompt = Labelled(1, 40);
    std::array<cache::ContentId, 2> prompt_ids;
    for (std::size_t i = 0; i < classes.size(); ++i) {
      const auto sequence = log->Sequence();
      {
        auto request = pool.Acquire(prompt, {}, {}, {}, true, 0, true, i);
        assert(!request.cache_hit());
        Prefill(request);
        (void)Generate(request);
        (void)request.Commit();
      }
      bool prompt_stored = false;
      for (const auto& event : log->Since(sequence, SIZE_MAX).events) {
        if (event.kind != cache::CheckpointEventKind::kStored ||
            event.tier != cache::CheckpointTier::kRam ||
            event.partition != partitions[i])
          continue;
        if (event.depth == prompt.size() &&
            event.purpose == cache::CheckpointPurpose::kPrompt) {
          prompt_stored = true;
          prompt_ids[i] = event.id;
        }
      }
      assert(prompt_stored);
    }
    // Identical prompts and contexts still belong to separate named classes,
    // in both the event stream and the retained-checkpoint listing.
    assert(prompt_ids[0] != prompt_ids[1]);
    const auto listing = log->List();
    for (std::size_t i = 0; i < classes.size(); ++i)
      assert(std::ranges::any_of(listing.entries, [&](const auto& entry) {
        return entry.tier == cache::CheckpointTier::kRam &&
               entry.purpose == cache::CheckpointPurpose::kPrompt &&
               entry.depth == prompt.size() && entry.id == prompt_ids[i] &&
               entry.partition == partitions[i];
      }));
  }
  cache::CheckpointEventLog::SetActive(nullptr);
}
// A runner that outlives its pool serves the next one: the new cache counts
// the pinned bytes of its own class adapters, not those of the first.
TEST_CASE("SessionClassAccountingBelongsToTheCache") {
  // Each class adapter's slots pin this many bytes, so a cache's count shows
  // in its configuration line once it commits backing.
  constexpr std::size_t kPinnedPerAdapter = 1 << 20;
  class PinningRunner final : public ClassRunner {
  public:
    std::unique_ptr<ComponentCacheResources> CreateComponentCacheResources(
        cache::ResourceLedger& ledger, std::size_t ram) const override {
      auto resources = Runner::CreateComponentCacheResources(ledger, ram);
      resources->commit_backing = [](std::size_t) {};
      return resources;
    }
    std::size_t PinnedCaptureBytes(const cache::Adapter&) const override {
      return 1 << 20;
    }
  };
  const auto previous_level = Logger::Level();
  Logger::SetLevel(LogLevel::kInfo);
  auto runner = std::make_shared<PinningRunner>();
  const std::vector<TextSessionClass> classes{
      {.name = "large", .count = 1, .max_context = 4096},
      {.name = "small", .count = 1, .max_context = 64}};
  std::vector<std::string> configured;
  for (int pool = 0; pool < 2; ++pool) {
    std::ostringstream output;
    auto* previous_sink = std::clog.rdbuf(output.rdbuf());
    {
      TextRunnerPool built(runner, classes);
    }
    std::clog.rdbuf(previous_sink);
    const auto log = output.str();
    const auto at = log.find("slot_pinned_bytes=");
    assert(at != std::string::npos);
    configured.push_back(log.substr(at, log.find(' ', at) - at));
  }
  Logger::SetLevel(previous_level);
  const auto expected =
      "slot_pinned_bytes=" + std::to_string(2 * kPinnedPerAdapter);
  assert(configured[0] == expected);
  assert(configured[1] == expected);
}
TEST_CASE("SessionClassesNeedNamesAndFittingContexts") {
  const auto refuses = [](std::vector<TextSessionClass> classes) {
    try {
      TextRunnerPool pool(std::make_shared<ClassRunner>(), std::move(classes));
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };
  assert(refuses({{.name = "", .count = 1, .max_context = 64}}));
  assert(refuses({{.name = "a", .count = 1, .max_context = 8192}}));
  assert(refuses({{.name = "a", .count = 1, .max_context = 64},
                  {.name = "a", .count = 1, .max_context = 64}}));
}
TextRequestMetadata ClassMetadata(std::size_t session_class) {
  TextRequestMetadata metadata;
  metadata.session_class = session_class;
  return metadata;
}
// Waits until the held request has decoded, so it holds its session.
void AwaitDecoding(const ClassRunner& runner) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    {
      const std::lock_guard lock(runner.mutex);
      if (std::ranges::any_of(runner.events, [&](const auto& event) {
            return event.advance && event.label == runner.held;
          }))
        return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  assert(false && "held request never decoded");
}
TEST_CASE("SchedulerAdmitsOnlyIntoTheRequestClass") {
  auto runner = std::make_shared<ClassRunner>();
  runner->held = 1;
  auto pool = std::make_shared<TextRunnerPool>(
      runner, std::vector<TextSessionClass>{
                  {.name = "main", .count = 1, .max_context = 4096},
                  {.name = "sub", .count = 1, .max_context = 4096}});
  TextGenerationScheduler scheduler(pool);
  const sampling::SamplingConfig greedy{.temperature = 0.0F};
  // One client queues a held main request, a second main request and a sub
  // request. The busy main class must hold back only its own second request.
  auto first =
      scheduler.Submit(Labelled(1, 8), 0, greedy, {}, false, ClassMetadata(0));
  auto second =
      scheduler.Submit(Labelled(2, 8), 4, greedy, {}, false, ClassMetadata(0));
  auto sub =
      scheduler.Submit(Labelled(3, 8), 4, greedy, {}, false, ClassMetadata(1));
  // The sub class finishes while the main class is still held...
  assert(sub.Wait().completion_tokens == 4);
  {
    const std::lock_guard lock(runner->mutex);
    // ...and the second main request has not started.
    assert(std::ranges::none_of(
        runner->events, [](const auto& event) { return event.label == 2; }));
  }
  runner->Release();
  assert(first.Wait().finish_reason ==
         TextGenerationBackend::FinishReason::kStop);
  assert(second.Wait().completion_tokens == 4);
}
TEST_CASE("SchedulerQueueLimitsApplyPerClass") {
  auto runner = std::make_shared<ClassRunner>();
  runner->held = 1;
  auto pool = std::make_shared<TextRunnerPool>(
      runner, std::vector<TextSessionClass>{
                  {.name = "main", .count = 1, .max_context = 4096},
                  {.name = "sub", .count = 1, .max_context = 4096}});
  TextGenerationScheduler scheduler(
      pool, {.max_pending_requests = 1, .max_pending_requests_per_client = 1});
  const sampling::SamplingConfig greedy{.temperature = 0.0F};
  auto first =
      scheduler.Submit(Labelled(1, 8), 0, greedy, {}, false, ClassMetadata(0));
  AwaitDecoding(*runner);
  // The main class's one pending place is taken...
  auto queued =
      scheduler.Submit(Labelled(2, 8), 4, greedy, {}, false, ClassMetadata(0));
  bool refused = false;
  try {
    (void)scheduler.Submit(Labelled(4, 8), 4, greedy, {}, false,
                           ClassMetadata(0));
  } catch (const TextGenerationError& error) {
    refused = error.code() == TextGenerationErrorCode::kQueueFull ||
              error.code() == TextGenerationErrorCode::kClientQueueFull;
  }
  assert(refused);
  // ...which leaves the idle sub class's own place free for the same client.
  auto sub =
      scheduler.Submit(Labelled(3, 8), 4, greedy, {}, false, ClassMetadata(1));
  assert(sub.Wait().completion_tokens == 4);
  runner->Release();
  (void)first.Wait();
  assert(queued.Wait().completion_tokens == 4);
}
TEST_CASE("SchedulerLimitsAndBatchesEachClassAtItsContext") {
  auto runner = std::make_shared<ClassRunner>();
  runner->held = 2;
  auto pool = std::make_shared<TextRunnerPool>(
      runner, std::vector<TextSessionClass>{
                  {.name = "main", .count = 1, .max_context = 512},
                  {.name = "sub", .count = 1, .max_context = 64}});
  TextGenerationScheduler scheduler(pool);
  const sampling::SamplingConfig greedy{.temperature = 0.0F};
  bool refused = false;
  try {
    (void)scheduler.Submit(Labelled(1, 64), 4, greedy, {}, false,
                           ClassMetadata(1));
  } catch (const std::length_error& error) {
    // The advice names the class whose context fits the prompt.
    const std::string message = error.what();
    refused = message.find("'sub'") != std::string::npos &&
              message.find("'main'") != std::string::npos;
  }
  assert(refused);
  refused = false;
  try {
    (void)scheduler.Submit(Labelled(1, 512), 4, greedy, {}, false,
                           ClassMetadata(0));
  } catch (const std::length_error& error) {
    // No class fits, so none is suggested.
    refused = std::string(error.what()).find("use model") == std::string::npos;
  }
  assert(refused);
  // Without a limit the sub request generates until its context is full,
  // decoding alongside the held main request in shared batches.
  auto main =
      scheduler.Submit(Labelled(2, 10), 0, greedy, {}, false, ClassMetadata(0));
  AwaitDecoding(*runner);
  auto sub =
      scheduler.Submit(Labelled(3, 10), 0, greedy, {}, false, ClassMetadata(1));
  assert(sub.Wait().completion_tokens == 54);
  const auto states = scheduler.SessionStates();
  assert(states.size() == 2 && states[0].model == "main" &&
         states[0].context == 512 && states[1].model == "sub" &&
         states[1].context == 64);
  runner->Release();
  assert(main.Wait().completion_tokens <= 502);
  const std::lock_guard lock(runner->mutex);
  assert(std::ranges::any_of(runner->batches, [](const auto& batch) {
    return std::ranges::find(batch, 512u) != batch.end() &&
           std::ranges::find(batch, 64u) != batch.end();
  }));
}

}  // namespace
