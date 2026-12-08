// SPDX-License-Identifier: MIT
// KANTAN Play Live Arrange Machine - core types shared by the engine,
// the generator and the hardware glue. Nothing in this header touches
// hardware, so it also builds on a PC (see tools/livemachine_host).

#ifndef KANPLAY_LM_CORE_HPP
#define KANPLAY_LM_CORE_HPP

#include <stdint.h>
#include <stddef.h>

namespace lm {

// ---------------------------------------------------------------------------
// Timing
static constexpr int kPPQN         = 96;
static constexpr int kTicksPerStep = 24;               // 16th note
static constexpr int kSteps        = 16;               // one 4/4 bar
static constexpr int kTicksPerBar  = kTicksPerStep * kSteps;

static constexpr int kMinBpm = 60;
static constexpr int kMaxBpm = 180;

// ---------------------------------------------------------------------------
// Clip grid: 3 rows x 5 columns. Slot index == main button index of the
// hardware (0-4 bottom row, 5-9 middle row, 10-14 top row).
static constexpr int kRows  = 3;
static constexpr int kCols  = 5;
static constexpr int kSlots = kRows * kCols;

enum class Row : uint8_t { Rhythm = 0, Bass = 1, Upper = 2 };
inline Row slotRow(int slot) { return (Row)(slot / kCols); }
inline int slotCol(int slot) { return slot % kCols; }

static constexpr uint8_t kDrumChannel = 9;   // MIDI ch 10
// MIDI channel (0-based) for every slot.
inline uint8_t slotChannel(int slot)
{
  static constexpr uint8_t table[kSlots] = {
    9, 9, 9, 9, 9,       // bottom: rhythm, shared ch10
    5, 6, 7, 8, 10,      // middle: bass, ch6-9, ch11
    0, 1, 2, 3, 4,       // top: upper, ch1-5
  };
  return table[slot];
}

// ---------------------------------------------------------------------------
// Clip data
enum class PitchKind : uint8_t {
  Drum,   // value = absolute GM drum note
  Chord,  // value = chord tone index (0 = root, 1 = 3rd ...), wraps to octaves
  Scale,  // value = degree in the chord scale counted from the key tonic
  ChordScale, // value = degree in the chord scale counted from the chord root
  Approach,   // a half step above (value >= 0) or below the next bar's chord root
};

enum EventFlag : uint8_t {
  EV_SNAP_CHORD = 0x01,   // Scale kind: snap to nearest chord tone on playback
};

struct Event {
  uint8_t   step   = 0;     // 0-15
  uint8_t   len    = 1;     // length in steps (1-16)
  uint8_t   vel    = 100;   // 1-127
  uint8_t   prob   = 255;   // 0-255 (255 = always)
  PitchKind kind   = PitchKind::Drum;
  int8_t    value  = 0;     // see PitchKind
  int8_t    octave = 0;     // octave offset from clip base note
  uint8_t   flags  = 0;
};

enum class ClipType : uint8_t {
  Empty,
  DrumKick,     // kick / snare main (keeps the 1 and 2-4 skeleton)
  DrumSnare,    // snare / clap main (keeps the skeleton)
  DrumHat,      // hi-hat / cymbal main
  Percussion,   // congas, toms ... (role break)
  Bass,
  BassRiff,     // octave-up riff (role break)
  Pad,
  Arp,
  Lead,
  Comp,
  Fx,
};

const char* clipTypeName(ClipType t);

static constexpr int kMaxEvents = 64;

struct Clip {
  ClipType type      = ClipType::Empty;
  uint8_t  channel   = 0;
  uint8_t  program   = 0;     // GM program, resolved from programSlot
  uint8_t  programSlot = 0;   // index into the style's candidate list
  uint8_t  baseNote  = 60;    // pitch of the key tonic at octave 0
  int8_t   rangeLow  = -7;    // solo range in scale degrees around base
  int8_t   rangeHigh = 9;
  uint8_t  count     = 0;
  uint32_t seed      = 0;
  Event    ev[kMaxEvents];

  bool empty() const { return type == ClipType::Empty || count == 0; }
  bool isDrum() const { return channel == kDrumChannel; }
  bool add(const Event& e) {
    if (count >= kMaxEvents) { return false; }
    ev[count++] = e;
    return true;
  }
  void clear() { type = ClipType::Empty; count = 0; }
};

// ---------------------------------------------------------------------------
// Small deterministic PRNG (xorshift32). Used for both generation (seeded
// from the drawing) and playback randomness.
struct Rng {
  uint32_t s;
  explicit Rng(uint32_t seed = 0x12345678u) : s(seed ? seed : 0x9E3779B9u) {}
  uint32_t next() {
    uint32_t x = s;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return s = x;
  }
  float unit() { return (next() >> 8) * (1.0f / 16777216.0f); }   // [0,1)
  int range(int n) { return n > 0 ? (int)(unit() * n) : 0; }      // [0,n)
  bool chance(float p) { return unit() < p; }
};

inline uint32_t hashMix(uint32_t h, uint32_t v)
{
  h ^= v + 0x9E3779B9u + (h << 6) + (h >> 2);
  return h;
}

template <typename T> inline T clampv(T v, T lo, T hi) { return v < lo ? lo : (v > hi ? hi : v); }

// ---------------------------------------------------------------------------
// MIDI output. The engine only talks to this interface.
struct MidiSink {
  virtual ~MidiSink() {}
  virtual void send(uint8_t status, uint8_t d1, uint8_t d2) = 0;
};

} // namespace lm

#endif
