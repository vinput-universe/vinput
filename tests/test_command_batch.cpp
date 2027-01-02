#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "common/asr/hotword_utils.h"
#include "common/asr/model_manager.h"
#include "common/config/core_config_types.h"
#include "common/notify/notification_bridge.h"
#include "common/utils/expected.h"
#include "common/utils/file_utils.h"

#include "daemon/asr/backends/command_batch_backend.h"
#include "daemon/asr/runtime/recognition_contract.h"
#include "daemon/asr/runtime/recognition_session_manager.h"

#include "scoped_xdg_config.h"

namespace {

void ExpectTrue(bool condition, const std::string& message) {
  if (!condition) {
    std::cerr << "ExpectTrue failed: " << message << "\n";
    std::abort();
  }
}

void TestSessionBindings() {
  using vinput::daemon::asr::RecognitionSessionManager;
  using vinput::daemon::asr::SessionOpenErrorKind;
  RecognitionSessionManager manager;
  const ModelManager models;
  CoreConfig config;
  CommandAsrProvider primary_cmd;
  primary_cmd.id = "primary";
  primary_cmd.command = "/bin/true";
  CommandAsrProvider secondary_cmd = primary_cmd;
  secondary_cmd.id = "secondary";
  CommandAsrProvider broken_cmd;
  broken_cmd.id = "broken";
  broken_cmd.command = "";
  config.asr.providers = {primary_cmd, secondary_cmd, broken_cmd};
  config.asr.activeProvider = primary_cmd.id;
  std::string error;
  ExpectTrue(manager.Initialize(config, &error), "Initialize primary backend");
  const auto before = manager.GetReloadSnapshot();

  auto first = manager.SelectSession(config, secondary_cmd.id, models);
  auto second = manager.SelectSession(config, secondary_cmd.id, models);
  ExpectTrue(first.has_value() && second.has_value(), "Select matching explicit providers");
  ExpectTrue(manager.ActiveSharedBackendCount() == 0, "Explicit backend must load lazily");

  const auto open_secondary = [](const auto& selected) {
    auto opened = selected->create_session({});
    ExpectTrue(opened.has_value() && opened->session != nullptr &&
                   opened->descriptor.provider_id == "secondary",
               "Open independent session from shared selection");
  };
  std::thread concurrent([&] { open_secondary(first); });
  open_secondary(second);
  concurrent.join();
  ExpectTrue(manager.ActiveSharedBackendCount() == 1,
             "Matching explicit selections share one backend");

  {
    auto primary_sel = manager.SelectSession(config, primary_cmd.id, models);
    ExpectTrue(primary_sel.has_value(), "Select provider matching effective backend");
    auto primary_opened = primary_sel->create_session({});
    ExpectTrue(primary_opened.has_value() && primary_opened->descriptor.provider_id == "primary",
               "Reuse effective backend when signature matches");
  }

  secondary_cmd.env["VINPUT_ASR_TOKEN_TIMESTAMPS"] = "true";
  config.asr.providers = {primary_cmd, secondary_cmd, broken_cmd};
  {
    auto env_variant = manager.SelectSession(config, secondary_cmd.id, models);
    ExpectTrue(env_variant.has_value(), "Select provider with changed environment");
    auto env_opened = env_variant->create_session({});
    ExpectTrue(env_opened.has_value(), "Open session for changed environment");
    ExpectTrue(manager.ActiveSharedBackendCount() == 2,
               "New environment requires a distinct shared backend");
  }

  auto broken = manager.SelectSession(config, broken_cmd.id, models);
  ExpectTrue(broken.has_value(), "Configured empty-command provider defers failure to load");
  auto broken_opened = broken->create_session({});
  ExpectTrue(!broken_opened.has_value() &&
                 broken_opened.error().kind == SessionOpenErrorKind::BackendLoadFailed &&
                 !broken_opened.error().message.empty(),
             "Report BackendLoadFailed on broken explicit override");
  ExpectTrue(manager.ActiveSharedBackendCount() == 1,
             "Evict failed backend slot immediately so retries do not reuse it");

  auto default_opened = manager.OpenSession({});
  ExpectTrue(default_opened.has_value() && default_opened->session != nullptr &&
                 default_opened->descriptor.provider_id == "primary",
             "Keep effective backend untouched");
  const auto after = manager.GetReloadSnapshot();
  ExpectTrue(before.target_signature == after.target_signature &&
                 before.effective_signature == after.effective_signature &&
                 after.last_error.empty(),
             "Overrides must leave global reload state alone");

  first = vinput::UnexpectedError("");
  ExpectTrue(manager.ActiveSharedBackendCount() == 1,
             "Keep shared backend while another selection owns it");
  open_secondary(second);
  second = vinput::UnexpectedError("");
  ExpectTrue(manager.ActiveSharedBackendCount() == 0,
             "Release shared backend immediately when last owner exits");
}

void TestHotwordFileChangeInvalidatesRuntimeSignature() {
  using vinput::daemon::asr::RecognitionSessionManager;
  const vinput::test::ScopedXdgConfigDir config_dir("vinput_test_hotword_signature");
  const vinput::test::ScopedXdgConfigDir data_dir("vinput_test_hotword_signature_data",
                                                  "XDG_DATA_HOME");
  const auto temp = vinput::file::ScopedTempDir::Create();
  ExpectTrue(temp != nullptr, "Create hotword temp directory");
  const std::filesystem::path hotwords = temp->Path() / "hotwords.txt";
  ExpectTrue(vinput::file::AtomicWriteTextFile(hotwords, "alpha\n").has_value(),
             "Write initial hotwords");

  LocalAsrProvider local;
  local.id = "local.hotword";
  local.model = "model.sherpa.fixture";
  local.hotwordsFile = hotwords.string();
  CoreConfig config;
  config.asr.activeProvider = local.id;
  config.asr.providers = {local};

  RecognitionSessionManager manager;
  std::string error;
  const auto sync_signature = [&](const CoreConfig& target) {
    ExpectTrue(manager.SynchronizeBackend(target, &error),
               "SynchronizeBackend must queue the reload request");
    return manager.GetReloadSnapshot().target_signature;
  };

  const std::string baseline = sync_signature(config);
  ExpectTrue(!baseline.empty(), "Runtime signature must be populated");
  ExpectTrue(sync_signature(config) == baseline,
             "Unchanged hotword file must keep the signature stable");

  // VAD threshold is a detailed-only field and must not change the normal signature.
  CoreConfig vad_variant = config;
  vad_variant.asr.vad.threshold = 0.95;
  ExpectTrue(sync_signature(vad_variant) == baseline,
             "Unrelated VAD threshold must not invalidate the signature");

  // Strictest case: same-length in-place rewrite that restores the previous mtime. The
  // inode, size and mtime all match, so only content/ctime fingerprinting can catch it.
  std::error_code ec;
  const auto original_mtime = std::filesystem::last_write_time(hotwords, ec);
  ExpectTrue(!ec, "Read original hotword mtime");
  {
    std::ofstream out(hotwords, std::ios::binary | std::ios::trunc);
    out << "bravo\n";
  }
  std::filesystem::last_write_time(hotwords, original_mtime, ec);
  ExpectTrue(!ec, "Restore original hotword mtime");
  const std::string rewritten = sync_signature(config);
  ExpectTrue(rewritten != baseline,
             "Same-length rewrite with restored mtime must invalidate the signature");
  ExpectTrue(sync_signature(config) == rewritten,
             "Re-reading unchanged rewritten hotwords must stay stable");

  // Deleting and recreating the hotword file must invalidate each time.
  std::filesystem::remove(hotwords, ec);
  ExpectTrue(!ec, "Delete hotword file");
  const std::string missing = sync_signature(config);
  ExpectTrue(missing != rewritten, "Deleting the hotword file must invalidate the signature");
  ExpectTrue(vinput::file::AtomicWriteTextFile(hotwords, "bravo\n").has_value(),
             "Recreate hotword file");
  const std::string recreated = sync_signature(config);
  ExpectTrue(recreated != missing, "Recreating the hotword file must invalidate the signature");

  // Clearing the configured path must invalidate as well.
  LocalAsrProvider cleared_local = local;
  cleared_local.hotwordsFile.clear();
  CoreConfig cleared = config;
  cleared.asr.providers = {cleared_local};
  ExpectTrue(sync_signature(cleared) != recreated,
             "Clearing the hotwords path must invalidate the signature");
}

void TestHotwordFingerprintConcurrentMutationIsBounded() {
  using vinput::daemon::asr::RecognitionSessionManager;
  const vinput::test::ScopedXdgConfigDir config_dir("vinput_test_hotword_concurrent");
  const vinput::test::ScopedXdgConfigDir data_dir("vinput_test_hotword_concurrent_data",
                                                  "XDG_DATA_HOME");
  const auto temp = vinput::file::ScopedTempDir::Create();
  ExpectTrue(temp != nullptr, "Create hotword temp directory");
  const std::filesystem::path hotwords = temp->Path() / "hotwords.txt";
  ExpectTrue(vinput::file::AtomicWriteTextFile(hotwords, "alpha\n").has_value(),
             "Write initial hotwords");

  LocalAsrProvider local;
  local.id = "local.hotword";
  local.model = "model.sherpa.fixture";
  local.hotwordsFile = hotwords.string();
  CoreConfig config;
  config.asr.activeProvider = local.id;
  config.asr.providers = {local};

  RecognitionSessionManager manager;
  std::string error;
  std::atomic<bool> stop{false};
  std::thread mutator([&]() {
    std::error_code ec;
    std::size_t tick = 0;
    while (!stop.load()) {
      // Alternate shrinking to zero and growing so the fingerprint reader races a
      // concurrent truncate/grow. A mapped or unbounded read would SIGBUS or escape
      // the 1 MiB budget here.
      const std::string payload = (tick % 2 == 0) ? std::string(4, 'a') : std::string(4096, 'b');
      {
        std::ofstream out(hotwords, std::ios::binary | std::ios::trunc);
        out << payload;
      }
      std::filesystem::resize_file(hotwords, (tick % 3 == 0) ? 0 : payload.size(), ec);
      ++tick;
    }
  });

  for (int i = 0; i < 200; ++i) {
    ExpectTrue(manager.SynchronizeBackend(config, &error),
               "Queue reload while the hotword file is being rewritten");
    const auto snapshot = manager.GetReloadSnapshot();
    ExpectTrue(!snapshot.target_signature.empty(),
               "Signature stays populated under concurrent edits");
    ExpectTrue(snapshot.target_signature.size() < 2048,
               "Signature stays bounded under concurrent edits");
  }
  stop.store(true);
  mutator.join();
}

std::string FinishBatchSessionText(vinput::daemon::asr::OpenedRecognitionSession& opened) {
  std::string error;
  ExpectTrue(opened.session->Finish(&error), "Batch session must finish: " + error);
  const auto events = opened.session->PollEvents();
  for (const auto& event : events) {
    if (event.kind == vinput::daemon::asr::RecognitionEventKind::FinalText) {
      return event.text;
    }
  }
  return {};
}

// Exercises the real shared-backend cache and command backend factory (no local
// model weights needed) to show that a signature change — the same cache key a
// hotword fingerprint edit drives — invalidates pinned and normal versions while
// retaining an in-flight active slot until its owner exits.
void TestVersionedRuntimeCacheBoundary() {
  using vinput::daemon::asr::RecognitionSessionManager;
  RecognitionSessionManager manager;
  const ModelManager models;

  CommandAsrProvider primary;
  primary.id = "primary";
  primary.command = "/bin/sh";
  primary.args = {"-c", "echo primary-v1"};
  primary.timeoutMs = 5000;
  CommandAsrProvider pinned = primary;
  pinned.id = "pinned";
  pinned.args = {"-c", "echo pinned-v1"};

  CoreConfig config;
  config.asr.providers = {primary, pinned};
  config.asr.activeProvider = primary.id;
  std::string error;
  ExpectTrue(manager.Initialize(config, &error), "Initialize primary v1 backend");

  // Old active pinned slot stays alive and functional after a new version is selected.
  auto old_sel = manager.SelectSession(config, pinned.id, models);
  ExpectTrue(old_sel.has_value(), "Select pinned v1 session");
  auto old_opened = old_sel->create_session({});
  ExpectTrue(old_opened.has_value() && old_opened->session != nullptr &&
                 old_opened->descriptor.provider_id == pinned.id,
             "Pinned v1 opens a real backend");
  ExpectTrue(manager.ActiveSharedBackendCount() == 1, "Pinned v1 slot created");

  CommandAsrProvider pinned_v2 = pinned;
  pinned_v2.args = {"-c", "echo pinned-v2"};
  CoreConfig config_v2 = config;
  config_v2.asr.providers = {primary, pinned_v2};
  auto new_sel = manager.SelectSession(config_v2, pinned.id, models);
  ExpectTrue(new_sel.has_value(), "Select pinned v2 session");
  auto new_opened = new_sel->create_session({});
  ExpectTrue(new_opened.has_value() && new_opened->session != nullptr,
             "Pinned v2 opens its own backend");
  ExpectTrue(manager.ActiveSharedBackendCount() == 2,
             "Old pinned slot stays retained while the new version slot exists");
  ExpectTrue(FinishBatchSessionText(*old_opened) == "pinned-v1",
             "Retained in-flight pinned session keeps its old backend");
  ExpectTrue(FinishBatchSessionText(*new_opened) == "pinned-v2",
             "New pinned version uses its new backend");

  old_sel = vinput::UnexpectedError("");
  ExpectTrue(manager.ActiveSharedBackendCount() == 1,
             "Releasing the old pinned owner drops only the old slot");
  new_sel = vinput::UnexpectedError("");
  ExpectTrue(manager.ActiveSharedBackendCount() == 0,
             "Releasing the new pinned owner empties the cache");

  // Normal (non-pinned) version invalidation through the async reload worker.
  CommandAsrProvider primary_v2 = primary;
  primary_v2.args = {"-c", "echo primary-v2"};
  CoreConfig normal_v2 = config;
  normal_v2.asr.providers = {primary_v2, pinned};
  normal_v2.asr.activeProvider = primary_v2.id;
  ExpectTrue(manager.SynchronizeBackend(normal_v2, &error), "Queue normal backend version reload");
  bool applied = false;
  for (int i = 0; i < 1000 && !applied; ++i) {
    const auto snapshot = manager.GetReloadSnapshot();
    applied = !snapshot.reload_in_progress &&
              snapshot.effective_signature == snapshot.target_signature &&
              !snapshot.effective_signature.empty();
    if (!applied) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  ExpectTrue(applied, "Normal version reload applies asynchronously");
  auto normal_opened = manager.OpenSession({});
  ExpectTrue(normal_opened.has_value() && normal_opened->session != nullptr,
             "Open normal session after reload");
  ExpectTrue(FinishBatchSessionText(*normal_opened) == "primary-v2",
             "Normal OpenSession uses the reloaded backend version");
}

void TestHotwordFingerprintSparseOversizedFileIsMetadataOnly() {
  using vinput::daemon::asr::RecognitionSessionManager;
  const vinput::test::ScopedXdgConfigDir config_dir("vinput_test_hotword_sparse");
  const vinput::test::ScopedXdgConfigDir data_dir("vinput_test_hotword_sparse_data",
                                                  "XDG_DATA_HOME");
  const auto temp = vinput::file::ScopedTempDir::Create();
  ExpectTrue(temp != nullptr, "Create hotword temp directory");
  const std::filesystem::path hotwords = temp->Path() / "sparse.txt";
  ExpectTrue(vinput::file::AtomicWriteTextFile(hotwords, "a").has_value(),
             "Create sparse hotword base");
  std::error_code ec;
  std::filesystem::resize_file(hotwords, 2ULL * 1024 * 1024, ec);
  ExpectTrue(!ec, "Create sparse oversized hotword file");

  LocalAsrProvider local;
  local.id = "local.hotword";
  local.model = "model.sherpa.fixture";
  local.hotwordsFile = hotwords.string();
  CoreConfig config;
  config.asr.activeProvider = local.id;
  config.asr.providers = {local};

  RecognitionSessionManager manager;
  std::string error;
  ExpectTrue(manager.SynchronizeBackend(config, &error),
             "Queue reload for sparse oversized hotword file");
  const std::string signature = manager.GetReloadSnapshot().target_signature;
  ExpectTrue(!signature.empty() && signature.size() < 2048,
             "Sparse oversized fingerprint stays bounded");
  ExpectTrue(signature.find(";sha256:") == std::string::npos,
             "Sparse oversized file must not be hashed beyond the 1 MiB cap");
}

void TestHotwordFingerprintConcurrentGrowthBeyondLimitIsBounded() {
  using vinput::daemon::asr::RecognitionSessionManager;
  const vinput::test::ScopedXdgConfigDir config_dir("vinput_test_hotword_growth");
  const vinput::test::ScopedXdgConfigDir data_dir("vinput_test_hotword_growth_data",
                                                  "XDG_DATA_HOME");
  const auto temp = vinput::file::ScopedTempDir::Create();
  ExpectTrue(temp != nullptr, "Create hotword temp directory");
  const std::filesystem::path hotwords = temp->Path() / "growing.txt";
  ExpectTrue(vinput::file::AtomicWriteTextFile(hotwords, "alpha\n").has_value(),
             "Write initial hotwords");

  LocalAsrProvider local;
  local.id = "local.hotword";
  local.model = "model.sherpa.fixture";
  local.hotwordsFile = hotwords.string();
  CoreConfig config;
  config.asr.activeProvider = local.id;
  config.asr.providers = {local};

  RecognitionSessionManager manager;
  std::string error;
  std::atomic<bool> stop{false};
  std::thread grower([&]() {
    std::error_code ec;
    std::size_t size = 4096;
    while (!stop.load()) {
      // Grow past the 1 MiB cap and reset so the bounded reader races a file
      // that exceeds the hotword limit; a huge reserve or unbounded read would
      // over-allocate or exceed the cap here.
      size = (size >= 2ULL * 1024 * 1024) ? 4096 : size + 65536;
      std::filesystem::resize_file(hotwords, size, ec);
    }
  });

  for (int i = 0; i < 150; ++i) {
    ExpectTrue(manager.SynchronizeBackend(config, &error),
               "Queue reload while the hotword file grows past the cap");
    const auto snapshot = manager.GetReloadSnapshot();
    ExpectTrue(!snapshot.target_signature.empty(),
               "Signature stays populated under concurrent growth");
    ExpectTrue(snapshot.target_signature.size() < 2048,
               "Signature stays bounded when growth exceeds the cap");
  }
  stop.store(true);
  grower.join();

  std::error_code ec;
  std::filesystem::resize_file(hotwords, 2ULL * 1024 * 1024, ec);
  ExpectTrue(!ec, "Leave the hotword file stably oversized");
  ExpectTrue(manager.SynchronizeBackend(config, &error), "Queue reload for oversized hotword file");
  const std::string signature = manager.GetReloadSnapshot().target_signature;
  ExpectTrue(signature.size() < 2048, "Oversized fingerprint stays bounded");
  ExpectTrue(signature.find(";sha256:") == std::string::npos,
             "Oversized hotword file must not be hashed");
}

void TestHotwordFixInvalidationAndProductionReload() {
  using vinput::daemon::asr::RecognitionSessionManager;
  const vinput::test::ScopedXdgConfigDir config_dir("vinput_test_hotword_fix");
  const vinput::test::ScopedXdgConfigDir data_dir("vinput_test_hotword_fix_data", "XDG_DATA_HOME");
  const auto temp = vinput::file::ScopedTempDir::Create();
  ExpectTrue(temp != nullptr, "Create hotword temp directory");

  // BPE vocabulary with word-boundary-prefixed pieces only.
  const auto vocab_file = temp->Path() / "xasr_bpe.vocab";
  ExpectTrue(vinput::file::AtomicWriteTextFile(vocab_file,
                                               "<unk>\t0\n"
                                               "\xe2\x96\x81\xe4\xbc\x9a\t-4.0\n"  // ▁会
                                               "\xe2\x96\x81\xe8\xaf\x9d\t-4.1\n") // ▁话
                 .has_value(),
             "Write BPE vocabulary fixture");

  ModelInfo model;
  model.family = "transducer";
  model.supports_hotwords = true;
  model.model_config["modeling_unit"] = "bpe";
  model.files["bpe_vocab"] = vocab_file.string();

  const auto hotwords = temp->Path() / "hotwords.txt";
  // Invalid mixed BPE: ▁会 is encodable while ▁龘 is not, so production loading
  // disables hotwords and reports a warning.
  const std::string invalid_content = "\xe2\x96\x81\xe4\xbc\x9a \xe2\x96\x81\xe9\xbe\x98:3\n";
  ExpectTrue(vinput::file::AtomicWriteTextFile(hotwords, invalid_content).has_value(),
             "Write invalid mixed BPE hotwords");
  const auto before = vinput::asr::LoadTransducerHotwordsForModel(model, hotwords.string());
  ExpectTrue(before.has_value(), "Production load accepts an invalid hotword file");
  ExpectTrue(before->hotwords.empty(), "Invalid mixed BPE yields no hotwords");
  ExpectTrue(!before->warnings.empty(), "Invalid mixed BPE yields warnings");

  LocalAsrProvider local;
  local.id = "local.hotword";
  local.model = "model.sherpa.fixture";
  local.hotwordsFile = hotwords.string();
  CoreConfig config;
  config.asr.activeProvider = local.id;
  config.asr.providers = {local};

  RecognitionSessionManager manager;
  std::string error;
  ExpectTrue(manager.SynchronizeBackend(config, &error), "Queue initial hotword reload");
  const std::string invalid_signature = manager.GetReloadSnapshot().target_signature;
  ExpectTrue(!invalid_signature.empty(), "Initial signature must be populated");

  // In-place same-length fix that restores the previous mtime: only content and
  // ctime fingerprinting can detect it.
  std::error_code ec;
  const auto original_mtime = std::filesystem::last_write_time(hotwords, ec);
  ExpectTrue(!ec, "Read original hotword mtime");
  const std::string fixed_content = "\xe2\x96\x81\xe4\xbc\x9a \xe2\x96\x81\xe4\xbc\x9a:3\n";
  ExpectTrue(fixed_content.size() == invalid_content.size(), "Fix must keep the same byte length");
  {
    std::ofstream out(hotwords, std::ios::binary | std::ios::trunc);
    out << fixed_content;
  }
  std::filesystem::last_write_time(hotwords, original_mtime, ec);
  ExpectTrue(!ec, "Restore original hotword mtime");

  // Re-setting the same path and reloading must still change the signature.
  CoreConfig reset_config;
  reset_config.asr.activeProvider = local.id;
  reset_config.asr.providers = {local};
  ExpectTrue(manager.SynchronizeBackend(reset_config, &error),
             "Queue reload after re-setting the same hotword path");
  const std::string fixed_signature = manager.GetReloadSnapshot().target_signature;
  ExpectTrue(fixed_signature != invalid_signature,
             "Same-path hotword fix must change the runtime signature");

  const auto after = vinput::asr::LoadTransducerHotwordsForModel(model, hotwords.string());
  ExpectTrue(after.has_value(), "Production load accepts the fixed hotword file");
  ExpectTrue(!after->hotwords.empty(), "Fixed BPE hotwords load non-empty");
  ExpectTrue(after->warnings.empty(), "Fixed BPE hotwords load without warnings");
}

void TestEmptyCommandRejected() {
  CommandAsrProvider provider;
  provider.id = "test-empty";
  provider.command = "";

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error);
  ExpectTrue(backend == nullptr, "Empty command must fail creation");
  ExpectTrue(!error.empty(), "Error message must be populated on failure");
}

void TestNormalExecution() {
  CommandAsrProvider provider;
  provider.id = "test-batch-echo";
  provider.command = "/bin/sh";
  provider.args = {"-c", "echo 'recognized text from batch'"};
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed: " + error);

  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed: " + error);

  const std::vector<int16_t> pcm = {100, 200, 300};
  ExpectTrue(session->PushAudio(pcm, &error), "PushAudio failed: " + error);
  ExpectTrue(session->Finish(&error), "Finish failed: " + error);

  const auto events = session->PollEvents();
  ExpectTrue(events.size() == 2, "Expected 2 events, got " + std::to_string(events.size()));
  ExpectTrue(events[0].kind == vinput::daemon::asr::RecognitionEventKind::FinalText,
             "First event must be FinalText");
  ExpectTrue(events[0].text == "recognized text from batch", "Text mismatch: " + events[0].text);
  ExpectTrue(events[0].tokens.empty(), "Plain text batch output must have empty tokens");
  ExpectTrue(events[1].kind == vinput::daemon::asr::RecognitionEventKind::Completed,
             "Second event must be Completed");
}

std::vector<vinput::daemon::asr::RecognitionEvent> RunBatchScript(std::string_view provider_id,
                                                                  std::string_view script,
                                                                  bool* finish_ok,
                                                                  std::string* finish_error) {
  CommandAsrProvider provider;
  provider.id = std::string(provider_id);
  provider.command = "/bin/sh";
  provider.args = {"-c", std::string(script)};
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed: " + error);
  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed: " + error);
  *finish_ok = session->Finish(finish_error);
  return session->PollEvents();
}

void TestFinalJsonWithValidTokens() {
  bool ok = false;
  std::string error;
  const auto events = RunBatchScript(
      "test-batch-final-tokens",
      R"(printf '%s\n' '{"type":"final","text":"  hello world  ","tokens":[{"text":" "},{"text":" hello","offset_ms":0},{"text":" world "},{"text":" ","offset_ms":300}]}')",
      &ok, &error);
  ExpectTrue(ok && error.empty(), "Valid final JSON must succeed: " + error);
  ExpectTrue(events.size() == 2, "Expected FinalText and Completed events");
  ExpectTrue(events[0].kind == vinput::daemon::asr::RecognitionEventKind::FinalText,
             "First event must be FinalText");
  ExpectTrue(events[0].text == "hello world", "Trimmed final text mismatch: " + events[0].text);
  ExpectTrue(events[0].tokens.size() == 2, "Edge whitespace tokens must be trimmed");
  ExpectTrue(events[0].tokens[0].text == "hello" && events[0].tokens[0].offset_ms == 0,
             "First token must keep zero offset after leading trim");
  ExpectTrue(events[0].tokens[1].text == " world" && !events[0].tokens[1].offset_ms.has_value(),
             "Second token must preserve leading space and omitted offset_ms");
}

void TestFinalJsonMalformedAndMismatchedTokensFallback() {
  bool ok = false;
  std::string error;
  const auto mismatch_events = RunBatchScript(
      "test-batch-mismatched-tokens",
      R"(printf '%s\n' '{"type":"final","text":"hello world","tokens":[{"text":"hello","offset_ms":0}]}')",
      &ok, &error);
  ExpectTrue(ok && error.empty(), "Mismatched tokens must still preserve final text");
  ExpectTrue(!mismatch_events.empty() &&
                 mismatch_events[0].kind == vinput::daemon::asr::RecognitionEventKind::FinalText &&
                 mismatch_events[0].text == "hello world" && mismatch_events[0].tokens.empty(),
             "Mismatched tokens must be dropped while preserving text");

  const auto bad_type_events = RunBatchScript(
      "test-batch-malformed-tokens",
      R"(printf '%s\n' '{"type":"final","text":"hello","tokens":"not-an-array"}')", &ok, &error);
  ExpectTrue(ok && error.empty(), "Malformed tokens field must preserve final text");
  ExpectTrue(!bad_type_events.empty() &&
                 bad_type_events[0].kind == vinput::daemon::asr::RecognitionEventKind::FinalText &&
                 bad_type_events[0].text == "hello" && bad_type_events[0].tokens.empty(),
             "Malformed tokens must be dropped while preserving text");

  const auto bad_offset_events = RunBatchScript(
      "test-batch-bad-offset",
      R"(printf '%s\n' '{"type":"final","text":"ab","tokens":[{"text":"a","offset_ms":-5},{"text":"b","offset_ms":1.5}]}')",
      &ok, &error);
  ExpectTrue(ok && error.empty(), "Invalid offset_ms must preserve final text and token slices");
  ExpectTrue(!bad_offset_events.empty() && bad_offset_events[0].tokens.size() == 2 &&
                 !bad_offset_events[0].tokens[0].offset_ms.has_value() &&
                 !bad_offset_events[0].tokens[1].offset_ms.has_value(),
             "Negative or fractional offset_ms must be omitted");
}

void TestFinalJsonEmptyTextIsError() {
  bool ok = true;
  std::string error;
  const auto events =
      RunBatchScript("test-batch-empty-final-json",
                     R"(printf '%s\n' '{"type":"final","text":"   "}')", &ok, &error);
  ExpectTrue(!ok && !error.empty(), "Empty trimmed final.text must fail");
  ExpectTrue(!events.empty() && events[0].kind == vinput::daemon::asr::RecognitionEventKind::Error,
             "Empty trimmed final.text must emit Error event");
}

void TestNonFinalJsonFallsBackToPlainText() {
  for (const std::string text :
       {R"({"type":"partial","text":"hello"})", R"({"type":"final","text":123})",
        R"({"type":"final","text":"first"} trailing text)",
        R"({"type":"final","text":"first"}{"type":"final","text":"second"})"}) {
    bool ok = false;
    std::string error;
    const auto events =
        RunBatchScript("test-batch-fallback", "printf '  %s  ' '" + text + "'", &ok, &error);
    ExpectTrue(ok && error.empty(), "Plain-text fallback must succeed: " + text);
    ExpectTrue(events.size() == 2 &&
                   events[0].kind == vinput::daemon::asr::RecognitionEventKind::FinalText &&
                   events[0].text == text && events[0].tokens.empty(),
               "Only a single valid final event may replace the original output: " + text);
  }
}

void TestStderrPipedToNotificationBridge() {
  std::vector<vinput::notify::Notification> received;
  vinput::notify::NotificationBridge bridge([&](const auto& n) { received.push_back(n); });

  CommandAsrProvider provider;
  provider.id = "test-batch-stderr";
  provider.command = "/bin/sh";
  provider.args = {
      "-c",
      "echo '{\"title\": \"Batch Warning\", \"body\": \"Token low\"}' >&2\n"
      "echo 'Verbatim batch notice' >&2\n"
      "echo 'hello batch'\n",
  };
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error, &bridge);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed: " + error);

  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed: " + error);

