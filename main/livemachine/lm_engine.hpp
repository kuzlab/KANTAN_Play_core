// SPDX-License-Identifier: MIT
// The sequencer: 15 clips on one bar clock, quantized launching, chord
// progression, lever transforms, solos and MIDI note bookkeeping.
//
// Threading: post() and the free-clip queue are single-producer /
// single-consumer between ONE UI thread and the sequencer thread. All other
// members are owned by the sequencer thread; the UI reads the atomics only.

#ifndef KANPLAY_LM_ENGINE_HPP
#define KANPLAY_LM_ENGINE_HPP

#include <atomic>

#include "lm_core.hpp"
#include "lm_music.hpp"
#include "lm_solo.hpp"

namespace lm {

enum class Cmd : uint8_t {
  Toggle,       // slot: start/stop at the next bar head (pressing again cancels)
  ReplaceClip,  // slot, clip (owned by the engine from now on), value: 1 = play
  SetStyle,     // value: style index (next bar)
  SetTempo,     // value: bpm (next bar)
  SetProg,      // value: progression index of the current style (next prog. boundary)
  SetTranspose, // value: -5..+6 (next prog. boundary)
  SoloStart,    // slot (next step)
  SoloStop,     // slot (next step)
  Start,
  Stop,
};

struct Command {
  Cmd     type = Cmd::Stop;
  int8_t  slot = -1;
  int16_t value = 0;
  Clip*   clip = nullptr;
};

template <typename T, int N>
class SpscRing {
public:
  bool push(const T& v) {
    uint32_t h = _head.load(std::memory_order_relaxed);
    uint32_t t = _tail.load(std::memory_order_acquire);
    if (h - t >= (uint32_t)N) { return false; }
    _buf[h % N] = v;
    _head.store(h + 1, std::memory_order_release);
    return true;
  }
  bool pop(T& v) {
    uint32_t t = _tail.load(std::memory_order_relaxed);
    uint32_t h = _head.load(std::memory_order_acquire);
    if (t == h) { return false; }
    v = _buf[t % N];
    _tail.store(t + 1, std::memory_order_release);
    return true;
  }
private:
  T _buf[N];
  std::atomic<uint32_t> _head{0};
  std::atomic<uint32_t> _tail{0};
};

class Engine {
public:
  static constexpr int kMaxNotesPerStep = 16;
  static constexpr int kMaxActiveNotes = 64;

  // ---------------------------------------------------------- UI thread
  bool post(const Command& c) { return _cmds.push(c); }
  bool takeFreed(Clip*& c) { return _freed.pop(c); }
  void setLever(float v) { _lever.store((int)(clampv(v, -1.0f, 1.0f) * 1000.0f), std::memory_order_relaxed); }
  // 0: every clip repeats exactly. Higher: passing tones, fills, octave
  // shifts, sus4 / seventh chords and re-rolled probabilities, capped so
  // that 100 is still clearly the same clips.
  void setRandomness(int percent) { _random.store(clampv(percent, 0, 100), std::memory_order_relaxed); }

  // snapshot for LEDs / display
  bool     running() const     { return _running.load(std::memory_order_relaxed); }
  uint16_t playingMask() const { return (uint16_t)_playingMask.load(std::memory_order_relaxed); }
  // slots that start or stop at the next bar head
  uint16_t pendingMask() const { return (uint16_t)_pendingMask.load(std::memory_order_relaxed); }
  // anything at all (start/stop, a new clip, style, tempo, solo) waits for the next bar head
  bool     barChangePending() const  { return _changeFlags.load(std::memory_order_relaxed) & 1; }
  // a chord progression or key change waits for the end of the progression
  bool     progChangePending() const { return _changeFlags.load(std::memory_order_relaxed) & 2; }
  int      progBar() const     { return (int)(_progPub.load(std::memory_order_relaxed) & 0xFF); }
  int      progLength() const  { return (int)(_progPub.load(std::memory_order_relaxed) >> 8); }
  uint16_t filledMask() const  { return (uint16_t)_filledMask.load(std::memory_order_relaxed); }
  int      soloSlot() const    { return _soloSlotPub.load(std::memory_order_relaxed); }
  uint32_t tickInBar() const   { return _tickPub.load(std::memory_order_relaxed); }
  uint32_t barCount() const    { return _barPub.load(std::memory_order_relaxed); }
  uint32_t noteFlash() const   { return _noteFlash.load(std::memory_order_relaxed); }   // bit per slot, toggled on note-on

