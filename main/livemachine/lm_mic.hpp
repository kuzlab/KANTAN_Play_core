// SPDX-License-Identifier: MIT
// Always-on mic analysis (マイクの常時解析): onsets snapped to the bar grid,
// loudness and brightness over the last two bars. Source independent: it
// is fed raw samples from whatever input is in use.

#ifndef KANPLAY_LM_MIC_HPP
#define KANPLAY_LM_MIC_HPP

#include <atomic>

#include "lm_core.hpp"
#include "lm_features.hpp"

namespace lm {

class MicAnalyzer {
public:
  void setEnabled(bool on) { _enabled.store(on, std::memory_order_relaxed); }
  bool enabled() const { return _enabled.load(std::memory_order_relaxed); }
  // 0..1, higher = more onsets detected
  void setSensitivity(float s) { _sensitivity = clampv(s, 0.0f, 1.0f); }

  // Feed mono float samples (-1..1). `bar` and `tickInBar` give the
  // musical position of the end of this block. Audio thread.
  void feed(const float* x, int n, int sampleRate, uint32_t bar, uint32_t tickInBar);

  // UI thread.
  void snapshot(MicFeatures& out, uint32_t currentBar) const;
  float level() const { return _level; }   // 0..1, for the meter

private:
  struct Onset { uint32_t bar; uint8_t step; };
  static constexpr int kOnsets = 64;

  std::atomic<bool> _enabled{false};
  float _sensitivity = 0.5f;

  // 10 ms frame accumulators
  float _frameE = 0, _frameHp = 0, _prev = 0;
  int   _frameN = 0;

  float _avgE = 0;            // short history for onset detection
  float _slowRms = 0;         // ~2 bar loudness
  float _bright = 0.5f;
  float _level = 0;
  int   _refractory = 0;

  Onset _onsets[kOnsets] = {};
  std::atomic<uint32_t> _onsetHead{0};
};

} // namespace lm

#endif