  ExpectTrue(session->Finish(&error), "Finish failed: " + error);

  const auto events = session->PollEvents();
  ExpectTrue(!events.empty() &&
                 events[0].kind == vinput::daemon::asr::RecognitionEventKind::FinalText,
             "Must produce final text");
  ExpectTrue(events[0].text == "hello batch", "Output mismatch");

  ExpectTrue(received.size() == 2,
             "Expected 2 notifications, got " + std::to_string(received.size()));
  ExpectTrue(received[0].title == "Batch Warning", "JSON notification title mismatch");
  ExpectTrue(received[0].body == "Token low", "JSON notification body mismatch");
  ExpectTrue(received[1].title == "test-batch-stderr",
             "Plain text notification should default title to provider title/id");
  ExpectTrue(received[1].body == "Verbatim batch notice", "Plain text notification body mismatch");
}

void TestBatchStderrAllLinesDelivered() {
  std::vector<vinput::notify::Notification> received;
  vinput::notify::NotificationBridge bridge([&](const auto& n) { received.push_back(n); });

  CommandAsrProvider provider;
  provider.id = "test-batch-flood";
  provider.command = "/bin/sh";
  provider.args = {
      "-c",
      "for i in $(seq 1 25); do echo \"flood line $i\" >&2; done\n"
      "echo 'done text'\n",
  };
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error, &bridge);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed");

  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed");

  ExpectTrue(session->Finish(&error), "Finish failed: " + error);
  ExpectTrue(received.size() == 25,
             "All 25 stderr lines must be delivered without artificial cap, got " +
                 std::to_string(received.size()));
}

