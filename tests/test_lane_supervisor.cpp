#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"
#include "common/utils/unique_fd.h"

#include "daemon/asr/runtime/recognition_contract.h"
#include "daemon/asr/runtime/recognition_session_manager.h"
#include "daemon/audio/mock_audio_input_source.h"
#include "daemon/audio/output_ducker.h"
#include "daemon/runtime/lane_supervisor.h"
#include "daemon/runtime/recognition_pipeline.h"

namespace {

void AssertTrue(bool condition, const char* message, const char* file, int line) {
  if (!condition) {
    std::fprintf(stderr, "Assertion failed: %s at %s:%d\n", message, file, line);
    std::abort();
  }
}

#define TEST_ASSERT(cond) AssertTrue((cond), #cond, __FILE__, __LINE__)

using vinput::daemon::asr::AudioDeliveryMode;
using vinput::daemon::asr::BackendDescriptor;
using vinput::daemon::asr::RecognitionEvent;
using vinput::daemon::asr::RecognitionEventKind;
using vinput::daemon::asr::RecognitionSession;
using vinput::daemon::asr::RecognitionSessionManager;
using vinput::daemon::audio::FakeVolumeAdapter;
using vinput::daemon::audio::MockAudioInputSource;
using vinput::daemon::runtime::LaneSupervisor;
using vinput::daemon::runtime::LaneSupervisorOptions;
using vinput::daemon::runtime::PostprocessRequest;
using vinput::daemon::runtime::RecognitionPipelineResult;

class FakeSession final : public RecognitionSession {
public:
  explicit FakeSession(std::string text) : text_(std::move(text)) {}

  bool PushAudio(std::span<const int16_t> pcm, std::string*) override {
    sample_count_ += pcm.size();
    return true;
  }

  bool Finish(std::string*) override {
    events_.push_back({RecognitionEventKind::FinalText, text_, {}});
    events_.push_back({RecognitionEventKind::Completed, {}, {}});
    return true;
  }

  void Cancel() override { cancelled_ = true; }

