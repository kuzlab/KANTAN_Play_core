// SPDX-License-Identifier: MIT
#if defined(KANPLAY_LIVEMACHINE) || defined(LM_HOST_TEST)

#include "lm_generator.hpp"

#include <math.h>
#include <initializer_list>

namespace lm {

// GM drum notes
enum : int8_t {
  KICK = 36, RIM = 37, SNARE = 38, CLAP = 39, CLOSED_HH = 42, PEDAL_HH = 44,
  OPEN_HH = 46, CRASH = 49, RIDE = 51, TAMBOURINE = 54, COWBELL = 56,
  HI_BONGO = 60, LO_BONGO = 61, MUTE_CONGA = 62, OPEN_CONGA = 63, LO_CONGA = 64,
  LO_TOM = 45, MID_TOM = 47, HI_TOM = 50, FLOOR_TOM = 41, SHAKER = 70, CLAVES = 75,
};

static inline uint8_t prob8(float p) { return (uint8_t)clampv((int)(p * 255.0f + 0.5f), 1, 255); }
static inline uint8_t vel8(float v) { return (uint8_t)clampv((int)(v + 0.5f), 1, 127); }

static int popcount16(uint16_t v) { int n = 0; while (v) { n += v & 1; v >>= 1; } return n; }

uint32_t makeSeed(const Features& f, int slot, const MicFeatures* mic)
{
  uint32_t h = hashMix(f.hash(), (uint32_t)slot * 2654435761u);
  if (mic && mic->valid) { h = hashMix(h, mic->hash()); }
  return h ? h : 1;
}

void applyStyleProgram(Clip& c, int styleIndex)
{
  const Style& st = style(styleIndex);
  if (c.isDrum()) { c.program = st.drumKit; return; }
  if (c.type == ClipType::Fx) {
    c.program = st.fx[c.programSlot % st.nFx];
  } else if (c.type == ClipType::Bass || c.type == ClipType::BassRiff) {
    c.program = st.bass[c.programSlot % st.nBass];
  } else if (c.type == ClipType::Lead) {
    c.program = st.upper[st.leadFrom + c.programSlot % (st.nUpper - st.leadFrom)];
  } else {
    c.program = st.upper[c.programSlot % st.nChordUpper];
  }
}

// ---------------------------------------------------------------------------
// Decides whether a candidate event is placed. `p` is the rule probability;
// randomness widens it both ways (thinning and adding).
static bool place(Rng& rng, float p, float randomness)
{
  float jitter = (rng.unit() - 0.5f) * 2.0f * randomness;
  return rng.unit() < clampv(p + jitter, 0.0f, 1.0f);
}

struct StepMask {
  uint32_t used[kSteps] = {};   // per step: bit = small id of instrument
  bool test(int s, int id) const { return used[s] & (1u << id); }
  void set(int s, int id) { used[s] |= (1u << id); }
};

// ------------------------------------------------------------------ drums
static void genDrums(const Style& st, const Features& f, Rng& rng, Clip& c, bool percussionOnly)
{
  float meanH = f.meanHeight;
  if (percussionOnly) { c.type = ClipType::Percussion; }
  else if (meanH < 0.38f) { c.type = ClipType::DrumKick; }
  else if (meanH > 0.62f) { c.type = ClipType::DrumHat; }
  else { c.type = ClipType::DrumSnare; }

  const bool useClap = rng.chance(0.35f);
  const bool useRide = rng.chance(st.ride);
  int8_t low, mid, high;
  if (percussionOnly) {
    if (rng.chance(0.5f)) { low = LO_CONGA; mid = MUTE_CONGA; high = OPEN_CONGA; }
    else { low = FLOOR_TOM; mid = LO_TOM; high = HI_TOM; }
  } else {
    low = KICK; mid = useClap ? CLAP : SNARE; high = useRide ? RIDE : CLOSED_HH;
  }
  int8_t inst3[4] = { low, mid, high, PEDAL_HH };

  StepMask mask;
  auto put = [&](int step, int band, float vel, float prob, int len = 1) {
    if (mask.test(step, band)) { return; }
    mask.set(step, band);
    Event e;
    e.step = (uint8_t)step; e.len = (uint8_t)len; e.vel = vel8(vel); e.prob = prob8(prob);
    e.kind = PitchKind::Drum; e.value = inst3[band];
    c.add(e);
  };

  const float densityBias = 0.8f + 0.4f * st.density;

  // skeleton: kick on 1, snare on 2 and 4 (only for kick/snare clips).
  // Jazz: a soft kick on every beat and the hi-hat foot on 2 and 4.
  if (st.jazzFeel && !percussionOnly && (c.type == ClipType::DrumKick || c.type == ClipType::DrumSnare)) {
    if (c.type == ClipType::DrumKick) { for (int s = 0; s < kSteps; s += 4) { put(s, 0, s == 0 ? 70 : 48, 1.0f); } }
    put(4, 3, 80, 1.0f); put(12, 3, 80, 1.0f);
  } else if (c.type == ClipType::DrumKick || c.type == ClipType::DrumSnare) {
    put(0, 0, 112, 1.0f);
    put(4, 1, 105, 1.0f);
    put(12, 1, 108, 1.0f);
    if (c.type == ClipType::DrumKick && st.offbeat > 0.5f) {   // four on the floor
      put(4, 0, 105, 1.0f); put(8, 0, 108, 1.0f); put(12, 0, 105, 1.0f);
    }
  }

  // the drawing: one instrument per column from the column height
  for (int s = 0; s < kSteps; ++s) {
    if (st.jazzFeel && (s & 1)) { continue; }   // jazz: swung 8ths, no 16ths
    float p = 0;
    int band;
    float vel;
    if (f.occupied[s]) {
      p = (0.45f + 0.55f * f.density[s]) * densityBias;
      band = f.height[s] < 0.34f ? 0 : (f.height[s] < 0.67f ? 1 : 2);
      vel = 60.0f + 60.0f * f.speed[s];
    } else if (f.onsetBoost[s] > 0.05f) {
      p = f.onsetBoost[s];
      band = meanH < 0.34f ? 0 : (meanH < 0.67f ? 1 : 2);
      vel = 70.0f + 40.0f * f.speed[s];
    } else {
      continue;
    }
    // metric weight: a continuous stroke fills every column, so the beat
    // position decides what is likely for each instrument
    float w;
    if (band == 0) {        // kick
      w = (s % 4 == 0) ? 1.0f : (s % 2 == 0 ? 0.6f : 0.3f + 0.4f * st.offbeat);
    } else if (band == 1) { // snare / clap
      w = (s == 4 || s == 12) ? 1.0f : (s % 2 == 0 ? 0.35f : 0.25f + 0.3f * st.offbeat);
    } else {                // hats
      w = (s % 2 == 0) ? 1.0f : 0.45f + 0.4f * st.offbeat;
    }
    if (percussionOnly) { w = 0.5f + 0.5f * w; }
    p = p * w + f.onsetBoost[s];
    if (!place(rng, p, st.randomness)) { continue; }
    float playProb = f.density[s] >= 0.5f ? 1.0f : 0.55f + 0.45f * f.density[s];
    // off-beat 16ths sound softer
    if (s & 1) { vel *= 0.85f; }
    if (st.jazzFeel && band == 1) { vel = 38.0f + 34.0f * f.speed[s]; }   // snare comping, soft
    put(s, band, vel, playProb);
  }

  // hat-main clips: keep an 8th (or 16th) bed; jazz: the ride pattern
  if (c.type == ClipType::DrumHat && st.jazzFeel) {
    static constexpr uint8_t ride[6] = { 0, 4, 6, 8, 12, 14 };
    for (int i = 0; i < 6; ++i) {
      int s = ride[i];
      put(s, 2, (s % 4 == 0) ? 82.0f : 62.0f, (s == 6 || s == 14) ? 0.9f : 1.0f);
    }
    put(4, 3, 75, 1.0f); put(12, 3, 75, 1.0f);
  } else if (c.type == ClipType::DrumHat) {
    bool sixteenth = f.jagged > 0.45f || f.fill > 0.8f;
    for (int s = 0; s < kSteps; s += sixteenth ? 1 : 2) {
      float accent = (s % 4 == 0) ? 85.0f : ((s % 2 == 0) ? 70.0f : 55.0f);
      float p = (s % 2 == 0) ? 0.6f + 0.4f * f.fill : 0.4f + 0.4f * f.jagged;
      if (place(rng, p, st.randomness)) { put(s, 2, accent, (s % 2 == 0) ? 1.0f : 0.6f); }
    }
  }

  // jaggedness: ghost notes on off-beats next to drawn columns
  float ghost = f.jagged * (0.3f + 0.7f * st.offbeat);
  for (int s = 1; s < kSteps; s += 2) {
    if (st.jazzFeel && (s & 3) == 3) { continue; }   // jazz: only the triplet middle
    bool near = f.occupied[s - 1] || (s + 1 < kSteps && f.occupied[s + 1]);
    if (!near) { continue; }
    if (rng.chance(ghost * 0.6f)) {
      int band = percussionOnly ? rng.range(3) : (c.type == ClipType::DrumHat ? 2 : 1);
      put(s, band, 42.0f + rng.range(14), 0.5f);
    }
  }

  // crash on the bar head for a strong, fast stroke at the very start
  if (!percussionOnly && f.occupied[0] && f.speed[0] > 0.8f && f.height[0] > 0.8f) {
    Event e; e.step = 0; e.len = 4; e.vel = 100; e.prob = 255; e.kind = PitchKind::Drum; e.value = CRASH;
    c.add(e);
  }
}

// ------------------------------------------------------------------- bass
// Jazz: a walking line, one note per beat. Beats 1-3 follow the chord
// (arpeggio or chord scale), beat 4 is a half step above or below the next
// bar's root. The drawing picks the shape and may add a skip note.
static void genWalkingBass(const Features& f, Rng& rng, Clip& c)
{
  struct Note { PitchKind k; int8_t v; };
  static constexpr Note C0{ PitchKind::Chord, 0 };
  static const Note shapes[5][3] = {
    { C0, { PitchKind::ChordScale, 1 }, { PitchKind::ChordScale, 2 } },    // root, 2nd, 3rd
    { C0, { PitchKind::Chord, 1 }, { PitchKind::Chord, 2 } },              // root, 3rd, 5th
    { C0, { PitchKind::ChordScale, -1 }, { PitchKind::ChordScale, -2 } },  // root, 7th, 6th below
    { C0, { PitchKind::Chord, 2 }, { PitchKind::ChordScale, 5 } },         // root, 5th, 6th
    { C0, { PitchKind::ChordScale, 4 }, { PitchKind::Chord, 1 } },         // root, 5th, 3rd
  };
  // rise of the drawing from its first to its last column (height 1 = top)
  int first = -1, last = -1;
  for (int s = 0; s < kSteps; ++s) { if (f.occupied[s]) { if (first < 0) { first = s; } last = s; } }
  const float rise = (first >= 0 && last > first) ? f.height[last] - f.height[first] : 0.0f;
  int shape;
  if (f.closed > 0.5f) { shape = 3 + rng.range(2); }                     // round
  else if (rise > 0.15f) { shape = rng.range(2); }                        // drawn upwards
  else if (rise < -0.15f) { shape = 2; }                                  // drawn downwards
  else { shape = rng.range(5); }
  for (int b = 0; b < 3; ++b) {
    Event e;
    e.step = (uint8_t)(b * 4); e.len = 4;
    e.vel = vel8((b == 0 ? 98.0f : 86.0f) + 16.0f * f.speed[b * 4]);
    e.prob = 255; e.kind = shapes[shape][b].k; e.value = shapes[shape][b].v; e.octave = 0;
    c.add(e);
  }
  const int8_t side = rng.chance(0.5f) ? 1 : -1;
  if (f.jagged > 0.4f || rng.chance(0.25f)) {
    // skip note: beat 4 on the 5th, the approach on the swung "and"
    Event e;
    e.step = 12; e.len = 2; e.vel = 84; e.prob = 255; e.kind = PitchKind::Chord; e.value = 2;
    c.add(e);
    e.step = 14; e.len = 2; e.vel = 72; e.kind = PitchKind::Approach; e.value = side;
    c.add(e);
  } else {
    Event e;
    e.step = 12; e.len = 4; e.vel = 86; e.prob = 255; e.kind = PitchKind::Approach; e.value = side;
    c.add(e);
  }
}

static void genBass(const Style& st, const Features& f, Rng& rng, Clip& c, bool riff)
{
  c.type = riff ? ClipType::BassRiff : ClipType::Bass;
  c.baseNote = 36;
  c.rangeLow = -3; c.rangeHigh = 10;
  if (st.jazzFeel && !riff) { genWalkingBass(f, rng, c); return; }

  uint16_t hits = (uint16_t)(f.peaks | f.valleys | 1u);
  if (popcount16(hits) < 3) {
    // a flat or straight line: take the densest columns instead
    for (int s = 0; s < kSteps; ++s) {
      if (f.occupied[s] && f.density[s] >= 0.6f && (s % 2 == 0)) { hits |= (uint16_t)(1u << s); }
    }
  }
  for (int s = 0; s < kSteps; ++s) {
    if (!(hits & (1u << s)) && f.onsetBoost[s] > 0.05f && rng.chance(f.onsetBoost[s])) {
      hits |= (uint16_t)(1u << s);
    }
  }
  // off-beat push from jaggedness
  float off = f.jagged * st.offbeat;
  for (int s = 2; s < kSteps; s += 4) {
    if (!(hits & (1u << s)) && rng.chance(off)) { hits |= (uint16_t)(1u << s); }
  }
  if (st.offbeat > 0.5f && f.jagged > 0.5f) {
    for (int s = 3; s < kSteps; s += 8) { if (rng.chance(off * 0.5f)) { hits |= (uint16_t)(1u << s); } }
  }

  const int maxLen = f.straight > 0.7f ? 8 : 4;
  for (int s = 0; s < kSteps; ++s) {
    if (!(hits & (1u << s))) { continue; }
    if (s != 0 && !place(rng, 0.85f + 0.15f * st.density, st.randomness)) { continue; }
    int next = s + 1;
    while (next < kSteps && !(hits & (1u << next))) { ++next; }
    int len = clampv(next - s, 1, maxLen);

    float h = f.occupied[s] ? f.height[s] : f.meanHeight;
    Event e;
    e.step = (uint8_t)s; e.len = (uint8_t)len;
    e.vel = vel8(80.0f + 40.0f * f.speed[s] + ((s % 4 == 0) ? 6.0f : 0.0f));
    e.prob = prob8((s == 0 || (f.valleys & (1u << s))) ? 1.0f : 0.7f + 0.3f * f.density[s]);
    if (riff) {
      int span = 3 + (int)(f.vspan * 7.0f);
      e.kind = PitchKind::Scale;
      e.value = (int8_t)(h * span);
      e.octave = 1;
      if (s % 4 == 0) { e.flags = EV_SNAP_CHORD; }
    } else {
      e.kind = PitchKind::Chord;
      if (s == 0 || h < 0.45f) { e.value = 0; e.octave = 0; }       // root
      else if (h < 0.75f) { e.value = 2; e.octave = 0; }             // fifth
      else { e.value = 0; e.octave = 1; }                            // octave up
    }
    c.add(e);
  }
}

// ------------------------------------------------------------------ upper
enum class UpperKind { Pad, Arp, Lead, Comp, Fx };

static UpperKind chooseUpper(const Features& f, Rng& rng)
{
  float score[5];
  int npeaks = popcount16(f.peaks);
  score[0] = f.straight * (1.0f - f.jagged);                                   // pad
  score[1] = f.closed;                                                         // arp
  score[2] = f.jagged;                                                         // lead
  score[3] = npeaks >= 2 ? clampv(0.35f + 0.1f * npeaks, 0.0f, 0.9f) * (1.0f - 0.5f * f.straight) : 0.0f; // comp
  score[4] = (f.points < 25 || f.fill <= 0.25f) ? 1.0f : 0.0f;                 // sparse -> fx
  float best = -1; for (float s : score) { if (s > best) { best = s; } }
  int cand[5]; int n = 0;
  for (int i = 0; i < 5; ++i) { if (score[i] >= best - 0.08f) { cand[n++] = i; } }
  return (UpperKind)cand[rng.range(n)];
}

static void genUpper(const Style& st, const Features& f, Rng& rng, Clip& c)
{
  UpperKind kind = chooseUpper(f, rng);
  c.baseNote = 60;
  c.rangeLow = -2; c.rangeHigh = 11;

  switch (kind) {
  case UpperKind::Pad: {
    c.type = ClipType::Pad;
    int inv = st.jazzFeel ? 0 : clampv((int)(f.meanHeight * 3.0f), 0, 2);
    int voices = (st.jazzFeel || f.vspan > 0.5f) ? 4 : 3;
    float first = 0, second = 0;
    for (int s = 0; s < 8; ++s) { first += f.density[s]; second += f.density[s + 8]; }
    bool split = f.fill > 0.5f && second > first * 1.2f;
    for (int half = 0; half < (split ? 2 : 1); ++half) {
      for (int v = 0; v < voices; ++v) {
        Event e;
        e.step = (uint8_t)(half * 8); e.len = split ? 8 : 16;
        e.vel = vel8(70.0f + 20.0f * f.speed[half * 8]);
        e.prob = 255; e.kind = PitchKind::Chord; e.value = (int8_t)(inv + v); e.octave = st.jazzFeel ? 0 : -1;
        c.add(e);
      }
    }
    break;
  }
  case UpperKind::Arp: {
    c.type = ClipType::Arp;
    float avgDensity = 0; for (float d : f.density) { avgDensity += d; } avgDensity /= kSteps;
    bool sixteenth = f.fill > 0.6f && avgDensity > 0.35f && !st.jazzFeel;
    int top = f.vspan > 0.5f ? 6 : 3;     // chord tone indices 0..top, up and down
    int seq[16]; int n = 0;
    for (int i = 0; i <= top; ++i) { seq[n++] = i; }
    for (int i = top - 1; i > 0; --i) { seq[n++] = i; }
    int octave = f.meanHeight > 0.6f ? 0 : -1;
    int k = 0;
    for (int s = 0; s < kSteps; s += sixteenth ? 1 : 2) {
      float p = f.occupied[s] ? 0.75f + 0.25f * f.density[s] : 0.55f;
      p += f.onsetBoost[s];
      int idx = seq[k++ % n];
      if (!place(rng, p, st.randomness)) { continue; }
      Event e;
      e.step = (uint8_t)s; e.len = sixteenth ? 1 : 2;
      e.vel = vel8(68.0f + 35.0f * f.speed[s] + ((s % 4 == 0) ? 10.0f : 0.0f));
      e.prob = prob8(f.occupied[s] ? 1.0f : 0.7f);
      e.kind = PitchKind::Chord; e.value = (int8_t)idx; e.octave = (int8_t)octave;
      c.add(e);
    }
    break;
  }
  case UpperKind::Lead: {
    c.type = ClipType::Lead;
    int span = 4 + (int)(f.vspan * 10.0f);
    int lo = (int)((f.meanHeight - 0.5f) * 6.0f) - span / 2;
    c.rangeLow = (int8_t)(lo - 2); c.rangeHigh = (int8_t)(lo + span + 2);
    int s = 0;
    while (s < kSteps) {
      if (!f.occupied[s] && !(f.onsetBoost[s] > 0.05f && rng.chance(f.onsetBoost[s]))) { ++s; continue; }
      int next = s + 1;
      while (next < kSteps && !f.occupied[next]) { ++next; }
      if (st.jazzFeel && (s & 1)) { ++s; continue; }   // jazz: swung 8ths
      // very dense drawings: thin to 8ths on weak positions
      if (f.fill > 0.75f && (s & 1) && !place(rng, 0.5f, st.randomness)) { ++s; continue; }
      Event e;
      e.step = (uint8_t)s; e.len = (uint8_t)clampv(next - s, 1, 4);
      float h = f.occupied[s] ? f.height[s] : f.meanHeight;
      e.vel = vel8(70.0f + 50.0f * f.speed[s]);
      e.prob = prob8((s % 4 == 0) ? 1.0f : 0.65f + 0.35f * f.density[s]);
      e.kind = PitchKind::Scale;
      e.value = (int8_t)(lo + (int)lroundf(h * span));
      e.octave = 0;
      if (s % 4 == 0) { e.flags = EV_SNAP_CHORD; }
      c.add(e);
      s = next;
    }
    break;
  }
  case UpperKind::Comp: {
    c.type = ClipType::Comp;
    if (st.jazzFeel) {
      // comping: short rootless chords on the Charleston (1, and of 2) and
      // the drawing's peaks moved to 8ths, at most four hits
      uint16_t hits = (uint16_t)((1u << 0) | (1u << 6));
      for (int s = 0; s < kSteps; ++s) { if (f.peaks & (1u << s)) { hits |= (uint16_t)(1u << (s & ~1)); } }
      if (f.jagged > 0.4f) { hits |= (uint16_t)(1u << 14); }
      int n = 0;
      for (int s = 0; s < kSteps; ++s) {
        if (!(hits & (1u << s))) { continue; }
        if (++n > 4) { break; }
        const bool off = (s % 4) == 2;
        for (int v = 0; v < 4; ++v) {
          Event e;
          e.step = (uint8_t)s; e.len = off ? 1 : 2;
          e.vel = vel8((off ? 82.0f : 70.0f) + 25.0f * f.speed[s]);
          e.prob = prob8(s == 0 || s == 6 ? 1.0f : 0.8f);
          e.kind = PitchKind::Chord; e.value = (int8_t)v; e.octave = 0;
          c.add(e);
        }
      }
      break;
    }
    uint16_t hits = f.peaks;
    if (popcount16(hits) < 2) {
      for (int s = 0; s < kSteps; ++s) { if (f.occupied[s] && f.density[s] > 0.7f) { hits |= (uint16_t)(1u << s); } }
    }
    for (int s = 2; s < kSteps; s += 4) {
      if (rng.chance(st.offbeat * 0.5f)) { hits |= (uint16_t)(1u << s); }
    }
    int len = f.straight > 0.6f ? 2 : 1;
    int inv = clampv((int)(f.meanHeight * 3.0f), 0, 2);
    for (int s = 0; s < kSteps; ++s) {
      if (!(hits & (1u << s))) { continue; }
      if (!place(rng, 0.9f, st.randomness)) { continue; }
      for (int v = 0; v < 3; ++v) {
        Event e;
        e.step = (uint8_t)s; e.len = (uint8_t)len;
        e.vel = vel8(78.0f + 35.0f * f.speed[s]);
        e.prob = prob8((f.peaks & (1u << s)) ? 1.0f : 0.7f);
        e.kind = PitchKind::Chord; e.value = (int8_t)(inv + v); e.octave = 0;
        c.add(e);
      }
    }
    break;
  }
  case UpperKind::Fx: {
    c.type = ClipType::Fx;
    int shots = rng.chance(0.5f) ? 1 : 2;
    int placed = 0;
    // highest peaks first, otherwise the first drawn columns
    for (int pass = 0; pass < 2 && placed < shots; ++pass) {
      for (int s = 0; s < kSteps && placed < shots; ++s) {
        bool ok = pass == 0 ? (f.peaks & (1u << s)) != 0 : f.occupied[s];
        if (!ok) { continue; }
        if (st.jazzFeel && (s & 1)) { continue; }
        bool dup = false;
        for (int i = 0; i < c.count; ++i) { if (c.ev[i].step == s) { dup = true; } }
        if (dup) { continue; }
        Event e;
        e.step = (uint8_t)s; e.len = 6; e.vel = vel8(85.0f + 30.0f * f.speed[s]);
        e.prob = 255; e.kind = PitchKind::Chord; e.value = 0; e.octave = f.occupied[s] && f.height[s] > 0.6f ? 1 : 0;
        c.add(e);
        ++placed;
      }
    }
    if (placed == 0) {
      Event e; e.step = 0; e.len = 8; e.vel = 90; e.prob = 255; e.kind = PitchKind::Chord;
      c.add(e);
    }
    c.programSlot = (uint8_t)rng.range(st.nFx);
    break;
  }
  }
}

// ---------------------------------------------------------------------------
bool generateClip(int slot, int styleIndex, const Features& f, uint32_t seed, Clip& out,
                 bool allowRoleBreak)
{
  out = Clip();
  if (!f.valid) { return false; }
  const Style& st = style(styleIndex);
  Rng rng(seed);
  out.seed = seed;
  out.channel = slotChannel(slot);
  out.programSlot = (uint8_t)rng.range(kMaxPrograms);

  const bool breakRole = rng.chance(st.roleBreak) && allowRoleBreak;
  switch (slotRow(slot)) {
  case Row::Rhythm:
    out.channel = kDrumChannel;
    genDrums(st, f, rng, out, breakRole);
    break;
  case Row::Bass:
    out.programSlot = (uint8_t)rng.range(st.nBass);
    genBass(st, f, rng, out, breakRole);
    break;
  case Row::Upper:
    if (breakRole) {
      out.channel = kDrumChannel;     // percussion on the drum channel
      genDrums(st, f, rng, out, true);
    } else {
      out.programSlot = (uint8_t)rng.range(st.nUpper);
      genUpper(st, f, rng, out);
    }
    break;
  }
  if (out.count == 0) {
    // never hand back a silent clip: fall back to one note on the downbeat
    Event e; e.step = 0; e.len = 4; e.vel = 96;
    if (out.isDrum()) { e.kind = PitchKind::Drum; e.value = KICK; }
    else { e.kind = PitchKind::Chord; e.value = 0; }
    out.add(e);
    if (out.type == ClipType::Empty) { out.type = out.isDrum() ? ClipType::DrumKick : ClipType::Pad; }
  }
  applyStyleProgram(out, styleIndex);
  return true;
}

// ---------------------------------------------------------------------------
bool buildClip(int slot, int styleIndex, const Recipe& r, Clip& out)
{
  if (!r.valid) { out = Clip(); return false; }
  uint32_t seed = hashMix(r.seed, 0x9E3779B9u * (uint32_t)(styleIndex + 1));
  return generateClip(slot, styleIndex, r.f, seed ? seed : 1, out, !r.fixedRole);
}

// ------------------------------------------------------------ default recipes
// Synthetic drawings, in units of the canvas (u: 0 left .. 1 right,
// v: 0 top .. 1 bottom).
namespace {
struct Pen {
  Drawing d;
  uint32_t t = 0;
  void stroke(const float (*uv)[2], int n, int msPerPx = 4)
  {
    d.beginStroke();
    float px = 0, py = 0;
    for (int i = 0; i < n; ++i) {
      float x = uv[i][0] * (kCanvasW - 1), y = uv[i][1] * (kCanvasH - 1);
      if (i > 0) {
        float len = sqrtf((x - px) * (x - px) + (y - py) * (y - py));
        int steps = (int)(len / 4.0f) + 1;
        for (int k = 1; k < steps; ++k) {
          float a = (float)k / steps;
          t += (uint32_t)msPerPx * 4;
          d.addPoint((int)(px + (x - px) * a), (int)(py + (y - py) * a), t);
        }
        t += (uint32_t)msPerPx * 4;
      }
      d.addPoint((int)x, (int)y, t);
      px = x; py = y;
    }
  }
  void zigzag(float v, float amp, int teeth, int ms = 3)
  {
    float uv[33][2]; int n = 0;
    for (int i = 0; i <= teeth && n < 33; ++i) { uv[n][0] = 0.02f + 0.96f * i / teeth; uv[n][1] = v + ((i & 1) ? -amp : amp); ++n; }
    stroke(uv, n, ms);
  }
  void waves(float v, float amp, float periods, int ms = 5)
  {
    float uv[49][2];
    for (int i = 0; i < 49; ++i) { float u = i / 48.0f; uv[i][0] = 0.02f + 0.96f * u; uv[i][1] = v - amp * sinf(u * periods * 6.2831853f); }
    stroke(uv, 49, ms);
  }
  void line(float v0, float v1, int ms = 8)
  {
    const float uv[2][2] = { { 0.02f, v0 }, { 0.98f, v1 } };
    stroke(uv, 2, ms);
  }
  void circle(float cu, float cv, float r, int ms = 5)
  {
    float uv[41][2];
    for (int i = 0; i < 41; ++i) {
      float a = 6.2831853f * i / 40;
      uv[i][0] = cu + r * cosf(a) * (float)kCanvasH / kCanvasW; uv[i][1] = cv + r * sinf(a);
    }
    stroke(uv, 41, ms);
  }
  // dots at the centres of the given 16th columns
  void dots(float v, std::initializer_list<int> steps)
  {
    for (int s : steps) { dot((s + 0.5f) / kSteps - 0.005f, v); }
  }
  void dot(float u, float v)
  {
    const float uv[2][2] = { { u, v }, { u + 0.01f, v + 0.01f } };
    stroke(uv, 2, 10);
  }
};
} // namespace

void makeDefaultRecipe(int slot, Recipe& r)
{
  Pen p;
  switch (slot) {
  // rhythm row: low = kick, middle = snare, high = hats
  case 0:  p.dots(0.86f, { 0, 3, 8, 10 }); break;                       // kick
  case 1:  p.dots(0.52f, { 4, 7, 12, 15 }); break;                      // snare
  case 2:  p.zigzag(0.16f, 0.04f, 16, 2); break;                        // hats
  case 3:  p.dots(0.84f, { 0, 6, 11 }); p.dots(0.60f, { 4, 12 }); break; // kick variation
  case 4:  p.dots(0.18f, { 2, 6, 10, 14 }); break;                      // off-beat hats
  // bass row
  case 5:  p.line(0.60f, 0.55f); break;
  case 6:  p.circle(0.50f, 0.55f, 0.22f); break;
  case 7:  p.zigzag(0.55f, 0.15f, 10); break;
  case 8:  p.waves(0.50f, 0.28f, 3.0f); break;
  case 9:  p.dot(0.20f, 0.60f); p.dot(0.45f, 0.40f); p.dot(0.80f, 0.55f); break;
  // upper row: line = pad, circle = arpeggio, zigzag = comping, waves = lead, dots = fx
  case 10: p.line(0.45f, 0.40f); break;
  case 11: p.circle(0.50f, 0.40f, 0.22f); break;
  case 12: p.zigzag(0.40f, 0.18f, 16); break;
  case 13: p.waves(0.40f, 0.28f, 3.0f); break;
  default: p.dot(0.25f, 0.20f); p.dot(0.75f, 0.15f); break;
  }
  extractFeatures(p.d, r.f);
  r.seed = makeSeed(r.f, slot, nullptr);
  r.valid = r.f.valid;
  r.fixedRole = true;
}

} // namespace lm

#endif