void TestCommandFailure() {
  CommandAsrProvider provider;
  provider.id = "test-batch-fail";
  provider.command = "/bin/sh";
  provider.args = {"-c", "exit 42"};
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed");

  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed");

  const bool ok = session->Finish(&error);
  ExpectTrue(!ok, "Finish must fail on exit code != 0");
  ExpectTrue(!error.empty(), "Error message must be set");

  const auto events = session->PollEvents();
  ExpectTrue(events.size() == 2, "Expected Error and Completed events");
  ExpectTrue(events[0].kind == vinput::daemon::asr::RecognitionEventKind::Error,
             "First event must be Error");
  ExpectTrue(events[1].kind == vinput::daemon::asr::RecognitionEventKind::Completed,
             "Second event must be Completed");
}

void TestCommandTimeout() {
  CommandAsrProvider provider;
  provider.id = "test-batch-timeout";
  provider.command = "/bin/sh";
  provider.args = {"-c", "sleep 5"};
  provider.timeoutMs = 100;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed");

  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed");

  const bool ok = session->Finish(&error);
  ExpectTrue(!ok, "Finish must fail on timeout");
  ExpectTrue(!error.empty(), "Error message must be set");

  const auto events = session->PollEvents();
  ExpectTrue(!events.empty() && events[0].kind == vinput::daemon::asr::RecognitionEventKind::Error,
             "First event must be Error");
}