  std::vector<RecognitionEvent> PollEvents() override {
    auto out = std::move(events_);
    events_.clear();
    return out;
  }

private:
  std::string text_;
  std::size_t sample_count_ = 0;
  bool cancelled_ = false;
  std::vector<RecognitionEvent> events_;
};

CoreConfig MakeConfig(bool duck) {
  CoreConfig cfg;
  cfg.asr.inputGain = 1.0;
  cfg.asr.normalizeAudio = false;
  cfg.global.duckOutputWhileRecording = duck;
  cfg.global.duckOutputVolume = 0.25;
  return cfg;
}

void TestMultiLaneIsolationAndConcurrentEnqueue() {
  MockAudioInputSource primary_source(15, 16000);
  auto volume_adapter = std::make_shared<FakeVolumeAdapter>(1.0);

  std::mutex sources_mutex;
  std::vector<MockAudioInputSource*> headless_sources;

  std::mutex events_mutex;
  std::vector<std::string> broadcasts;
  std::map<std::string, std::vector<std::string>, std::less<>> unicasts;

  LaneSupervisorOptions opts{
      .load_config = [] { return MakeConfig(/*duck=*/true); },
      .create_asr_session =
          [](const CoreConfig&, BackendDescriptor* desc, std::string*,
             const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            return std::make_unique<FakeSession>("hello");
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            RecognitionPipelineResult res;
            res.payload.commitText = req.text;
            return res;
          },
      .create_headless_capture =
          [&](std::string*) {
            auto src = std::make_unique<MockAudioInputSource>(15, 16000);
            const std::scoped_lock lock(sources_mutex);
            headless_sources.push_back(src.get());
            return src;
          },
      .client_broadcast =
          [&](std::string_view line) {
            const std::scoped_lock lock(events_mutex);
            broadcasts.emplace_back(line);
          },
      .client_send_to =
          [&](std::string_view cid, std::string_view line) {
            const std::scoped_lock lock(events_mutex);
            unicasts[std::string(cid)].emplace_back(line);
            return true;
          },
      .volume_adapter = volume_adapter,
  };

  LaneSupervisor supervisor(&primary_source, nullptr, nullptr, nullptr, std::move(opts));

  // Enqueue commands concurrently from 4 threads (two headless lanes + one IME inject + invalid).
  std::thread t1(
      [&] { supervisor.EnqueueClientLine("client-a", R"({"type":"start","ime":false})"); });
  std::thread t2(
      [&] { supervisor.EnqueueClientLine("client-b", R"({"type":"start","ime":false})"); });
  std::thread t3([&] {
    supervisor.EnqueueClientLine("client-c",
                                 R"({"type":"inject","ime":true,"stage":"partial","text":"live"})");
  });
  std::thread t4([&] { supervisor.EnqueueClientLine("client-d", "not-json"); });
  t1.join();
  t2.join();
  t3.join();
  t4.join();

  supervisor.FlushDeferredActions();
  TEST_ASSERT(supervisor.HeadlessLaneCount() == 2);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("client-a") == vinput::dbus::kStatusStarting);
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("client-b") == vinput::dbus::kStatusStarting);

  // Headless lanes must NOT duck output volume.
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  TEST_ASSERT(volume_adapter->WriteCount() == 0);

  // Push audio to both headless sources and stop them concurrently.
  {
    const std::scoped_lock lock(sources_mutex);
    TEST_ASSERT(headless_sources.size() == 2);
    const std::vector<int16_t> pcm(8500, 0);
    headless_sources[0]->PushSamples(pcm);
    headless_sources[1]->PushSamples(pcm);
  }
  for (int i = 0;
       i < 50 && (supervisor.GetHeadlessLaneStatus("client-a") != vinput::dbus::kStatusRecording ||
                  supervisor.GetHeadlessLaneStatus("client-b") != vinput::dbus::kStatusRecording);
       ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("client-a") == vinput::dbus::kStatusRecording);
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("client-b") == vinput::dbus::kStatusRecording);

  supervisor.EnqueueClientLine("client-a", R"({"type":"stop","ime":false})");
  supervisor.EnqueueClientLine("client-b", R"({"type":"stop","ime":false})");
  for (int i = 0;
       i < 100 && (supervisor.GetHeadlessLaneStatus("client-a") != vinput::dbus::kStatusIdle ||
                   supervisor.GetHeadlessLaneStatus("client-b") != vinput::dbus::kStatusIdle);
       ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("client-a") == vinput::dbus::kStatusIdle);
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("client-b") == vinput::dbus::kStatusIdle);

  {
    const std::scoped_lock lock(events_mutex);
    TEST_ASSERT(!broadcasts.empty());
    TEST_ASSERT(!unicasts["client-a"].empty());
    TEST_ASSERT(!unicasts["client-b"].empty());
  }

  supervisor.ReclaimLane("client-a");
  TEST_ASSERT(supervisor.HeadlessLaneCount() == 1);
  supervisor.Shutdown();
  TEST_ASSERT(supervisor.HeadlessLaneCount() == 0);
}

