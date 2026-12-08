// SPDX-License-Identifier: MIT
// Chords, progressions and song styles (曲調タイプ). Own implementation:
// does not use the KANTAN Music API.

#ifndef KANPLAY_LM_MUSIC_HPP
#define KANPLAY_LM_MUSIC_HPP

#include "lm_core.hpp"

namespace lm {

enum class Quality : uint8_t { Maj, Min, Dom7, Maj7, Min7, Sus4 };

struct ChordDef {
  int8_t  root;      // semitones above the key tonic (C in the base key)
  Quality quality;
};

static constexpr int kMaxProgLen = 8;

struct Progression {
  const char* name;      // e.g. "I-V-vi-IV"
  uint8_t     length;    // 4 or 8 bars, one chord per bar
  ChordDef    chords[kMaxProgLen];
};

// A chord ready for pitch resolution.
struct Chord {
  int8_t  root = 0;          // pitch class relative to the key tonic
  Quality quality = Quality::Maj;
  uint8_t ntones = 3;
  int8_t  tones[4] = {0, 4, 7, 0};   // intervals above root
  int8_t  scale[7] = {0, 2, 4, 5, 7, 9, 11};  // chord scale, pitch classes from tonic

  static Chord make(const ChordDef& def);

  // Chord tone `index` (wraps into octaves) as a MIDI note.
  int chordTone(int base, int index, int octave) const;
  // Chord-scale degree (from the tonic, wraps into octaves) as a MIDI note.
  int scaleTone(int base, int degree, int octave) const;
  // Nearest chord tone to `note` (ties go down).
  int snapToChord(int note) const;
  bool isChordPc(int pc) const;
  // Next chord-scale note above (dir > 0) or below `note` (relative to the
  // key tonic, i.e. before transposing).
  int scaleNeighbor(int note, int dir) const;
};

static constexpr int kStyleCount = 4;
static constexpr int kMaxProgs   = 3;
static constexpr int kMaxPrograms = 6;

struct Style {
  const char* name;
  uint16_t bpm;
  float    swing;        // 0..0.5, delay of odd 16ths in steps
  float    density;      // generic note density bias 0..1
  float    offbeat;      // how easily off-beats / syncopation appear
  float    randomness;   // strength of thinning / adding
  float    roleBreak;    // probability to break the row's usual role
  uint8_t  drumKit;      // GM/GS drum set program on ch10
  uint8_t  upper[kMaxPrograms]; uint8_t nUpper;
  uint8_t  bass[kMaxPrograms];  uint8_t nBass;
  uint8_t  fx[kMaxPrograms];    uint8_t nFx;
  uint8_t  nProgs;
  Progression progs[kMaxProgs];
  uint32_t ledColor;     // 0xBBGGRR for the style button
  float    swing8;       // 0..0.7, delay of the off-beat 8th in steps (jazz swing)
  float    ride;         // chance that a hat clip uses the ride cymbal
  bool     jazzFeel;     // walking bass, ride pattern, hi-hat foot on 2 and 4
  bool     rit;          // the lever pulled down also slows the tempo (ritardando)
  uint8_t  nChordUpper;  // pads, comping and arpeggios use upper[0 .. nChordUpper)
  uint8_t  leadFrom;     // leads use upper[leadFrom .. nUpper)
};

// Tick offset of a 16th inside the beat (0-3) for the style's swing.
int swingOffsetTicks(const Style& st, int stepInBeat);

const Style& style(int index);

// Key name for display. transpose is -5..+6 from C major / A minor.
const char* keyName(int transpose);

} // namespace lm

#endif