void TestEmptyOutputIsError() {
  CommandAsrProvider provider;
  provider.id = "test-batch-empty-output";
  provider.command = "/bin/sh";
  provider.args = {"-c", "true"};
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed");

  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed");

  const bool ok = session->Finish(&error);
  ExpectTrue(!ok, "Finish must fail on empty output");

  const auto events = session->PollEvents();
  ExpectTrue(!events.empty() && events[0].kind == vinput::daemon::asr::RecognitionEventKind::Error,
             "First event must be Error");
}

void TestCancel() {
  CommandAsrProvider provider;
  provider.id = "test-batch-cancel";
  provider.command = "/bin/sh";
  provider.args = {"-c", "echo 'should not matter'"};
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed");

  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed");

  session->Cancel();
  const auto events = session->PollEvents();
  ExpectTrue(events.size() == 1, "Expected 1 event after cancel");
  ExpectTrue(events[0].kind == vinput::daemon::asr::RecognitionEventKind::Completed,
             "Event must be Completed");

  // Unified Cancel -> Finish contract (Issue #709): a cancelled session must
  // report failure, not silently succeed as a no-op.
  ExpectTrue(!session->Finish(&error), "Finish after cancel must fail");
  ExpectTrue(!error.empty(), "Finish after cancel reports a non-empty error");
}

