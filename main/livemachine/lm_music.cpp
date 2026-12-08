// SPDX-License-Identifier: MIT
#if defined(KANPLAY_LIVEMACHINE) || defined(LM_HOST_TEST)

#include "lm_music.hpp"

namespace lm {

static inline int floorDiv(int a, int b) { return (a >= 0) ? a / b : -((-a + b - 1) / b); }

const char* clipTypeName(ClipType t)
{
  switch (t) {
  case ClipType::Empty:      return "empty";
  case ClipType::DrumKick:   return "kick";
  case ClipType::DrumSnare:  return "snare";
  case ClipType::DrumHat:    return "hat";
  case ClipType::Percussion: return "perc";
  case ClipType::Bass:       return "bass";
  case ClipType::BassRiff:   return "riff";
  case ClipType::Pad:        return "pad";
  case ClipType::Arp:        return "arp";
  case ClipType::Lead:       return "lead";
  case ClipType::Comp:       return "comp";
  case ClipType::Fx:         return "fx";
  }
  return "?";
}

Chord Chord::make(const ChordDef& def)
{
  Chord c;
  c.root = (int8_t)(((def.root % 12) + 12) % 12);
  c.quality = def.quality;
  switch (def.quality) {
  case Quality::Maj:  c.ntones = 3; c.tones[0] = 0; c.tones[1] = 4; c.tones[2] = 7; break;
  case Quality::Min:  c.ntones = 3; c.tones[0] = 0; c.tones[1] = 3; c.tones[2] = 7; break;
  case Quality::Dom7: c.ntones = 4; c.tones[0] = 0; c.tones[1] = 4; c.tones[2] = 7; c.tones[3] = 10; break;
  case Quality::Maj7: c.ntones = 4; c.tones[0] = 0; c.tones[1] = 4; c.tones[2] = 7; c.tones[3] = 11; break;
  case Quality::Min7: c.ntones = 4; c.tones[0] = 0; c.tones[1] = 3; c.tones[2] = 7; c.tones[3] = 10; break;
  case Quality::Sus4: c.ntones = 3; c.tones[0] = 0; c.tones[1] = 5; c.tones[2] = 7; break;
  }
  // Chord scale: the key's major scale, with every scale note that sits a
  // semitone away from an out-of-key chord tone replaced by that chord tone
  // (e.g. B -> Bb over a bVII chord). Keeps leads from clashing.
  static constexpr int8_t major[7] = {0, 2, 4, 5, 7, 9, 11};
  for (int i = 0; i < 7; ++i) { c.scale[i] = major[i]; }
  for (int t = 0; t < c.ntones; ++t) {
    int pc = (c.root + c.tones[t]) % 12;
    bool in_scale = false;
    for (int i = 0; i < 7; ++i) { if (c.scale[i] == pc) { in_scale = true; break; } }
    if (in_scale) { continue; }
    // Flats (Eb, Bb) lower the scale note above them; sharps (C#, F#, G#)
    // raise the note below. Fallback: whichever neighbour is free.
    const bool flat = (pc == 3 || pc == 10);
    const int prefer = flat ? (pc + 1) % 12 : (pc + 11) % 12;
    const int other  = flat ? (pc + 11) % 12 : (pc + 1) % 12;
    for (int pass = 0; pass < 2; ++pass) {
      int target = pass == 0 ? prefer : other;
      int found = -1;
      for (int i = 0; i < 7; ++i) { if (c.scale[i] == target && !c.isChordPc(target)) { found = i; break; } }
      if (found >= 0) { c.scale[found] = (int8_t)pc; break; }
    }
  }
  // keep ascending order (a replacement never crosses a neighbour, but be safe)
  for (int i = 1; i < 7; ++i) {
    for (int j = i; j > 0 && c.scale[j - 1] > c.scale[j]; --j) {
      int8_t tmp = c.scale[j]; c.scale[j] = c.scale[j - 1]; c.scale[j - 1] = tmp;
    }
  }
  return c;
}

bool Chord::isChordPc(int pc) const
{
  pc = ((pc % 12) + 12) % 12;
  for (int t = 0; t < ntones; ++t) {
    if (((root + tones[t]) % 12) == pc) { return true; }
  }
  return false;
}

int Chord::chordTone(int base, int index, int octave) const
{
  int n = ntones;
  int q = floorDiv(index, n);
  int r = index - q * n;
  // fold the root into F#..F so the voicing stays around the base note
  int rf = (root >= 7) ? root - 12 : root;
  return base + rf + tones[r] + 12 * (octave + q);
}

int Chord::scaleTone(int base, int degree, int octave) const
{
  int q = floorDiv(degree, 7);
  int r = degree - q * 7;
  return base + scale[r] + 12 * (octave + q);
}

int Chord::snapToChord(int note) const
{
  for (int d = 0; d <= 6; ++d) {
    if (isChordPc(note - d)) { return note - d; }
    if (isChordPc(note + d)) { return note + d; }
  }
  return note;
}

int Chord::scaleNeighbor(int note, int dir) const
{
  const int d = dir > 0 ? 1 : -1;
  for (int k = 1; k <= 3; ++k) {
    int n = note + d * k;
    int pc = ((n % 12) + 12) % 12;
    for (int i = 0; i < 7; ++i) { if (scale[i] == pc) { return n; } }
  }
  return note + d * 2;
}

int swingOffsetTicks(const Style& st, int stepInBeat)
{
  const float s16 = st.swing * kTicksPerStep, s8 = st.swing8 * kTicksPerStep;
  switch (stepInBeat & 3) {
  case 1: case 3: return (int)(s16 + 0.5f * s8);
  case 2:         return (int)s8;
  default:        return 0;
  }
}

// ---------------------------------------------------------------------------
// Styles. Values are first guesses, to be tuned on the device.
//   roots: C=0 D=2 E=4 F=5 G=7 A=9 Bb=10
#define CH(r, q) ChordDef{ (int8_t)(r), Quality::q }

static const Style kStyles[kStyleCount] = {
  { "CHILL", 85, 0.25f, 0.45f, 0.30f, 0.15f, 0.08f, 0,
    { 4, 89, 11, 73, 88, 46 }, 6,       // E.Piano, Warm Pad, Vibes, Flute, New Age, Harp
    { 32, 33, 35, 0, 0, 0 }, 3,         // Acoustic, Finger, Fretless
    { 96, 98, 112, 122, 0, 0 }, 4,      // Rain, Crystal, Tinkle Bell, Seashore
    2, {
      { "IVM7-iii7-ii7-V7", 4, { CH(5, Maj7), CH(4, Min7), CH(2, Min7), CH(7, Dom7) } },
      { "ii7-V7-IM7-vi7",   4, { CH(2, Min7), CH(7, Dom7), CH(0, Maj7), CH(9, Min7) } },
      { "", 0, {} },
    },
    0x60A000,     // teal
    0.0f, 0.2f, false, true, 6, 0 },
  { "JAZZ", 132, 0.0f, 0.50f, 0.45f, 0.15f, 0.06f, 32,
    { 0, 4, 11, 26, 65, 59 }, 6,        // Piano, E.Piano, Vibes, Jazz Gt | leads: Vibes, Jazz Gt, Alto Sax, Muted Tp
    { 32, 35, 33, 0, 0, 0 }, 3,         // Acoustic, Fretless, Finger
    { 8, 98, 112, 0, 0, 0 }, 3,         // Celesta, Crystal, Tinkle Bell
    3, {
      { "ii7-V7-IM7-VI7", 4, { CH(2, Min7), CH(7, Dom7), CH(0, Maj7), CH(9, Dom7) } },
      { "IM7-vi7-ii7-V7", 4, { CH(0, Maj7), CH(9, Min7), CH(2, Min7), CH(7, Dom7) } },
      { "Blues",          8, { CH(0, Dom7), CH(5, Dom7), CH(0, Dom7), CH(0, Dom7),
                               CH(5, Dom7), CH(5, Dom7), CH(0, Dom7), CH(7, Dom7) } },
    },
    0x1060FF,     // orange
    0.67f, 0.85f, true, true, 4, 2 },
  { "ROCK", 128, 0.0f, 0.65f, 0.25f, 0.12f, 0.06f, 16,
    { 29, 30, 18, 27, 61, 81 }, 6,      // Overdrive, Distortion, Rock Organ, Clean Gt, Brass, Saw
    { 34, 33, 35, 0, 0, 0 }, 3,         // Pick, Finger, Fretless
    { 120, 55, 119, 0, 0, 0 }, 3,       // Fret Noise, Orch Hit, Reverse Cymbal
    3, {
      { "I-bVII-IV-I", 4, { CH(0, Maj), CH(10, Maj), CH(5, Maj), CH(0, Maj) } },
      { "vi-IV-I-V",   4, { CH(9, Min), CH(5, Maj), CH(0, Maj), CH(7, Maj) } },
      { "I-IV-V-IV",   4, { CH(0, Maj), CH(5, Maj), CH(7, Maj), CH(5, Maj) } },
    },
    0x2020FF,     // red
    0.0f, 0.2f, false, false, 6, 0 },
  { "DANCE", 124, 0.08f, 0.70f, 0.60f, 0.18f, 0.10f, 25,
    { 81, 80, 90, 87, 94, 50 }, 6,      // Saw, Square, Polysynth, Bass&Lead, Halo, Synth Str
    { 38, 39, 87, 0, 0, 0 }, 3,         // Synth Bass 1/2, Bass&Lead
    { 102, 103, 55, 119, 0, 0 }, 4,     // Echoes, Sci-fi, Orch Hit, Reverse Cymbal
    3, {
      { "vi-IV-I-V",   4, { CH(9, Min), CH(5, Maj), CH(0, Maj), CH(7, Maj) } },
      { "i7-VIM7-III-VII", 4, { CH(9, Min7), CH(5, Maj7), CH(0, Maj), CH(7, Maj) } },
      { "i-i-VI-VII",  8, { CH(9, Min), CH(9, Min), CH(9, Min), CH(9, Min),
                            CH(5, Maj), CH(5, Maj), CH(7, Maj), CH(7, Maj) } },
    },
    0xFF40C0,     // purple
    0.0f, 0.15f, false, false, 6, 0 },
};

#undef CH

const Style& style(int index)
{
  if (index < 0 || index >= kStyleCount) { index = 0; }
  return kStyles[index];
}

const char* keyName(int transpose)
{
  static const char* const names[12] = {
    "G / Em", "Ab / Fm", "A / F#m", "Bb / Gm", "B / G#m",
    "C / Am", "Db / Bbm", "D / Bm", "Eb / Cm", "E / C#m", "F / Dm", "F# / D#m",
  };
  int i = clampv(transpose, -5, 6) + 5;
  return names[i];
}

} // namespace lm

#endif
