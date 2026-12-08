// SPDX-License-Identifier: MIT
#if defined(KANPLAY_LIVEMACHINE) || defined(LM_HOST_TEST)

#include "lm_engine.hpp"
#include "lm_generator.hpp"

namespace lm {

// Lever thresholds. The lever ramps from 0.5 to 1.0 over a bar while it is
// held, so pushing it brings these in one after another.
static constexpr float kBreakLevel        = -0.85f;
static constexpr float kRitLevel          = -0.6f;
static constexpr float kHatLevel          = 0.4f;    // 16th hats
static constexpr float kDriveLevel        = 0.55f;   // bass drives 8ths on the root
static constexpr float kGhostLevel        = 0.55f;   // ghost snares
static constexpr float kChordAddLevel     = 0.6f;    // one more chord tone
static constexpr float kOctaveDoubleLevel = 0.7f;    // melodies doubled an octave up
static constexpr float kKickPushLevel     = 0.7f;    // kicks on the off-beat 8ths
static constexpr float kCrashLevel        = 0.75f;   // a crash on the next bar head
static constexpr float kFillLevel         = 0.85f;   // snare roll in the last beat
static constexpr float kChordAdd2Level    = 0.85f;   // a second extra chord tone
static constexpr float kOctaveShiftLevel  = 0.92f;   // melodies move up an octave

static constexpr float kRitMin     = 0.75f;          // slowest tempo factor
static constexpr float kRitPerTick = 0.2f / (2 * kTicksPerBar);   // -20 % in two bars
static constexpr float kReroll     = 0.5f;           // share of events re-rolled at randomness 100

// GM drums used by the engine itself
enum : uint8_t { D_KICK = 36, D_SNARE = 38, D_CLOSED_HH = 42, D_LO_TOM = 45, D_MID_TOM = 47,
                 D_HI_MID_TOM = 48, D_CRASH = 49, D_HI_TOM = 50, D_RIDE = 51, D_FLOOR_TOM = 41 };

// A fixed number in [0,1) per clip and event: the same decision every bar.
static inline float hashUnit(uint32_t a, uint32_t b)
{
  uint32_t h = hashMix(hashMix(a, b * 0x9E3779B1u), 0x85EBCA6Bu);
  h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12; h *= 0x297A2D39u; h ^= h >> 15;
  return (h >> 8) * (1.0f / 16777216.0f);
}

static inline int floorDivI(int a, int b) { return (a >= 0) ? a / b : -((-a + b - 1) / b); }
// the chord root folded into F#..F, as Chord::chordTone does
static inline int foldedRoot(const Chord& ch) { return ch.root >= 7 ? ch.root - 12 : ch.root; }

// Jazz piano voicings without the root (the bass has it): 3-5-7-9 style,
// with the 13th on dominants and 6/9 on triads. index wraps into octaves;
// the bottom note stays in [base - 10, base + 2) so the chords move little.
static int jazzVoicing(const Chord& ch, int base, int index)
{
  static constexpr int8_t iv[6][4] = {
    { 4, 7, 9, 14 },    // Maj  -> 6/9
    { 3, 7, 9, 14 },    // Min  -> m6/9
    { 4, 9, 10, 14 },   // Dom7 -> 3 13 b7 9
    { 4, 7, 11, 14 },   // Maj7 -> 3 5 7 9
    { 3, 7, 10, 14 },   // Min7 -> b3 5 b7 9
    { 5, 7, 10, 14 },   // Sus4 -> 4 5 b7 9
  };
  const int8_t* v = iv[(int)ch.quality];
  int low = base + foldedRoot(ch) + v[0];
  while (low < base - 10) { low += 12; }
  while (low >= base + 2) { low -= 12; }
  const int q = floorDivI(index, 4), r = index - q * 4;
  return low + (v[r] - v[0]) + 12 * q;
}

static inline int foldNote(int n)
{
  while (n > 108) { n -= 12; }
  while (n < 24) { n += 12; }
  return n;
}

static inline bool isKickOrSnare(int note)
{
  return note == 35 || note == 36 || note == 37 || note == 38 || note == 39 || note == 40;
}
static inline bool isHat(int note) { return note == 42 || note == 44 || note == 46 || note == 51; }

void Engine::init(MidiSink* sink, int styleIndex)
{
  _sink = sink;
  _style = clampv(styleIndex, 0, kStyleCount - 1);
  const Style& st = style(_style);
  _prog = &st.progs[0];
  _chord = _chordBase = Chord::make(_prog->chords[0]);
  _nextChord = Chord::make(_prog->chords[1 % _prog->length]);
  updateSwing();
  setTempo(st.bpm);
  setupChannels();
}

void Engine::updateSwing()
{
  const Style& st = style(_style);
  _jazz = st.jazzFeel;
  for (int s = 0; s < kSteps; ++s) { _stepTick[s] = s * kTicksPerStep + swingOffsetTicks(st, s & 3); }
}

void Engine::setTempo(int bpm)
{
  _bpm = clampv(bpm, kMinBpm, kMaxBpm);
  updateTickLen();
}

void Engine::updateTickLen()
{
  // microseconds per tick in Q8, slowed down by the ritardando
  const uint64_t perMin = (uint64_t)((float)_bpm * _rit * 256.0f);
  _usPerTickQ8 = (uint32_t)((60000000ull * 256ull * 256ull) / (perMin * kPPQN));
}

void Engine::setupChannels()
{
  if (!_sink) { return; }
  for (int ch = 0; ch < 16; ++ch) {
    _sink->send(0xB0 | ch, 121, 0);      // reset controllers
    _sink->send(0xB0 | ch, 7, 100);      // volume
    _sink->send(0xB0 | ch, 11, 127);     // expression
    _sink->send(0xB0 | ch, 74, 64);      // brightness
    _sink->send(0xB0 | ch, 91, ch == kDrumChannel ? 30 : (ch >= 5 && ch != 9 ? 20 : 45));   // reverb
  }
  _sink->send(0xC0 | kDrumChannel, style(_style).drumKit, 0);
  _lastCC74 = 64; _lastCC11 = 127;
}

void Engine::installPrograms(int slot)
{
  Clip* c = _clip[slot];
  if (!c || !_sink || c->isDrum()) { return; }
  _sink->send(0xC0 | c->channel, c->program, 0);
}

// ---------------------------------------------------------------- commands
void Engine::drainCommands()
{
  Command c;
  while (_cmds.pop(c)) { handle(c); }
}

void Engine::handle(const Command& c)
{
  switch (c.type) {
  case Cmd::Toggle:
    if (c.slot < 0 || c.slot >= kSlots) { break; }
    if (!_clip[c.slot] && !_pendingClip[c.slot]) { break; }
    _toggle[c.slot] = !_toggle[c.slot];
    break;
  case Cmd::ReplaceClip:
    if (c.slot < 0 || c.slot >= kSlots || !c.clip) { break; }
    if (_pendingClip[c.slot]) { _freed.push(_pendingClip[c.slot]); }
    _pendingClip[c.slot] = c.clip;
    _pendingPlay[c.slot] = c.value != 0;
    break;
  case Cmd::SetStyle:
    _pendingStyle = clampv((int)c.value, 0, kStyleCount - 1);
    _pendingBpm = -1;          // the style's tempo wins over an earlier manual change
    break;
  case Cmd::SetTempo:
    _pendingBpm = clampv((int)c.value, kMinBpm, kMaxBpm);
    break;
  case Cmd::SetProg: {
    const Style& st = style(_pendingStyle >= 0 ? _pendingStyle : _style);
    _pendingProg = &st.progs[clampv((int)c.value, 0, st.nProgs - 1)];
    break;
  }
  case Cmd::SetTranspose:
    _pendingTranspose = clampv((int)c.value, -5, 6);
    break;
  case Cmd::SoloStart:
    if (c.slot >= 0 && c.slot < kSlots && (_clip[c.slot] || _pendingClip[c.slot])) {
      _soloPendingStart = c.slot;
      _soloSeed = hashMix((_clip[c.slot] ? _clip[c.slot]->seed : 7u), (uint32_t)_nowUs ^ _abs);
    }
    break;
  case Cmd::SoloStop:
    if (c.slot == _soloSlot || c.slot == _soloPendingStart) {
      if (c.slot == _soloPendingStart) { _soloPendingStart = -1; }
      if (c.slot == _soloSlot) { _soloPendingStop = true; }
    }
    break;
  case Cmd::Start:
    if (!_run) {
      _run = true;
      _abs = 0; _tickInBar = 0; _bar = 0; _progBar = 0;
      _clockValid = false;
    }
    break;
  case Cmd::Stop:
    if (_run) {
      _run = false;
      noteOffAll();
      _solo.stop(); _soloSlot = -1; _soloPendingStart = -1; _soloPendingStop = false;
      _ndelayed = 0;
      _fillBar = false; _crashNext = false;
      if (_rit != 1.0f) { _rit = 1.0f; updateTickLen(); }
    }
    break;
  }
  publish();
}

// ------------------------------------------------------------------ clock
void Engine::process(uint64_t nowUs)
{
  _nowUs = nowUs;
  drainCommands();
  if (!_run) { _clockValid = false; return; }
  uint64_t nowQ8 = nowUs << 8;
  if (!_clockValid) { _nextTickUsQ8 = nowQ8; _clockValid = true; }
  // fell far behind (debugger, flash write ...): resync instead of bursting
  if (nowQ8 > _nextTickUsQ8 + ((uint64_t)50000 << 8)) { _nextTickUsQ8 = nowQ8; }
  int guard = 0;
  while (_nextTickUsQ8 <= nowQ8 && guard++ < 64) {
    tick();
    _nextTickUsQ8 += _usPerTickQ8;
  }
  sendLeverCC(nowUs);
}

void Engine::tick()
{
  if (!_run) { return; }
  serviceNoteOffs();

  // delayed (32nd) notes
  for (int i = 0; i < _ndelayed; ) {
    if ((int32_t)(_abs - _delayed[i].at) >= 0) {
      Delayed d = _delayed[i];
      _delayed[i] = _delayed[--_ndelayed];
      noteOn(d.ch, d.note, d.vel, d.len, d.slot);
    } else { ++i; }
  }

  if (_tickInBar == 0) { barHead(); }

  // ritardando: the lever held down in a style that allows it
  if (style(_style).rit && lever() <= kRitLevel && _rit > kRitMin && (_abs & 7) == 0) {
    _rit = _rit - 8 * kRitPerTick < kRitMin ? kRitMin : _rit - 8 * kRitPerTick;
    updateTickLen();
  }

  // which step fires on this tick (the swing moves the off-beats)
  const int t = (int)_tickInBar;
  int step = -1;
  for (int s = 0; s < kSteps; ++s) { if (_stepTick[s] == t) { step = s; break; } }
  if (step >= 0) {
    // solo start / stop happen on step boundaries
    if (_soloPendingStop) {
      _soloPendingStop = false;
      _solo.stop();
      if (_soloSlot >= 0) { noteOffSlot(_soloSlot); }
      _soloSlot = -1;
    }
    if (_soloPendingStart >= 0) {
      int s = _soloPendingStart;
      _soloPendingStart = -1;
      if (_soloSlot >= 0) { _solo.stop(); noteOffSlot(_soloSlot); }
      Clip* c = _clip[s] ? _clip[s] : _pendingClip[s];
      if (c) {
        noteOffSlot(s);
        _solo.start(*c, _soloSeed);
        _soloSlot = s;
      }
    }
    stepEvents(step);
  }

  ++_abs;
  if (++_tickInBar >= (uint32_t)kTicksPerBar) {
    _tickInBar = 0;
    ++_bar;
    if (++_progBar >= (_prog ? _prog->length : 4)) { _progBar = 0; }
  }
  if ((_abs & 7) == 0) { publish(); }
}

// ---------------------------------------------------------------- bar head
void Engine::applyStyle(int idx)
{
  _style = idx;
  const Style& st = style(idx);
  updateSwing();
  if (!st.rit) { _rit = 1.0f; }
  setTempo(st.bpm);            // a manual tempo posted after the style is applied next
  for (int s = 0; s < kSlots; ++s) {
    if (_clip[s]) { applyStyleProgram(*_clip[s], idx); installPrograms(s); }
    if (_pendingClip[s]) { applyStyleProgram(*_pendingClip[s], idx); }
  }
  if (_sink) { _sink->send(0xC0 | kDrumChannel, st.drumKit, 0); }
  // the style's first progression, from the next progression boundary
  if (!_pendingProg || _pendingProg < &st.progs[0] || _pendingProg >= &st.progs[st.nProgs]) {
    _pendingProg = &st.progs[0];
  }
}

void Engine::barHead()
{
  if (_pendingStyle >= 0) { applyStyle(_pendingStyle); _pendingStyle = -1; }
  if (_pendingBpm >= 0) { setTempo(_pendingBpm); _pendingBpm = -1; }

  if (_progBar == 0) {
    if (_pendingProg) { _prog = _pendingProg; _pendingProg = nullptr; }
    if (_pendingTranspose != 0x7F) {
      if (_pendingTranspose != _transpose) {
        // sustained notes would be in the old key
        for (int s = 0; s < kSlots; ++s) { if (_clip[s] && !_clip[s]->isDrum()) { noteOffSlot(s); } }
      }
      _transpose = _pendingTranspose; _pendingTranspose = 0x7F;
    }
  }
  // a tempo: back to the set tempo once the lever lets go
  if (_rit != 1.0f && !(style(_style).rit && lever() <= kRitLevel)) { _rit = 1.0f; updateTickLen(); }

  const ChordDef& def = _prog->chords[_progBar % _prog->length];
  _chord = _chordBase = Chord::make(def);
  _susActive = false;
  // the next bar's chord (a progression queued for the boundary starts there)
  if (_progBar + 1 >= _prog->length && _pendingProg) { _nextChord = Chord::make(_pendingProg->chords[0]); }
  else { _nextChord = Chord::make(_prog->chords[(_progBar + 1) % _prog->length]); }
  const float rnd = randomness();
  if (rnd > 0 && lever() > kBreakLevel) {
    // randomness: read the chord as a seventh, or delay it with a sus4
    // that resolves in the middle of the bar
    const float u = _rng.unit();
    ChordDef v = def;
    if (u < 0.25f * rnd) {
      if (v.quality == Quality::Maj) { v.quality = (v.root == 7) ? Quality::Dom7 : Quality::Maj7; }
      else if (v.quality == Quality::Min) { v.quality = Quality::Min7; }
      _chord = _chordBase = Chord::make(v);
    } else if (u < 0.45f * rnd && (v.quality == Quality::Maj || v.quality == Quality::Dom7)) {
      v.quality = Quality::Sus4;
      _chord = Chord::make(v);
      _susActive = true;
    }
  }
  // randomness: a fill at the end of the progression, rarely elsewhere
  const int plen = _prog->length;
  _fillBar = rnd > 0 && _rng.chance(_progBar == plen - 1 ? 0.8f * rnd : 0.12f * rnd);
  if (_fillBar) { _fillKind = _rng.range(3); }

  for (int s = 0; s < kSlots; ++s) {
    if (_pendingClip[s]) {
      noteOffSlot(s);
      if (_clip[s]) { _freed.push(_clip[s]); }
      _clip[s] = _pendingClip[s];
      _pendingClip[s] = nullptr;
      if (_pendingPlay[s]) { _playing[s] = true; _toggle[s] = false; }
      _pendingPlay[s] = false;
      installPrograms(s);
    }
    if (_toggle[s]) {
      _toggle[s] = false;
      _playing[s] = !_playing[s] && _clip[s] != nullptr;
      if (!_playing[s]) { noteOffSlot(s); }
      else { installPrograms(s); }
    }
  }
  publish();
}

// ------------------------------------------------------------------- steps
int Engine::resolvePitch(const Clip& c, const Event& e) const
{
  int n;
  switch (e.kind) {
  case PitchKind::Drum:
    return e.value;
  case PitchKind::Chord:
    if (_jazz && (c.type == ClipType::Pad || c.type == ClipType::Comp)) {
      n = jazzVoicing(_chord, c.baseNote, e.value + e.octave * 4);
    } else {
      n = _chord.chordTone(c.baseNote, e.value, e.octave);
    }
    break;
  case PitchKind::ChordScale: {
    int ri = 0;
    for (int i = 0; i < 7; ++i) { if (_chord.scale[i] == _chord.root) { ri = i; } }
    const int deg = ri + e.value, q = floorDivI(deg, 7), r = deg - q * 7;
    n = c.baseNote + _chord.scale[r] + 12 * (q + e.octave) + (_chord.root >= 7 ? -12 : 0);
    break;
  }
  case PitchKind::Approach:
    n = c.baseNote + foldedRoot(_nextChord) + (e.value >= 0 ? 1 : -1) + 12 * e.octave;
    break;
  case PitchKind::Scale:
  default:
    n = _chord.scaleTone(c.baseNote, e.value, e.octave);
    if (e.flags & EV_SNAP_CHORD) { n = _chord.snapToChord(n); }
    break;
  }
  return foldNote(n + _transpose);
}

void Engine::stepEvents(int step)
{
  const float lv = lever();
  const float rnd = randomness();
  const bool breakMode = lv <= kBreakLevel;
  int budget = kMaxNotesPerStep;

  if (step == 8 && _susActive) { _chord = _chordBase; _susActive = false; }   // the sus4 resolves
  const bool fillNow = _fillBar && step >= 12 && !breakMode && lv < kFillLevel;

  if (step == 0 && _crashNext) {
    _crashNext = false;
    int d = playingDrumSlot();
    if (d >= 0 && !breakMode) { noteOn(kDrumChannel, D_CRASH, 100, 4 * kTicksPerStep, (uint8_t)d); --budget; }
  }

  // rhythm row first, then bass, then upper: the cap thins the upper row
  for (int s = 0; s < kSlots && budget > 0; ++s) {
    Clip* c = _clip[s];
    if (!c || !_playing[s] || s == _soloSlot) { continue; }
    const bool melodic = !c->isDrum();
    const bool bassRow = slotRow(s) == Row::Bass;
    const bool line   = melodic && (c->type == ClipType::Lead || c->type == ClipType::Arp ||
                                    c->type == ClipType::Fx || c->type == ClipType::BassRiff);
    const bool chords = melodic && (c->type == ClipType::Pad || c->type == ClipType::Comp);
    const bool drive  = melodic && bassRow && lv >= kDriveLevel && !breakMode;

    int firstStep = kSteps;
    if (breakMode && melodic) {
      if (step != 0) { continue; }
      for (int i = 0; i < c->count; ++i) { if (c->ev[i].step < firstStep) { firstStep = c->ev[i].step; } }
    }

    int top = -1000, topLen = 1, topVel = 0;
    bool own = false;
    for (int i = 0; i < c->count && budget > 0; ++i) {
      const Event& e = c->ev[i];
      int len = e.len;
      if (breakMode && melodic) {
        if (e.step != firstStep) { continue; }
        len = kSteps;                                     // hold through the bar
      } else if (e.step != step) {
        continue;
      }
      int note = resolvePitch(*c, e);
      if (breakMode && c->isDrum() && isKickOrSnare(note)) { continue; }
      if (fillNow && c->isDrum() && isHat(note)) { continue; }   // the fill takes over

      float p = e.prob / 255.0f;
      if (lv > 0) { p = p + lv * (1.0f - p); }
      else if (lv < 0 && p < -lv) { p = 0; }
      // the same decision every bar; the randomness knob re-rolls some
      const float u = (rnd > 0 && _rng.chance(kReroll * rnd)) ? _rng.unit() : hashUnit(c->seed, (uint32_t)i);
      if (u >= p) { continue; }

      if (melodic && !breakMode) {
        if (rnd > 0 && !chords) {
          // passing tone (never on the bar head or the middle of the bar)
          if (step != 0 && step != 8 && _rng.chance(0.3f * rnd)) {
            note = _chord.scaleNeighbor(note - _transpose, _rng.chance(0.5f) ? 1 : -1) + _transpose;
          }
          if (_rng.chance(0.12f * rnd)) { note += (bassRow || note < 72) ? 12 : -12; }
        }
        if (line && !bassRow && lv >= kOctaveShiftLevel) { note += 12; }
        if (drive && len > 2) { len = 2; }
        note = foldNote(note);
      }

      const int vel = clampv((int)(e.vel * (1.0f + 0.1f * lv)), 1, 127);
      const uint32_t lenTicks = (uint32_t)(len * kTicksPerStep - 2);
      noteOn(c->channel, (uint8_t)note, (uint8_t)vel, lenTicks, (uint8_t)s);
      --budget;
      own = true;
      if (line && !bassRow && lv >= kOctaveDoubleLevel && budget > 0 && note + 12 <= 108) {
        noteOn(c->channel, (uint8_t)(note + 12), (uint8_t)clampv(vel * 3 / 4, 1, 127), lenTicks, (uint8_t)s);
        --budget;
      }
      if (chords && e.kind == PitchKind::Chord) {
        int idx = e.value + e.octave * _chord.ntones;
        if (idx > top) { top = idx; topLen = len; topVel = vel; }
      }
    }

    // lever up: thicker chords, one or two more chord tones on top
    if (chords && top > -1000 && lv >= kChordAddLevel && !breakMode) {
      const int extra = lv >= kChordAdd2Level ? 2 : 1;
      for (int k = 1; k <= extra && budget > 0; ++k) {
        Event x; x.kind = PitchKind::Chord; x.value = (int8_t)(top + k); x.octave = 0;
        noteOn(c->channel, (uint8_t)resolvePitch(*c, x), (uint8_t)clampv(topVel * 7 / 8, 1, 127),
               (uint32_t)(topLen * kTicksPerStep - 2), (uint8_t)s);
        --budget;
      }
    }
    // lever up: the bass drives straight 8ths on the chord root (octaves near the top)
    if (drive && !own && (step % 2) == 0 && budget > 0) {
      Event x; x.kind = PitchKind::Chord; x.value = 0;
      x.octave = (lv >= kFillLevel && (step % 4) == 2) ? 1 : 0;
      noteOn(c->channel, (uint8_t)resolvePitch(*c, x), (uint8_t)((step % 4) == 0 ? 96 : 82),
             (uint32_t)(2 * kTicksPerStep - 4), (uint8_t)s);
      --budget;
    }
  }

  if (fillNow) { randomFill(step, budget); }
  leverExtras(step, budget);
  soloStep(step);
}

int Engine::playingDrumSlot() const
{
  for (int s = 0; s < kCols; ++s) {
    if (_clip[s] && _playing[s] && s != _soloSlot && _clip[s]->isDrum()) { return s; }
  }
  return -1;
}

// randomness: a one-beat fill (steps 12-15), then a crash on the next bar head
void Engine::randomFill(int step, int& budget)
{
  if (budget <= 0) { return; }
  const int d = playingDrumSlot();
  if (d < 0) { return; }
  static constexpr uint8_t pat[3][4] = {
    { D_HI_TOM, D_HI_MID_TOM, D_MID_TOM, D_FLOOR_TOM },   // toms down
    { D_SNARE, D_SNARE, D_SNARE, D_SNARE },               // snare 16ths
    { D_SNARE, D_SNARE, D_MID_TOM, D_FLOOR_TOM },         // snare into toms
  };
  const int i = step - 12;
  if (_jazz && step == 15) { return; }   // jazz: a triplet on the last beat (12, 13, 14)
  noteOn(kDrumChannel, pat[_fillKind][i], (uint8_t)(78 + i * 12), 20, (uint8_t)d);
  --budget;
  if (_jazz && step == 14) { _crashNext = true; }
  if (step == 15) {
    if (budget > 0) { noteOn(kDrumChannel, D_KICK, 90, 20, (uint8_t)d); --budget; }
    _crashNext = true;
  }
}

// lever up: 16th hats, ghost snares, off-beat kicks, a crash and, near the
// top, a snare roll fill
void Engine::leverExtras(int step, int& budget)
{
  const float lv = lever();
  if (lv < 0.3f) { _crashArmed = true; }
  if (lv < kHatLevel || budget <= 0) { return; }
  int drumSlot = -1;
  bool hatHere = false, kickHere = false;
  uint8_t hatNote = D_CLOSED_HH;
  for (int s = 0; s < kCols; ++s) {
    Clip* c = _clip[s];
    if (!c || !_playing[s] || s == _soloSlot || !c->isDrum()) { continue; }
    if (drumSlot < 0) { drumSlot = s; }
    for (int i = 0; i < c->count; ++i) {
      const int v = c->ev[i].value;
      if (isHat(v)) {
        if (v == D_RIDE) { hatNote = D_RIDE; }            // keep the ride in jazz
        if (c->ev[i].step == step) { hatHere = true; }
      }
      if (v == D_KICK && c->ev[i].step == step) { kickHere = true; }
    }
  }
  if (drumSlot < 0) { return; }
  const uint8_t ds = (uint8_t)drumSlot;
  // jazz: nothing between the triplet grid (the last 16th of a beat), the
  // ride on 8ths instead of 16ths, ghost snares on the triplet middle
  if (_jazz && (step % 4) == 3) { return; }
  if (!hatHere && !(_jazz && (step & 1))) {
    noteOn(kDrumChannel, hatNote, (uint8_t)(step % 4 == 0 ? 80 : 58 + _rng.range(10)), 20, ds);
    --budget;
  }
  if (lv >= kGhostLevel && (_jazz ? (step == 5 || step == 13) : (step == 3 || step == 11)) && budget > 0) {
    noteOn(kDrumChannel, D_SNARE, (uint8_t)(34 + _rng.range(10)), 10, ds);
    --budget;
  }
  if (lv >= kKickPushLevel && (step == 6 || step == 14) && !kickHere && budget > 0) {
    noteOn(kDrumChannel, D_KICK, 92, 20, ds);
    --budget;
  }
  if (lv >= kCrashLevel && _crashArmed) { _crashArmed = false; _crashNext = true; }
  if (lv >= kFillLevel && step >= 12 && budget > 0) {
    uint8_t v = (uint8_t)clampv(70 + (step - 12) * 14, 1, 127);
    noteOn(kDrumChannel, D_SNARE, v, 10, ds);
    --budget;
    if (step >= 14 && !_jazz && _ndelayed < 16) {
      _delayed[_ndelayed++] = Delayed{ kDrumChannel, D_SNARE, (uint8_t)(v - 8), ds, 10, _abs + 12 };
    }
  }
}

void Engine::soloStep(int step)
{
  if (_soloSlot < 0 || !_solo.active()) { return; }
  Clip* c = _clip[_soloSlot];
  if (!c) { return; }
  SoloNote out[kMaxSoloNotes];
  int n = _solo.nextStep(step, _chord, lever(), out);
  for (int i = 0; i < n; ++i) {
    uint8_t note = out[i].note;
    if (!c->isDrum()) { note = (uint8_t)clampv((int)note + _transpose, 0, 127); }
    if (out[i].offsetTicks == 0) {
      noteOn(c->channel, note, out[i].vel, out[i].lenTicks, (uint8_t)_soloSlot);
    } else if (_ndelayed < 16) {
      _delayed[_ndelayed++] = Delayed{ c->channel, note, out[i].vel, (uint8_t)_soloSlot,
                                       out[i].lenTicks, _abs + out[i].offsetTicks };
    }
  }
}

// ------------------------------------------------------------------ notes
void Engine::noteOn(uint8_t ch, uint8_t note, uint8_t vel, uint32_t lenTicks, uint8_t slot)
{
  if (!_sink) { return; }
  // retrigger: stop the same note on the same channel first
  for (int i = 0; i < _nnotes; ++i) {
    if (_notes[i].ch == ch && _notes[i].note == note) {
      _sink->send(0x90 | ch, note, 0);
      _notes[i] = _notes[--_nnotes];
      break;
    }
  }
  if (_nnotes >= kMaxActiveNotes) {
    // steal the oldest-ending note
    int victim = 0;
    for (int i = 1; i < _nnotes; ++i) { if ((int32_t)(_notes[i].offTick - _notes[victim].offTick) < 0) { victim = i; } }
    _sink->send(0x90 | _notes[victim].ch, _notes[victim].note, 0);
    _notes[victim] = _notes[--_nnotes];
  }
  _sink->send(0x90 | ch, note, vel);
  _notes[_nnotes++] = ActiveNote{ ch, note, slot, _abs + (lenTicks ? lenTicks : 1) };
  if (slot < kSlots) { _noteFlash.fetch_xor(1u << slot, std::memory_order_relaxed); }
}

void Engine::serviceNoteOffs()
{
  for (int i = 0; i < _nnotes; ) {
    if ((int32_t)(_abs - _notes[i].offTick) >= 0) {
      _sink->send(0x90 | _notes[i].ch, _notes[i].note, 0);   // note-on vel 0 = running status friendly
      _notes[i] = _notes[--_nnotes];
    } else { ++i; }
  }
}

void Engine::noteOffSlot(int slot)
{
  for (int i = 0; i < _nnotes; ) {
    if (_notes[i].slot == slot) {
      _sink->send(0x90 | _notes[i].ch, _notes[i].note, 0);
      _notes[i] = _notes[--_nnotes];
    } else { ++i; }
  }
  for (int i = 0; i < _ndelayed; ) {
    if (_delayed[i].slot == slot) { _delayed[i] = _delayed[--_ndelayed]; } else { ++i; }
  }
}

void Engine::noteOffAll()
{
  if (!_sink) { return; }
  for (int i = 0; i < _nnotes; ++i) { _sink->send(0x90 | _notes[i].ch, _notes[i].note, 0); }
  _nnotes = 0;
  for (int ch = 0; ch < 16; ++ch) { _sink->send(0xB0 | ch, 123, 0); }   // All Notes Off
}

// lever -> brightness (CC74) and expression (CC11), on change, <= 30 per second
void Engine::sendLeverCC(uint64_t nowUs)
{
  if (!_sink) { return; }
  float lv = lever();
  int cc74 = clampv(64 + (int)(lv * (lv > 0 ? 63.0f : 50.0f)), 0, 127);
  int cc11 = lv < 0 ? clampv(127 + (int)(lv * 40.0f), 0, 127) : 127;
  if (cc74 == _lastCC74 && cc11 == _lastCC11) { return; }
  if (nowUs - _lastCCUs < 33000) { return; }
  _lastCCUs = nowUs;
  uint16_t chans = 0;
  for (int s = kCols; s < kSlots; ++s) {
    if (_clip[s] && _playing[s] && !_clip[s]->isDrum()) { chans |= (uint16_t)(1u << _clip[s]->channel); }
  }
  for (int ch = 0; ch < 16; ++ch) {
    if (!(chans & (1u << ch))) { continue; }
    if (cc74 != _lastCC74) { _sink->send(0xB0 | ch, 74, (uint8_t)cc74); }
    if (cc11 != _lastCC11) { _sink->send(0xB0 | ch, 11, (uint8_t)cc11); }
  }
  _lastCC74 = cc74; _lastCC11 = cc11;
}

void Engine::publish()
{
  uint32_t playing = 0, pending = 0, filled = 0;
  bool barChange = _pendingStyle >= 0 || _pendingBpm >= 0 || _soloPendingStart >= 0 || _soloPendingStop;
  for (int s = 0; s < kSlots; ++s) {
    const bool on = _playing[s] && _clip[s];
    if (on) { playing |= 1u << s; }
    // the play state changes at the bar head: a toggle, or a new clip that starts it
    if (_toggle[s] || (_pendingClip[s] && _pendingPlay[s] && !on)) { pending |= 1u << s; }
    if (_clip[s] || _pendingClip[s]) { filled |= 1u << s; }
    if (_toggle[s] || _pendingClip[s]) { barChange = true; }
  }
  const bool progChange = _pendingProg != nullptr || _pendingTranspose != 0x7F;
  _changeFlags.store((barChange ? 1u : 0u) | (progChange ? 2u : 0u), std::memory_order_relaxed);
  _progPub.store((uint32_t)(_progBar & 0xFF) | ((uint32_t)(_prog ? _prog->length : 4) << 8), std::memory_order_relaxed);
  _playingMask.store(playing, std::memory_order_relaxed);
  _pendingMask.store(pending, std::memory_order_relaxed);
  _filledMask.store(filled, std::memory_order_relaxed);
  _soloSlotPub.store(_soloSlot >= 0 ? _soloSlot : _soloPendingStart, std::memory_order_relaxed);
  _tickPub.store(_tickInBar, std::memory_order_relaxed);
  _barPub.store(_bar, std::memory_order_relaxed);
  _running.store(_run, std::memory_order_relaxed);
}

} // namespace lm

#endif