void TestStderrLocalizedTitleFromCache() {
  const vinput::test::ScopedXdgConfigDir xdg("vinput_test_batch_i18n");
  vinput::test::ScopedXdgConfigDir::WriteLocalI18n(
      R"({"test-batch-localized.title":"Localized Batch ASR"})");

  std::vector<vinput::notify::Notification> received;
  vinput::notify::NotificationBridge bridge([&](const auto& n) { received.push_back(n); });

  CommandAsrProvider provider;
  provider.id = "test-batch-localized";
  provider.command = "/bin/sh";
  provider.args = {"-c", "echo 'plain batch notice' >&2; echo 'ok'"};
  provider.timeoutMs = 5000;

  std::string error;
  auto backend = vinput::daemon::asr::CreateCommandBatchBackend(provider, &error, &bridge);
  ExpectTrue(backend != nullptr, "CreateCommandBatchBackend failed");
  auto session = backend->CreateSession(&error);
  ExpectTrue(session != nullptr, "CreateSession failed");
  ExpectTrue(session->Finish(&error), "Finish failed");
  ExpectTrue(received.size() == 1 && received[0].title == "Localized Batch ASR",
             "Batch stderr notification must use localized provider title");
}

} // namespace

int main() {
  std::cout << "Running command batch tests...\n";
  TestSessionBindings();
  TestHotwordFileChangeInvalidatesRuntimeSignature();
  TestHotwordFingerprintConcurrentMutationIsBounded();
  TestHotwordFingerprintSparseOversizedFileIsMetadataOnly();
  TestHotwordFingerprintConcurrentGrowthBeyondLimitIsBounded();
  TestVersionedRuntimeCacheBoundary();
  TestHotwordFixInvalidationAndProductionReload();
  TestEmptyCommandRejected();
  TestNormalExecution();
  TestFinalJsonWithValidTokens();
  TestFinalJsonMalformedAndMismatchedTokensFallback();
  TestFinalJsonEmptyTextIsError();
  TestNonFinalJsonFallsBackToPlainText();
  TestStderrPipedToNotificationBridge();
  TestBatchStderrAllLinesDelivered();
  TestCommandFailure();
  TestCommandTimeout();
  TestEmptyOutputIsError();
  TestCancel();
  TestStderrLocalizedTitleFromCache();
  std::cout << "All command batch tests passed successfully!\n";
  return 0;
}