void TestTranscribeStreamAndAutoReclaim() {
  MockAudioInputSource primary_source(15, 16000);
  auto volume_adapter = std::make_shared<FakeVolumeAdapter>(1.0);

  std::mutex events_mutex;
  std::vector<std::string> stream_events;

  LaneSupervisorOptions opts{
      .load_config = [] { return MakeConfig(/*duck=*/true); },
      .create_asr_session =
          [](const CoreConfig&, BackendDescriptor* desc, std::string*,
             const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            return std::make_unique<FakeSession>("streamed");
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            RecognitionPipelineResult res;
            res.payload.commitText = req.text;
            return res;
          },
      .create_headless_capture = nullptr,
      .client_broadcast = nullptr,
      .client_send_to =
          [&](std::string_view, std::string_view line) {
            const std::scoped_lock lock(events_mutex);
            stream_events.emplace_back(line);
            return true;
          },
      .volume_adapter = volume_adapter,
  };

  LaneSupervisor supervisor(&primary_source, nullptr, nullptr, nullptr, std::move(opts));

  std::array<int, 2> pipe_fds{-1, -1};
  TEST_ASSERT(pipe(pipe_fds.data()) == 0);
  const std::vector<int16_t> pcm(8500, 100);

  const auto res = supervisor.TranscribeStream(pipe_fds[0], "", /*ime=*/false);
  TEST_ASSERT(res.ok);
  TEST_ASSERT(res.payload == "__stream-1__");
  TEST_ASSERT(supervisor.StreamLaneCount() == 1);

  // Pipe capacity is not guaranteed; write from a helper thread after the reader started.
  std::thread writer([&] {
    const auto raw = std::as_bytes(std::span(pcm));
    std::size_t written = 0;
    while (written < raw.size()) {
      const ssize_t n = write(pipe_fds[1], raw.data() + written, raw.size() - written);
      if (n <= 0) {
        break;
      }
      written += static_cast<std::size_t>(n);
    }
    close(pipe_fds[1]);
  });

  for (int i = 0; i < 100 && supervisor.StreamLaneCount() > 0; ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  writer.join();
  TEST_ASSERT(supervisor.StreamLaneCount() == 0);
  TEST_ASSERT(volume_adapter->WriteCount() == 0);

  bool saw_committed = false;
  {
    const std::scoped_lock lock(events_mutex);
    for (const auto& line : stream_events) {
      if (line.find(R"("type":"committed")") != std::string::npos &&
          line.find("streamed") != std::string::npos) {
        saw_committed = true;
      }
    }
  }
  TEST_ASSERT(saw_committed);
}

void TestReloadAsrBackendDelegation() {
  MockAudioInputSource primary_source(15, 16000);
  RecognitionSessionManager manager;
  LaneSupervisorOptions opts{
      .load_config = [] { return MakeConfig(/*duck=*/false); },
      .create_asr_session = nullptr,
      .run_postprocess = nullptr,
      .create_headless_capture = nullptr,
      .client_broadcast = nullptr,
      .client_send_to = nullptr,
      .volume_adapter = nullptr,
  };
  LaneSupervisor supervisor(&primary_source, nullptr, &manager, nullptr, std::move(opts));
  const auto res = supervisor.ReloadAsrBackend();
  TEST_ASSERT(res.ok);
  const auto state = supervisor.GetAsrBackendState();
  TEST_ASSERT(!state.has_effective_backend);
}

bool ContainsBroadcast(const std::vector<std::string>& broadcasts, std::string_view needle) {
  return std::ranges::any_of(broadcasts, [needle](const std::string& line) {
    return line.find(needle) != std::string::npos;
  });
}

void TestImeStreamHandoff() {
  using vinput::file::UniqueFd;
  MockAudioInputSource microphone(15, 16000);
  std::vector<std::string> broadcasts;
  std::vector<std::string> stream_events;
  LaneSupervisorOptions opts;
  opts.load_config = [] { return MakeConfig(false); };
  opts.create_asr_session = [](const CoreConfig&, BackendDescriptor* desc, std::string*,
                               const std::function<void()>&) {
    desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
    return std::make_unique<FakeSession>("stream");
  };
  opts.client_broadcast = [&](std::string_view line) { broadcasts.emplace_back(line); };
  opts.client_send_to = [&](std::string_view, std::string_view line) {
    stream_events.emplace_back(line);
    return true;
  };
  LaneSupervisor supervisor(&microphone, nullptr, nullptr, nullptr, std::move(opts));
  const auto start_stream = [&](UniqueFd& writer, bool ime) {
    std::array<int, 2> fds{};
    TEST_ASSERT(pipe(fds.data()) == 0);
    UniqueFd reader(fds[0]);
    writer.Reset(fds[1]);
    // A single sample makes capture ready without triggering inference on stop.
    TEST_ASSERT(write(writer.Get(), "\x01\x00", 2) == 2);
    return supervisor.TranscribeStream(reader.Release(), "", ime);
  };
  const auto wait_for_status = [&](std::string_view status) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (supervisor.GetStatus() != status && std::chrono::steady_clock::now() < deadline) {
      supervisor.FlushDeferredActions();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    TEST_ASSERT(supervisor.GetStatus() == status);
  };

  UniqueFd background;
  TEST_ASSERT(start_stream(background, false).ok);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(broadcasts.empty());

  UniqueFd writer;
  const auto first = start_stream(writer, true);
  TEST_ASSERT(first.ok);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusStarting);
  TEST_ASSERT(!supervisor.StartRecording().ok);
  TEST_ASSERT(!supervisor.StartCommandRecording("selection").ok);
  UniqueFd other;
  TEST_ASSERT(!start_stream(other, true).ok);
  wait_for_status(vinput::dbus::kStatusRecording);
  TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"recording")"));
  supervisor.EnqueueClientLine("trigger", R"({"type":"start"})");
  supervisor.EnqueueClientLine("trigger",
                               R"({"type":"inject","stage":"partial","text":"unrelated"})");
  supervisor.EnqueueClientLine("trigger",
                               R"({"type":"inject","stage":"final","text":"unrelated-final"})");
  supervisor.FlushDeferredActions();
  TEST_ASSERT(!microphone.IsRecording());
  TEST_ASSERT(ContainsBroadcast(broadcasts, "unrelated"));
  TEST_ASSERT(ContainsBroadcast(broadcasts, "unrelated-final"));
  TEST_ASSERT(!ContainsBroadcast(stream_events, "unrelated"));
  TEST_ASSERT(!ContainsBroadcast(stream_events, "unrelated-final"));
  TEST_ASSERT(supervisor.StopRecording("").ok);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"idle")"));
  TEST_ASSERT(ContainsBroadcast(stream_events, R"("status":"idle")"));

  // Before idle streams are collected, a new microphone capture must already be possible.
  TEST_ASSERT(supervisor.StartRecording().ok);
  TEST_ASSERT(!start_stream(other, true).ok);
  supervisor.ReclaimLane(first.payload);
  TEST_ASSERT(microphone.IsRecording());
  TEST_ASSERT(supervisor.CancelOperation(false).ok);
  TEST_ASSERT(!microphone.IsRecording());

  TEST_ASSERT(start_stream(writer, true).ok);
  TEST_ASSERT(supervisor.CancelOperation(false).ok);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(start_stream(writer, true).ok);
  supervisor.EnqueueClientLine("trigger", R"({"type":"cancel"})");
  supervisor.FlushDeferredActions();
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);

  const auto interrupted = start_stream(writer, true);
  TEST_ASSERT(interrupted.ok);
  supervisor.ReclaimLane(interrupted.payload);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(broadcasts.back().find(R"("status":"idle")") != std::string::npos);

  TEST_ASSERT(start_stream(writer, true).ok);
  writer.Reset();
  wait_for_status(vinput::dbus::kStatusIdle);
  TEST_ASSERT(supervisor.StreamLaneCount() == 1); // Only the background stream remains.
  TEST_ASSERT(supervisor.StartRecording().ok);
}

