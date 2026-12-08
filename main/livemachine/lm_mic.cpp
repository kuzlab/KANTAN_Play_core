// SPDX-License-Identifier: MIT
#if defined(KANPLAY_LIVEMACHINE) || defined(LM_HOST_TEST)

#include "lm_mic.hpp"

#include <math.h>

namespace lm {

void MicAnalyzer::feed(const float* x, int n, int sampleRate, uint32_t bar, uint32_t tickInBar)
{
  if (!enabled()) { return; }
  const int frameLen = sampleRate / 100;   // 10 ms
  for (int i = 0; i < n; ++i) {
    float v = x[i];
    float hp = v - _prev;                  // first difference: crude high band
    _prev = v;
    _frameE += v * v;
    _frameHp += hp * hp;
    if (++_frameN < frameLen) { continue; }

    float e = _frameE / (float)_frameN;
    float ehp = _frameHp / (float)_frameN;
    _frameE = _frameHp = 0; _frameN = 0;

    float rms = sqrtf(e);
    _level = clampv(rms * 6.0f, 0.0f, 1.0f);
    // ~2 bars at moderate tempo is a few seconds: tau ~ 3 s at 100 frames/s
    _slowRms += (rms - _slowRms) * 0.0033f;
    if (e > 1e-7f) {
      float b = clampv(ehp / (2.0f * e), 0.0f, 1.0f);
      _bright += (b - _bright) * 0.01f;
    }

    // onset: energy jumps well above the recent average and above the floor
    float ratio = 1.8f + 2.5f * (1.0f - _sensitivity);
    float floor = 2e-5f + 4e-4f * (1.0f - _sensitivity);
    if (_refractory > 0) { --_refractory; }
    else if (e > floor && e > _avgE * ratio) {
      // snap the current position to the nearest step
      int step = (int)((tickInBar + kTicksPerStep / 2) / kTicksPerStep);
      uint32_t b = bar;
      if (step >= kSteps) { step = 0; ++b; }
      uint32_t h = _onsetHead.load(std::memory_order_relaxed);
      _onsets[h % kOnsets] = Onset{ b, (uint8_t)step };
      _onsetHead.store(h + 1, std::memory_order_release);
      _refractory = 8;   // 80 ms
    }
    _avgE += (e - _avgE) * 0.2f;   // ~50 ms
  }
}

void MicAnalyzer::snapshot(MicFeatures& out, uint32_t currentBar) const
{
  out = MicFeatures();
  if (!enabled()) { return; }
  uint32_t head = _onsetHead.load(std::memory_order_acquire);
  int count = 0;
  float hist[kSteps] = {};
  for (int i = 0; i < kOnsets && i < (int)head; ++i) {
    const Onset& o = _onsets[(head - 1 - i) % kOnsets];
    if (currentBar >= 2 && o.bar + 2 < currentBar) { break; }    // older than two bars
    hist[o.step % kSteps] += 1.0f;
    ++count;
  }
  float mx = 0;
  for (float h : hist) { if (h > mx) { mx = h; } }
  for (int s = 0; s < kSteps; ++s) { out.onsetHist[s] = mx > 0 ? hist[s] / mx : 0.0f; }
  out.rms = clampv(_slowRms * 8.0f, 0.0f, 1.0f);
  out.brightness = _bright;
  out.onsetCount = clampv(count / 32.0f, 0.0f, 1.0f);
  out.valid = true;
}

} // namespace lm

#endif
