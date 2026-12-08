// SPDX-License-Identifier: MIT
#if defined(KANPLAY_LIVEMACHINE) || defined(LM_HOST_TEST)

#include "lm_engine.hpp"
#include "lm_generator.hpp"

namespace lm {

static constexpr float kBreakLevel = -0.85f;
static constexpr float kFillLevel  = 0.85f;
static constexpr float kHatLevel   = 0.4f;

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
  _chord = Chord::make(_prog->chords[0]);
  _swingTicks = (int)(st.swing * kTicksPerStep);
  setTempo(st.bpm);
  setupChannels();
}

void Engine::setTempo(int bpm)
{
  _bpm = clampv(bpm, kMinBpm, kMaxBpm);
  // microseconds per tick in Q8
  _usPerTickQ8 = (uint32_t)((60000000ull * 256ull) / ((uint64_t)_bpm * kPPQN));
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

  // which step fires on this tick (odd steps are delayed by the swing)
  int t = (int)_tickInBar;
  int step = -1;
  if (t % kTicksPerStep == 0 && ((t / kTicksPerStep) & 1) == 0) { step = t / kTicksPerStep; }
  else if (t >= _swingTicks && (t - _swingTicks) % kTicksPerStep == 0 && (((t - _swingTicks) / kTicksPerStep) & 1)) {
    step = (t - _swingTicks) / kTicksPerStep;
  }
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
  _swingTicks = (int)(st.swing * kTicksPerStep);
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
  _chord = Chord::make(_prog->chords[_progBar % _prog->length]);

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
    n = _chord.chordTone(c.baseNote, e.value, e.octave);
    break;
  case PitchKind::Scale:
  default:
    n = _chord.scaleTone(c.baseNote, e.value, e.octave);
    if (e.flags & EV_SNAP_CHORD) { n = _chord.snapToChord(n); }
    break;
  }
  n += _transpose;
  while (n > 108) { n -= 12; }
  while (n < 24) { n += 12; }
  return n;
}

void Engine::stepEvents(int step)
{
  const float lv = lever();
  const bool breakMode = lv <= kBreakLevel;
  int budget = kMaxNotesPerStep;

  // rhythm row first, then bass, then upper: the cap thins the upper row
  for (int s = 0; s < kSlots && budget > 0; ++s) {
    Clip* c = _clip[s];
    if (!c || !_playing[s] || s == _soloSlot) { continue; }

    int firstStep = kSteps;
    if (breakMode && !c->isDrum()) {
      if (step != 0) { continue; }
      for (int i = 0; i < c->count; ++i) { if (c->ev[i].step < firstStep) { firstStep = c->ev[i].step; } }
    }

    for (int i = 0; i < c->count && budget > 0; ++i) {
      const Event& e = c->ev[i];
      int len = e.len;
      if (breakMode && !c->isDrum()) {
        if (e.step != firstStep) { continue; }
        len = kSteps;                                     // hold through the bar
      } else if (e.step != step) {
        continue;
      }
      int note = resolvePitch(*c, e);
      if (breakMode && c->isDrum() && isKickOrSnare(note)) { continue; }

      float p = e.prob / 255.0f;
      if (lv > 0) { p = p + lv * (1.0f - p); }
      else if (lv < 0 && p < -lv) { p = 0; }
      if (p < 1.0f && !_rng.chance(p)) { continue; }

      float vel = e.vel * (1.0f + 0.2f * lv);
      noteOn(c->channel, (uint8_t)note, (uint8_t)clampv((int)vel, 1, 127),
             (uint32_t)(len * kTicksPerStep - 2), (uint8_t)s);
      --budget;
    }
  }

  leverExtras(step, budget);
  soloStep(step);
}

// lever up: 16th hats and, near the top, a snare roll fill
void Engine::leverExtras(int step, int& budget)
{
  const float lv = lever();
  if (lv < kHatLevel || budget <= 0) { return; }
  int drumSlot = -1;
  bool hatHere = false, anyHat = false;
  for (int s = 0; s < kCols; ++s) {
    Clip* c = _clip[s];
    if (!c || !_playing[s] || s == _soloSlot || !c->isDrum()) { continue; }
    if (drumSlot < 0) { drumSlot = s; }
    for (int i = 0; i < c->count; ++i) {
      if (isHat(c->ev[i].value)) {
        anyHat = true;
        if (c->ev[i].step == step) { hatHere = true; }
      }
    }
  }
  if (drumSlot < 0) { return; }
  (void)anyHat;
  if (!hatHere) {
    noteOn(kDrumChannel, 42, (uint8_t)(step % 4 == 0 ? 80 : 58 + _rng.range(10)), 20, (uint8_t)drumSlot);
    --budget;
  }
  if (lv >= kFillLevel && step >= 12 && budget > 0) {
    uint8_t v = (uint8_t)clampv(70 + (step - 12) * 14, 1, 127);
    noteOn(kDrumChannel, 38, v, 10, (uint8_t)drumSlot);
    --budget;
    if (step >= 14 && _ndelayed < 16) {
      _delayed[_ndelayed++] = Delayed{ kDrumChannel, 38, (uint8_t)(v - 8), (uint8_t)drumSlot, 10, _abs + 12 };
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