void TestImeStreamReceiverBroadcastAndConcurrentHeadless() {
  using vinput::file::UniqueFd;
  MockAudioInputSource microphone(15, 16000);
  auto volume_adapter = std::make_shared<FakeVolumeAdapter>(1.0);

  std::mutex sources_mutex;
  std::vector<MockAudioInputSource*> headless_sources;
  std::mutex events_mutex;
  std::vector<std::string> broadcasts;
  std::map<std::string, std::vector<std::string>, std::less<>> unicasts;

  LaneSupervisorOptions opts{
      .load_config = [] { return MakeConfig(/*duck=*/true); },
      .create_asr_session =
          [](const CoreConfig&, BackendDescriptor* desc, std::string*,
             const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            return std::make_unique<FakeSession>("ok");
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            RecognitionPipelineResult res;
            res.payload.commitText =
                req.scene_id == "receiver-scene" ? "receiver-headless" : "stream-ime";
            return res;
          },
      .create_headless_capture =
          [&](std::string*) {
            auto src = std::make_unique<MockAudioInputSource>(15, 16000);
            const std::scoped_lock lock(sources_mutex);
            headless_sources.push_back(src.get());
            return src;
          },
      .client_broadcast =
          [&](std::string_view line) {
            const std::scoped_lock lock(events_mutex);
            broadcasts.emplace_back(line);
          },
      .client_send_to =
          [&](std::string_view cid, std::string_view line) {
            const std::scoped_lock lock(events_mutex);
            unicasts[std::string(cid)].emplace_back(line);
            return true;
          },
      .volume_adapter = volume_adapter,
  };

  LaneSupervisor supervisor(&microphone, nullptr, nullptr, nullptr, std::move(opts));

  std::array<int, 2> fds{};
  TEST_ASSERT(pipe(fds.data()) == 0);
  UniqueFd reader(fds[0]);
  UniqueFd writer(fds[1]);

  const auto stream = supervisor.TranscribeStream(reader.Release(), "", /*ime=*/true);
  TEST_ASSERT(stream.ok);
  TEST_ASSERT(supervisor.StreamLaneCount() == 0); // Runs on primary_lane_.
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusStarting);

  // Start an independent ime=false Receiver session concurrently with the IME FD stream.
  supervisor.EnqueueClientLine("receiver-a", R"({"type":"start","ime":false})");
  supervisor.FlushDeferredActions();
  TEST_ASSERT(supervisor.HeadlessLaneCount() == 1);
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("receiver-a") == vinput::dbus::kStatusStarting);

  const std::vector<int16_t> pcm(8500, 100);
  {
    const std::scoped_lock lock(sources_mutex);
    TEST_ASSERT(headless_sources.size() == 1);
    headless_sources[0]->PushSamples(pcm);
  }
  std::thread pcm_writer([&] {
    const auto raw = std::as_bytes(std::span(pcm));
    std::size_t written = 0;
    while (written < raw.size()) {
      const ssize_t n = write(writer.Get(), raw.data() + written, raw.size() - written);
      if (n <= 0) {
        break;
      }
      written += static_cast<std::size_t>(n);
    }
    writer.Reset();
  });

  for (int i = 0; i < 100 && (supervisor.GetStatus() != vinput::dbus::kStatusIdle ||
                              supervisor.GetHeadlessLaneStatus("receiver-a") !=
                                  vinput::dbus::kStatusRecording);
       ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  pcm_writer.join();

  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("receiver-a") == vinput::dbus::kStatusRecording);
  for (int i = 0; i < 100 && volume_adapter->WriteCount() < 2; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(volume_adapter->WriteCount() >= 2); // Ducked & restored on primary_lane_.

  supervisor.EnqueueClientLine("receiver-a",
                               R"({"type":"stop","ime":false,"scene":"receiver-scene"})");
  for (int i = 0;
       i < 100 && supervisor.GetHeadlessLaneStatus("receiver-a") != vinput::dbus::kStatusIdle;
       ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(supervisor.GetHeadlessLaneStatus("receiver-a") == vinput::dbus::kStatusIdle);

  {
    const std::scoped_lock lock(events_mutex);
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"starting")"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("type":"committed")"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, "stream-ime"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"idle")"));
    TEST_ASSERT(!ContainsBroadcast(broadcasts, "receiver-headless"));

    const auto& stream_lines = unicasts[stream.payload];
    TEST_ASSERT(ContainsBroadcast(stream_lines, "stream-ime"));
    TEST_ASSERT(ContainsBroadcast(stream_lines, R"("status":"idle")"));

    const auto& receiver_lines = unicasts["receiver-a"];
    TEST_ASSERT(ContainsBroadcast(receiver_lines, "receiver-headless"));
    TEST_ASSERT(!ContainsBroadcast(receiver_lines, "stream-ime"));
  }

  TEST_ASSERT(supervisor.StartRecording().ok);
}