  // ---------------------------------------------------- sequencer thread
  void init(MidiSink* sink, int styleIndex);
  // Advances the clock to `nowUs` (monotonic microseconds).
  void process(uint64_t nowUs);
  // Runs exactly one tick (host tests drive the engine with this).
  void tick();
  void drainCommands();
  uint32_t usPerTickQ8() const { return _usPerTickQ8; }

private:
  struct ActiveNote { uint8_t ch, note, slot; uint32_t offTick; };
  struct Delayed { uint8_t ch, note, vel, slot; uint16_t len; uint32_t at; };

  void handle(const Command& c);
  void barHead();
  void stepEvents(int step);
  void soloStep(int step);
  void leverExtras(int step, int& budget);
  void randomFill(int step, int& budget);
  int  playingDrumSlot() const;
  void updateSwing();
  void updateTickLen();
  void sendLeverCC(uint64_t nowUs);
  void noteOn(uint8_t ch, uint8_t note, uint8_t vel, uint32_t lenTicks, uint8_t slot);
  void noteOffSlot(int slot);
  void noteOffAll();
  void serviceNoteOffs();
  void installPrograms(int slot);
  void setupChannels();
  void applyStyle(int styleIndex);
  void setTempo(int bpm);
  void publish();
  int  resolvePitch(const Clip& c, const Event& e) const;
  float lever() const { return _lever.load(std::memory_order_relaxed) / 1000.0f; }
  float randomness() const { return _random.load(std::memory_order_relaxed) / 100.0f; }

  MidiSink* _sink = nullptr;

  SpscRing<Command, 64> _cmds;
  SpscRing<Clip*, 64>   _freed;

  Clip* _clip[kSlots] = {};
  Clip* _pendingClip[kSlots] = {};
  bool  _pendingPlay[kSlots] = {};
  bool  _playing[kSlots] = {};
  bool  _toggle[kSlots] = {};

  int   _style = 0;
  int   _pendingStyle = -1;
  int   _bpm = 110;
  int   _pendingBpm = -1;
  const Progression* _prog = nullptr;
  const Progression* _pendingProg = nullptr;
  int   _transpose = 0;
  int   _pendingTranspose = 0x7F;
  Chord _chord;
  Chord _chordBase;           // the bar's chord after a sus4 resolves
  Chord _nextChord;           // next bar's chord, for approach notes
  bool  _jazz = false;        // style with jazz feel (voicings, triplet grid)
  bool  _susActive = false;
  bool  _fillBar = false;     // randomness: a fill in the last beat of this bar
  int   _fillKind = 0;
  bool  _crashNext = false;   // crash on the bar head after a fill
  bool  _crashArmed = true;   // lever crash, once per push
  float _rit = 1.0f;          // tempo factor of the ritardando
  int   _stepTick[kSteps] = {};

  bool     _run = false;
  uint32_t _abs = 0;          // absolute tick since start
  uint32_t _tickInBar = 0;
  uint32_t _bar = 0;
  int      _progBar = 0;
  uint64_t _nextTickUsQ8 = 0;
  uint32_t _usPerTickQ8 = 0;
  bool     _clockValid = false;

  ActiveNote _notes[kMaxActiveNotes];
  int        _nnotes = 0;
  Delayed    _delayed[16];
  int        _ndelayed = 0;

  Solo  _solo;
  int   _soloSlot = -1;
  int   _soloPendingStart = -1;
  bool  _soloPendingStop = false;
  uint32_t _soloSeed = 1;

  Rng   _rng{0xC0FFEEu};
  int   _lastCC74 = -1, _lastCC11 = -1;
  uint64_t _lastCCUs = 0;
  uint64_t _nowUs = 0;

  std::atomic<int>      _lever{0};
  std::atomic<int>      _random{0};
  std::atomic<bool>     _running{false};
  std::atomic<uint32_t> _playingMask{0};
  std::atomic<uint32_t> _pendingMask{0};
  std::atomic<uint32_t> _filledMask{0};
  std::atomic<int>      _soloSlotPub{-1};
  std::atomic<uint32_t> _tickPub{0};
  std::atomic<uint32_t> _barPub{0};
  std::atomic<uint32_t> _noteFlash{0};
  std::atomic<uint32_t> _changeFlags{0};
  std::atomic<uint32_t> _progPub{4u << 8};
};

} // namespace lm

#endif
