// SPDX-License-Identifier: MIT
#if defined(KANPLAY_LIVEMACHINE) || defined(LM_HOST_TEST)

#include "lm_solo.hpp"

namespace lm {

static constexpr int kBuildUpSteps = 3 * kSteps;   // full intensity after ~3 bars

void Solo::start(const Clip& clip, uint32_t seed)
{
  _active = true;
  _drum = clip.isDrum();
  _row = _drum ? Row::Rhythm
       : (clip.type == ClipType::Bass || clip.type == ClipType::BassRiff) ? Row::Bass : Row::Upper;
  _base = clip.baseNote;
  _lo = clip.rangeLow; _hi = clip.rangeHigh;
  if (_hi - _lo < 5) { _hi = (int8_t)(_lo + 7); }
  _rng = Rng(seed ? seed : 1);
  _steps = 0;
  _shift = 0;
  _center = (_row == Row::Bass) ? 2 : (_lo + _hi) / 2;

  // one-beat motif: a short random walk
  int deg = 0;
  for (int i = 0; i < 4; ++i) {
    _motif[i].on = (i == 0) || _rng.chance(0.55f);
    if (i > 0) { deg += _rng.range(5) - 2; }
    _motif[i].deg = (int8_t)deg;
    _motif[i].vel = (uint8_t)(84 + _rng.range(16) + (i == 0 ? 10 : 0));
    _motif[i].len = (uint8_t)(1 + (_rng.chance(0.3f) ? 1 : 0));
  }
  for (int i = 0; i < 4; ++i) { _cur[i] = _motif[i]; }
}

float Solo::intensity() const
{
  float i = (float)_steps / (float)kBuildUpSteps;
  return i > 1.0f ? 1.0f : i;
}

void Solo::newMotifVariant()
{
  for (int i = 0; i < 4; ++i) { _cur[i] = _motif[i]; }
  int r = _rng.range(4);
  if (r == 0) {
    // transpose, reflecting at the range ends
    int d = (1 + _rng.range(3)) * (_rng.chance(0.5f) ? 1 : -1);
    _shift += d;
    int span = (_hi - _lo) / 2;
    if (_shift > span) { _shift = span - (_shift - span); }
    if (_shift < -span) { _shift = -span + (-span - _shift); }
  } else if (r == 1) {
    for (int i = 0; i < 4; ++i) { _cur[i].deg = (int8_t)-_cur[i].deg; }    // inversion
  } else if (r == 2) {
    // rhythm: rotate the on/off pattern, the downbeat stays on
    bool on[4]; for (int i = 0; i < 4; ++i) { on[i] = _cur[i].on; }
    for (int i = 1; i < 4; ++i) { _cur[i].on = on[1 + (i % 3)]; }   // 1<-2, 2<-3, 3<-1
    _cur[0].on = true;
  }
  // r == 3: repeat unchanged
}

int Solo::nextStep(int stepInBar, const Chord& chord, float lever, SoloNote out[kMaxSoloNotes])
{
  if (!_active) { return 0; }
  int n = 0;
  if ((stepInBar % 4) == 0 && _steps > 0) { newMotifVariant(); }

  float I = intensity();
  if (lever > 0) { I += 0.4f * lever; } else { I += 0.3f * lever; }
  I = clampv(I, 0.0f, 1.0f);
  const float up = lever > 0 ? lever : 0.0f;

  const MotifNote& m = _cur[stepInBar % 4];
  bool on = m.on || _rng.chance(0.1f + 0.6f * I);
  if (!m.on && !on) { ++_steps; return 0; }

  const bool strong = (stepInBar % 4) == 0;

  if (_drum) {
    static constexpr int8_t voices[7] = { 38, 50, 48, 47, 45, 43, 41 };
    if (stepInBar == 0) {
      out[n++] = SoloNote{ 36, 118, 20, 0 };       // keep the bar head
      if (I > 0.5f || up > 0.5f) { out[n++] = SoloNote{ 49, 110, 60, 0 }; }
    } else if (strong && _rng.chance(0.3f)) {
      out[n++] = SoloNote{ 36, 100, 20, 0 };
    }
    int idx = clampv((int)(((m.deg + _shift) % 7 + 7) % 7), 0, 6);
    if (I > 0.6f && _rng.chance(0.25f + 0.3f * I)) { idx = 0; }    // snare runs
    uint8_t vel = (uint8_t)clampv((int)m.vel + (int)(20 * I) + (int)(15 * up) + (strong ? 8 : 0), 30, 127);
    if (n < kMaxSoloNotes) { out[n++] = SoloNote{ (uint8_t)voices[idx], vel, 20, 0 }; }
    if (I > 0.55f && _rng.chance(I - 0.4f) && n < kMaxSoloNotes) {
      out[n++] = SoloNote{ (uint8_t)voices[idx], (uint8_t)(vel * 3 / 4), 10, 12 };   // 32nd
    }
    ++_steps;
    return n;
  }

  // melodic: upper or bass
  float widen = 1.0f + 1.5f * I;
  int deg = _center + _shift + (int)(m.deg * widen);
  int lo = _lo, hi = _hi;
  if (_row == Row::Bass && _rng.chance(0.15f + 0.3f * I)) { deg += 7; }     // octave jump
  while (deg > hi) { deg -= 7; }
  while (deg < lo) { deg += 7; }
  int note = chord.scaleTone(_base, deg, 0);
  if (strong) { note = chord.snapToChord(note); }

  int vel = m.vel + (int)(18 * I) + (int)(15 * up);
  if (_row == Row::Bass && strong && I > 0.5f) { vel = 112 + (int)(15 * I); }   // slap accent
  vel = clampv(vel, 30, 127);

  int lenTicks = kTicksPerStep * m.len - 2;
  if (_row == Row::Upper && _rng.chance(0.06f + 0.06f * (1.0f - I))) { lenTicks = kTicksPerStep * 4 - 2; }

  if (_row == Row::Upper && I > 0.6f && _rng.chance(I - 0.45f)) {
    // 32nd pair
    int note2 = chord.scaleTone(_base, deg + (_rng.chance(0.5f) ? 1 : -1), 0);
    out[n++] = SoloNote{ (uint8_t)clampv(note, 0, 127), (uint8_t)vel, 10, 0 };
    out[n++] = SoloNote{ (uint8_t)clampv(note2, 0, 127), (uint8_t)(vel * 7 / 8), 10, 12 };
  } else {
    out[n++] = SoloNote{ (uint8_t)clampv(note, 0, 127), (uint8_t)vel, (uint8_t)clampv(lenTicks, 6, 250), 0 };
  }
  ++_steps;
  return n;
}

} // namespace lm

#endif