void TestPrimaryImeStatusAndClientBroadcastSequence() {
  using vinput::dbus::Status;
  TEST_ASSERT(vinput::dbus::StringToStatus(vinput::dbus::kStatusStarting) == Status::Starting);
  TEST_ASSERT(vinput::dbus::StringToStatus(vinput::dbus::kStatusStopping) == Status::Stopping);
  TEST_ASSERT(std::string_view(vinput::dbus::StatusToString(Status::Starting)) ==
              vinput::dbus::kStatusStarting);
  TEST_ASSERT(std::string_view(vinput::dbus::StatusToString(Status::Stopping)) ==
              vinput::dbus::kStatusStopping);

  MockAudioInputSource primary_source(15, 16000);
  std::mutex events_mutex;
  std::vector<std::string> broadcasts;

  LaneSupervisorOptions opts{
      .load_config = [] { return MakeConfig(/*duck=*/false); },
      .create_asr_session =
          [](const CoreConfig&, BackendDescriptor* desc, std::string*,
             const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            return std::make_unique<FakeSession>("primary-ok");
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            RecognitionPipelineResult res;
            res.payload.commitText = req.text;
            return res;
          },
      .create_headless_capture = nullptr,
      .client_broadcast =
          [&](std::string_view line) {
            const std::scoped_lock lock(events_mutex);
            broadcasts.emplace_back(line);
          },
      .client_send_to = nullptr,
      .volume_adapter = nullptr,
  };

  LaneSupervisor supervisor(&primary_source, nullptr, nullptr, nullptr, std::move(opts));
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(supervisor.StartRecording().ok);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusStarting);

  const std::vector<int16_t> pcm(8500, 0);
  primary_source.PushSamples(pcm);
  for (int i = 0; i < 50 && supervisor.GetStatus() != vinput::dbus::kStatusRecording; ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusRecording);

  TEST_ASSERT(supervisor.StopRecording("").ok);
  for (int i = 0; i < 100 && supervisor.GetStatus() != vinput::dbus::kStatusIdle; ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);

  {
    const std::scoped_lock lock(events_mutex);
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"starting")"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"recording")"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"inferring")"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("type":"committed")"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, "primary-ok"));
    TEST_ASSERT(ContainsBroadcast(broadcasts, R"("status":"idle")"));
  }
}

