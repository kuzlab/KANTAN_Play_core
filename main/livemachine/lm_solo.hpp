// SPDX-License-Identifier: MIT
// Ad-lib solo while a clip button is held (アドリブソロ). Notes are decided
// one step ahead, from a one-beat motif that is transposed, inverted and
// re-rhythmed, and grows denser and wider the longer the button is held.

#ifndef KANPLAY_LM_SOLO_HPP
#define KANPLAY_LM_SOLO_HPP

#include "lm_core.hpp"
#include "lm_music.hpp"

namespace lm {

struct SoloNote {
  uint8_t note;
  uint8_t vel;
  uint8_t lenTicks;
  uint8_t offsetTicks;   // 0, or 12 for a 32nd note inside the step
};

static constexpr int kMaxSoloNotes = 4;

class Solo {
public:
  void start(const Clip& clip, uint32_t seed);
  void stop() { _active = false; }
  bool active() const { return _active; }

  // Notes for one step. `lever` is -1..1, `stepInBar` 0..15.
  int nextStep(int stepInBar, const Chord& chord, float lever, SoloNote out[kMaxSoloNotes]);

private:
  struct MotifNote { bool on; int8_t deg; uint8_t vel; uint8_t len; };

  void newMotifVariant();
  int stepsHeld() const { return _steps; }
  float intensity() const;

  bool     _active = false;
  Row      _row = Row::Upper;
  bool     _drum = false;
  uint8_t  _base = 60;
  int8_t   _lo = -2, _hi = 11;
  Rng      _rng;
  int      _steps = 0;
  MotifNote _motif[4] = {};
  MotifNote _cur[4] = {};
  int      _shift = 0;       // current transposition of the motif in degrees
  int      _center = 0;
};

} // namespace lm

#endif
