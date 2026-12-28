#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <vector>

#include "daemon/runtime/continuous_caption_gate.h"

#include "config.h"

namespace {
using vinput::daemon::runtime::ContinuousCaptionGate;

void Check(bool ok, int line) {
  if (!ok) {
    std::fprintf(stderr, "Continuous caption check failed at line %d\n", line);
    std::abort();
  }
}

void TestPreRollAndRemainder() {
  ContinuousCaptionGate gate(1.0F);
  std::vector<int16_t> pcm(16000, 0);
  pcm.insert(pcm.end(), 16000, 2000);
  pcm.insert(pcm.end(), 19200, 0);
  pcm.insert(pcm.end(), 16000, -2000);
  pcm.insert(pcm.end(), 19200, 0);
  // Non-aligned drains must retain both partial frames and all post-boundary samples.
  const std::span<const int16_t> input(pcm);
  gate.Append(input.first(17599));
  Check(gate.Take().pcm.empty(), __LINE__);
  gate.Append(input.subspan(17599, 1));
  auto first = gate.Take();
  Check(!first.finished && first.offset_ms == 700 && first.pcm.size() == 6400, __LINE__);
  gate.Append(input.subspan(17600));
  auto tail = gate.Take();
  Check(tail.finished && tail.offset_ms == 1100, __LINE__);
  auto second = gate.Take();
  Check(second.finished && second.offset_ms == 3200, __LINE__);
  first.pcm.insert(first.pcm.end(), tail.pcm.begin(), tail.pcm.end());
  first.pcm.insert(first.pcm.end(), second.pcm.begin(), second.pcm.end());
  Check(first.pcm == std::vector<int16_t>(pcm.begin() + 11200, pcm.end()), __LINE__);
}

void TestResetAndFlush() {
  ContinuousCaptionGate gate(1.0F);
  gate.Append(std::vector<int16_t>(960, 2500));
  gate.Append(std::vector<int16_t>(16000, 0));
  Check(gate.Take().pcm.empty(), __LINE__);
  gate.Reset();
  gate.Append(std::vector<int16_t>(240000 + 8043, 2500));
  const auto first = gate.Take();
  Check(first.finished && first.pcm.size() == 240000, __LINE__);
  const auto last = gate.Take(true);
  Check(last.finished && last.offset_ms == 15000 && last.pcm.size() == 8043, __LINE__);
  Check(!gate.Speaking() && gate.Take().pcm.empty(), __LINE__);
}
} // namespace

int main() {
  TestPreRollAndRemainder();
  TestResetAndFlush();
#if VINPUT_ENABLE_LOCAL_ASR
  ContinuousCaptionGate gate(1.0F);
  Check(gate.LoadSilero(TEST_VAD_PATH), __LINE__);
  gate.Append(std::vector<int16_t>(32000, 0));
  Check(gate.Take().pcm.empty(), __LINE__);
#endif
  return 0;
}