void TestCrossSessionStaleStopAndCancelProtection() {
  using vinput::file::UniqueFd;
  MockAudioInputSource microphone(15, 16000);
  auto volume_adapter = std::make_shared<FakeVolumeAdapter>(1.0);

  LaneSupervisorOptions opts{
      .load_config = [] { return MakeConfig(/*duck=*/false); },
      .create_asr_session =
          [](const CoreConfig&, BackendDescriptor* desc, std::string*,
             const std::function<void()>&) {
            desc->capabilities.audio_delivery_mode = AudioDeliveryMode::Buffered;
            return std::make_unique<FakeSession>("stale-guard");
          },
      .run_postprocess =
          [](const PostprocessRequest& req, const CoreConfig&, const std::function<void()>&,
             const std::atomic<bool>*) {
            RecognitionPipelineResult res;
            res.payload.commitText = req.text;
            return res;
          },
      .create_headless_capture = nullptr,
      .client_broadcast = nullptr,
      .client_send_to = nullptr,
      .volume_adapter = volume_adapter,
  };

  LaneSupervisor supervisor(&microphone, nullptr, nullptr, nullptr, std::move(opts));
  auto start_stream = [&](UniqueFd& writer_out, bool ime) {
    int fds[2] = {-1, -1};
    TEST_ASSERT(::pipe(fds) == 0);
    writer_out.Reset(fds[1]);
    return supervisor.TranscribeStream(fds[0], "", ime);
  };

  // Keep a background ime=false stream alive throughout all transitions.
  UniqueFd background;
  TEST_ASSERT(start_stream(background, false).ok);
  TEST_ASSERT(supervisor.StreamLaneCount() == 1);

  // 1. mic (A) -> FD stream (B): stale stop/cancel for A must not affect B.
  const auto mic_a = supervisor.StartRecording();
  TEST_ASSERT(mic_a.ok && mic_a.token != 0);
  TEST_ASSERT(supervisor.CancelOperation(false, mic_a.token).ok);
  UniqueFd writer_b;
  const auto fd_b = start_stream(writer_b, true);
  TEST_ASSERT(fd_b.ok && fd_b.token != mic_a.token);
  TEST_ASSERT(!supervisor.StopRecording("", mic_a.token).ok);
  TEST_ASSERT(!supervisor.CancelOperation(false, mic_a.token).ok);
  supervisor.EnqueueClientLine("trigger", std::string{R"({"type":"stop","session_token":)"} +
                                              std::to_string(mic_a.token) + "}");
  supervisor.EnqueueClientLine("trigger", std::string{R"({"type":"cancel","session_token":)"} +
                                              std::to_string(mic_a.token) + "}");
  supervisor.FlushDeferredActions();
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusStarting);
  TEST_ASSERT(supervisor.CurrentToken() == fd_b.token);

  // 2. FD stream (B) -> mic (C) in kStatusRecording: stale stop/cancel for B must not affect C.
  TEST_ASSERT(supervisor.CancelOperation(false, fd_b.token).ok);
  const auto mic_c = supervisor.StartRecording();
  TEST_ASSERT(mic_c.ok && mic_c.token != fd_b.token);
  microphone.PushSamples(std::vector<int16_t>(8500, 0));
  for (int i = 0; i < 50 && supervisor.GetStatus() != vinput::dbus::kStatusRecording; ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusRecording);
  TEST_ASSERT(!supervisor.StopRecording("", fd_b.token).ok);
  TEST_ASSERT(!supervisor.CancelOperation(false, fd_b.token).ok);
  TEST_ASSERT(microphone.IsRecording());
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusRecording);
  TEST_ASSERT(supervisor.CurrentToken() == mic_c.token);

  // 3. mic (C) -> mic (D): stale stop/cancel for C must not affect D.
  TEST_ASSERT(supervisor.CancelOperation(false, mic_c.token).ok);
  const auto mic_d = supervisor.StartRecording();
  TEST_ASSERT(mic_d.ok && mic_d.token != mic_c.token);
  TEST_ASSERT(!supervisor.StopRecording("", mic_c.token).ok);
  TEST_ASSERT(!supervisor.CancelOperation(false, mic_c.token).ok);
  TEST_ASSERT(microphone.IsRecording());

  // 4. Explicit expected_token == 0 still cancels current IME recording D.
  TEST_ASSERT(supervisor.CancelOperation(false, 0).ok);
  TEST_ASSERT(!microphone.IsRecording());
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);

  // 5. FD (E) -> FD (F): closing E must not terminate F; background stream remains untouched.
  UniqueFd writer_e;
  const auto fd_e = start_stream(writer_e, true);
  TEST_ASSERT(fd_e.ok && fd_e.token != 0);
  TEST_ASSERT(supervisor.CancelOperation(false, fd_e.token).ok);
  UniqueFd writer_f;
  const auto fd_f = start_stream(writer_f, true);
  TEST_ASSERT(fd_f.ok && fd_f.token != fd_e.token);
  writer_e.Reset();
  for (int i = 0; i < 10; ++i) {
    supervisor.FlushDeferredActions();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusStarting);
  TEST_ASSERT(supervisor.CurrentToken() == fd_f.token);
  TEST_ASSERT(!supervisor.CancelOperation(false, fd_e.token).ok);
  TEST_ASSERT(supervisor.CancelOperation(false, 0).ok);
  TEST_ASSERT(supervisor.GetStatus() == vinput::dbus::kStatusIdle);
  TEST_ASSERT(supervisor.StreamLaneCount() >= 1);
}

} // namespace

int main() {
  std::printf("Running test_lane_supervisor...\n");
  TestMultiLaneIsolationAndConcurrentEnqueue();
  TestTranscribeStreamAndAutoReclaim();
  TestImeStreamHandoff();
  TestImeStreamReceiverBroadcastAndConcurrentHeadless();
  TestReloadAsrBackendDelegation();
  TestPrimaryImeStatusAndClientBroadcastSequence();
  TestCrossSessionStaleStopAndCancelProtection();
  std::printf("All test_lane_supervisor passed!\n");
  return 0;
}
