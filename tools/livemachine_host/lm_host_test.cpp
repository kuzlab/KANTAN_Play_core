// SPDX-License-Identifier: MIT
// PC test for the live arrange machine core (no hardware needed).
//   make -C tools/livemachine_host && ./tools/livemachine_host/lm_host_test
// Writes lm_demo.mid next to the binary so the result can be auditioned in
// any GM player.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <vector>
#include <string>
#include <algorithm>

#include "../../main/livemachine/lm_core.hpp"
#include "../../main/livemachine/lm_music.hpp"
#include "../../main/livemachine/lm_features.hpp"
#include "../../main/livemachine/lm_generator.hpp"
#include "../../main/livemachine/lm_engine.hpp"
#include "../../main/livemachine/lm_mic.hpp"

using namespace lm;

static int g_fail = 0;
#define CHECK(cond, ...) do { if (!(cond)) { ++g_fail; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// ------------------------------------------------------------ recording sink
struct Rec { uint32_t tick; uint8_t st, d1, d2; };

struct RecSink : MidiSink {
  std::vector<Rec> ev;
  uint32_t now = 0;
  void send(uint8_t st, uint8_t d1, uint8_t d2) override { ev.push_back(Rec{ now, st, d1, d2 }); }
};

static void writeVarLen(std::vector<uint8_t>& o, uint32_t v)
{
  uint8_t buf[5]; int n = 0;
  buf[n++] = v & 0x7F;
  while (v >>= 7) { buf[n++] = 0x80 | (v & 0x7F); }
  while (n) { o.push_back(buf[--n]); }
}

static void writeSmf(const char* path, const std::vector<Rec>& ev, int bpm)
{
  std::vector<uint8_t> trk;
  uint32_t us = 60000000u / bpm;
  writeVarLen(trk, 0); trk.insert(trk.end(), { 0xFF, 0x51, 0x03, (uint8_t)(us >> 16), (uint8_t)(us >> 8), (uint8_t)us });
  uint32_t last = 0;
  for (auto& e : ev) {
    writeVarLen(trk, e.tick - last); last = e.tick;
    trk.push_back(e.st); trk.push_back(e.d1);
    if ((e.st & 0xF0) != 0xC0 && (e.st & 0xF0) != 0xD0) { trk.push_back(e.d2); }
  }
  writeVarLen(trk, 0); trk.insert(trk.end(), { 0xFF, 0x2F, 0x00 });
  FILE* f = fopen(path, "wb");
  if (!f) { return; }
  const uint8_t hdr[] = { 'M','T','h','d', 0,0,0,6, 0,0, 0,1, 0, (uint8_t)kPPQN };
  fwrite(hdr, 1, sizeof(hdr), f);
  uint8_t th[8] = { 'M','T','r','k', (uint8_t)(trk.size() >> 24), (uint8_t)(trk.size() >> 16), (uint8_t)(trk.size() >> 8), (uint8_t)trk.size() };
  fwrite(th, 1, 8, f);
  fwrite(trk.data(), 1, trk.size(), f);
  fclose(f);
}

// --------------------------------------------------------- synthetic drawings
// The test shapes are written in a 320 x 240 space and scaled to the canvas.
static void drawPolyline(Drawing& d, const std::vector<std::pair<float,float>>& src, uint32_t& t, int msPerPt = 8)
{
  std::vector<std::pair<float,float>> pts;
  for (auto& p : src) { pts.push_back({ p.first * kCanvasW / 320.0f, p.second * kCanvasH / 240.0f }); }
  d.beginStroke();
  for (size_t i = 0; i + 1 < pts.size(); ++i) {
    float x0 = pts[i].first, y0 = pts[i].second, x1 = pts[i + 1].first, y1 = pts[i + 1].second;
    float len = hypotf(x1 - x0, y1 - y0);
    int n = (int)(len / 4) + 1;
    for (int k = 0; k < n; ++k) {
      float a = (float)k / n;
      d.addPoint((int)(x0 + (x1 - x0) * a), (int)(y0 + (y1 - y0) * a), t);
      t += msPerPt;
    }
  }
  d.addPoint((int)pts.back().first, (int)pts.back().second, t);
}

static Drawing drawZigzag(float yMid, float amp, int teeth)
{
  Drawing d; uint32_t t = 0;
  std::vector<std::pair<float,float>> p;
  for (int i = 0; i <= teeth; ++i) { p.push_back({ 5.0f + 310.0f * i / teeth, yMid + ((i & 1) ? -amp : amp) }); }
  drawPolyline(d, p, t, 4);
  return d;
}
static Drawing drawLine(float y0, float y1)
{
  Drawing d; uint32_t t = 0;
  drawPolyline(d, { { 5, y0 }, { 315, y1 } }, t, 10);
  return d;
}
static Drawing drawCircle(float cx, float cy, float r)
{
  Drawing d; uint32_t t = 0;
  std::vector<std::pair<float,float>> p;
  for (int i = 0; i <= 40; ++i) { float a = 6.2831853f * i / 40; p.push_back({ cx + r * cosf(a), cy + r * sinf(a) }); }
  drawPolyline(d, p, t, 6);
  return d;
}
static Drawing drawWaves()   // clear peaks
{
  Drawing d; uint32_t t = 0;
  std::vector<std::pair<float,float>> p;
  for (int i = 0; i <= 64; ++i) { float x = 5 + 310.0f * i / 64; p.push_back({ x, 120 - 90 * sinf(x / 320 * 6.2831853f * 3) }); }
  drawPolyline(d, p, t, 6);
  return d;
}
static Drawing drawDots()
{
  Drawing d; uint32_t t = 0;
  drawPolyline(d, { { 60, 60 }, { 62, 62 } }, t);
  drawPolyline(d, { { 230, 50 }, { 232, 52 } }, t);
  return d;
}
static Drawing drawBottomHeavy()  // kick-ish
{
  Drawing d; uint32_t t = 0;
  drawPolyline(d, { { 10, 220 }, { 60, 200 }, { 100, 230 }, { 170, 210 }, { 250, 225 }, { 310, 205 } }, t, 6);
  drawPolyline(d, { { 90, 120 }, { 95, 110 } }, t);
  drawPolyline(d, { { 250, 120 }, { 255, 110 } }, t);
  return d;
}

static void printClip(const char* label, int slot, const Clip& c)
{
  printf("  %-14s slot %2d  %-5s ch%-2d prog %3d events %2d  |", label, slot, clipTypeName(c.type), c.channel + 1, c.program, c.count);
  char grid[kSteps + 1]; memset(grid, '.', kSteps); grid[kSteps] = 0;
  for (int i = 0; i < c.count; ++i) { grid[c.ev[i].step] = c.ev[i].prob == 255 ? 'X' : 'x'; }
  printf("%s|\n", grid);
}

static void defaultClip(int slot, int styleIndex, Clip& c)
{
  Recipe r; makeDefaultRecipe(slot, r);
  buildClip(slot, styleIndex, r, c);
}

static bool sameNotes(const Clip& a, const Clip& b)
{
  if (a.count != b.count || a.type != b.type) { return false; }
  for (int i = 0; i < a.count; ++i) {
    if (a.ev[i].step != b.ev[i].step || a.ev[i].value != b.ev[i].value || a.ev[i].len != b.ev[i].len) { return false; }
  }
  return true;
}

// ---------------------------------------------------------------- the tests
static void testDefaults()
{
  printf("default recipes: every slot filled, each style its own variation\n");
  for (int st = 0; st < kStyleCount; ++st) {
    printf(" %s\n", style(st).name);
    for (int s = 0; s < kSlots; ++s) {
      Recipe r; makeDefaultRecipe(s, r);
      CHECK(r.valid, "default recipe of slot %d is valid", s);
      Clip c; CHECK(buildClip(s, st, r, c) && c.count > 0, "default clip of slot %d", s);
      char label[16]; snprintf(label, sizeof(label), "default");
      printClip(label, s, c);
      Clip again; buildClip(s, st, r, again);
      CHECK(sameNotes(c, again), "rebuilding gives the same clip (slot %d)", s);
    }
  }
  int changed = 0;
  for (int s = 0; s < kSlots; ++s) {
    Clip a, b; defaultClip(s, 0, a); defaultClip(s, 3, b);
    if (!sameNotes(a, b)) { ++changed; }
  }
  CHECK(changed >= 10, "CHILL and DANCE differ in most slots (%d of 15)", changed);
}

static void testTheory()
{
  printf("theory\n");
  Chord bb = Chord::make(ChordDef{ 10, Quality::Maj });
  bool hasB = false, hasBb = false;
  for (int i = 0; i < 7; ++i) { if (bb.scale[i] == 11) hasB = true; if (bb.scale[i] == 10) hasBb = true; }
  CHECK(!hasB && hasBb, "bVII chord scale should swap B for Bb");
  Chord am = Chord::make(ChordDef{ 9, Quality::Min });
  CHECK(am.chordTone(36, 0, 0) == 33, "Am root around C2 should be A1, got %d", am.chordTone(36, 0, 0));
  CHECK(am.snapToChord(62) == 60 || am.snapToChord(62) == 64, "snap D to C/E over Am");
  CHECK(am.scaleTone(60, -1, 0) == 59, "degree -1 = B3");
}

static void testDeterminism()
{
  printf("determinism\n");
  Drawing d = drawZigzag(100, 50, 12);
  Features f; extractFeatures(d, f);
  Clip a, b;
  generateClip(12, 1, f, makeSeed(f, 12, nullptr), a);
  generateClip(12, 1, f, makeSeed(f, 12, nullptr), b);
  CHECK(a.count == b.count && memcmp(a.ev, b.ev, sizeof(Event) * a.count) == 0, "same drawing must give the same clip");
  Clip c;
  generateClip(13, 1, f, makeSeed(f, 13, nullptr), c);
  CHECK(makeSeed(f, 12, nullptr) != makeSeed(f, 13, nullptr), "slot is part of the seed");
}

static void testFeatures()
{
  printf("features\n");
  Features f;
  extractFeatures(drawLine(120, 120), f);
  CHECK(f.straight > 0.9f && f.jagged < 0.2f, "line: straight %.2f jagged %.2f", f.straight, f.jagged);
  extractFeatures(drawCircle(160, 120, 80), f);
  CHECK(f.closed > 0.6f, "circle closed %.2f", f.closed);
  extractFeatures(drawZigzag(120, 60, 16), f);
  CHECK(f.jagged > 0.4f, "zigzag jagged %.2f", f.jagged);
  extractFeatures(drawWaves(), f);
  int peaks = 0; for (int s = 0; s < kSteps; ++s) peaks += (f.peaks >> s) & 1;
  CHECK(peaks >= 2, "waves peaks %d", peaks);
  Drawing big; uint32_t t = 0;
  for (int k = 0; k < 20; ++k) { std::vector<std::pair<float,float>> p; for (int i = 0; i < 40; ++i) p.push_back({ (float)(i * 8), (float)(k * 11) }); drawPolyline(big, p, t, 2); }
  CHECK(big.npts <= kMaxPoints, "points capped at %d (got %d)", kMaxPoints, big.npts);
}

static void testUpperKinds()
{
  printf("upper row picks a kind from the shape\n");
  struct { const char* name; Drawing d; } cases[] = {
    { "line", drawLine(150, 100) }, { "circle", drawCircle(160, 120, 80) },
    { "zigzag", drawZigzag(120, 70, 18) }, { "waves", drawWaves() }, { "dots", drawDots() },
  };
  for (auto& k : cases) {
    Features f; extractFeatures(k.d, f);
    Clip c; generateClip(12, 1, f, makeSeed(f, 12, nullptr), c);
    printClip(k.name, 12, c);
  }
  for (auto& k : cases) {
    Features f; extractFeatures(k.d, f);
    Clip c; generateClip(2, 1, f, makeSeed(f, 2, nullptr), c);
    printClip(k.name, 2, c);
    Clip b; generateClip(7, 1, f, makeSeed(f, 7, nullptr), b);
    printClip(k.name, 7, b);
  }
  Features f; extractFeatures(drawBottomHeavy(), f);
  Clip c; generateClip(0, 2, f, makeSeed(f, 0, nullptr), c);
  printClip("bottom-heavy", 0, c);
  bool kick0 = false, sn4 = false, sn12 = false;
  for (int i = 0; i < c.count; ++i) {
    if (c.ev[i].step == 0 && c.ev[i].value == 36) kick0 = true;
    if (c.ev[i].step == 4 && (c.ev[i].value == 38 || c.ev[i].value == 39)) sn4 = true;
    if (c.ev[i].step == 12 && (c.ev[i].value == 38 || c.ev[i].value == 39)) sn12 = true;
  }
  if (c.type == ClipType::DrumKick || c.type == ClipType::DrumSnare) {
    CHECK(kick0 && sn4 && sn12, "kick/snare clip keeps the 1 and 2-4 skeleton");
  }
}

static void testMic()
{
  printf("mic analysis\n");
  MicAnalyzer m; m.setEnabled(true);
  const int sr = 16000;
  std::vector<float> buf(sr / 1000);
  // claps on steps 0, 4, 8, 12 for two bars at 120 bpm: 1 step = 125 ms
  uint32_t bar = 0;
  Rng r(3);
  for (int ms = 0; ms < 4000; ++ms) {
    uint32_t tickAbs = (uint32_t)(ms * kPPQN * 120 / 60000);
    bar = tickAbs / kTicksPerBar;
    int stepMs = ms % 500;   // beat = 500 ms
    for (auto& v : buf) { v = (stepMs < 20 ? 0.5f : 0.002f) * (r.unit() * 2 - 1); }
    m.feed(buf.data(), (int)buf.size(), sr, bar, tickAbs % kTicksPerBar);
  }
  MicFeatures mf; m.snapshot(mf, bar);
  printf("  hist:"); for (float h : mf.onsetHist) printf(" %.1f", h); printf("  rms %.2f bright %.2f\n", mf.rms, mf.brightness);
  CHECK(mf.onsetHist[0] > 0.5f && mf.onsetHist[4] > 0.5f && mf.onsetHist[8] > 0.5f && mf.onsetHist[12] > 0.5f, "claps on the beats");
  CHECK(mf.onsetHist[2] < 0.3f && mf.onsetHist[6] < 0.3f, "no onsets between");
  Features f;   // empty drawing: mic only
  blendMic(f, mf, 0.0f);
  CHECK(!f.valid, "w = 0 and empty drawing generates nothing");
  blendMic(f, mf, 1.0f);
  Clip c; CHECK(generateClip(1, 1, f, makeSeed(f, 1, &mf), c), "mic-only generation");
  printClip("mic only", 1, c);
}

// ---------------------------------------------------- the full performance
struct Runner {
  Engine eng;
  RecSink sink;
  void run(int ticks) { for (int i = 0; i < ticks; ++i) { eng.drainCommands(); eng.tick(); ++sink.now; } }
  void bars(int n) { run(n * kTicksPerBar); }
  void post(Cmd c, int slot = -1, int value = 0, Clip* clip = nullptr) { Command k; k.type = c; k.slot = (int8_t)slot; k.value = (int16_t)value; k.clip = clip; eng.post(k); }
  void reclaim() { Clip* c; while (eng.takeFreed(c)) { delete c; } }
};

static void testPerformance()
{
  printf("performance (writes lm_demo.mid)\n");
  Runner r;
  r.eng.init(&r.sink, 1);
  for (int s : { 0, 1, 5, 10, 11 }) {
    Clip* c = new Clip(); defaultClip(s, 1, *c);
    r.post(Cmd::ReplaceClip, s, s == 0 || s == 1 ? 1 : 0, c);
  }
  r.post(Cmd::Start);
  r.bars(2);
  CHECK(r.eng.playingMask() == 0x3, "drums play from the first bar (mask %x)", r.eng.playingMask());

  r.run(10);
  r.post(Cmd::Toggle, 5); r.post(Cmd::Toggle, 10);
  r.run(kTicksPerBar / 2 - 10);
  CHECK((r.eng.pendingMask() & (1 << 5)) && !(r.eng.playingMask() & (1 << 5)), "toggle waits for the bar head");
  r.run(kTicksPerBar / 2 + 1);   // + the bar-head tick itself
  CHECK(r.eng.playingMask() & (1 << 5), "bass started on the bar head");
  r.bars(2);

  // draw and generate into three slots
  struct { int slot; Drawing d; } gen[] = { { 12, drawZigzag(80, 50, 14) }, { 6, drawWaves() }, { 11, drawCircle(160, 100, 70) }, { 2, drawBottomHeavy() } };
  for (auto& g : gen) {
    Features f; extractFeatures(g.d, f);
    Clip* c = new Clip(); generateClip(g.slot, 1, f, makeSeed(f, g.slot, nullptr), *c);
    r.post(Cmd::ReplaceClip, g.slot, 1, c);
  }
  r.bars(4);
  r.reclaim();

  r.post(Cmd::SetTranspose, 0, 2);
  r.post(Cmd::SetProg, 0, 2);   // canon, 8 bars
  r.bars(4);
  r.eng.setLever(0.6f); r.bars(1);
  r.eng.setLever(1.0f); r.bars(1);
  r.eng.setLever(0.0f); r.bars(1);
  r.eng.setLever(-0.5f); r.bars(1);
  r.eng.setLever(-1.0f); r.bars(2);
  r.eng.setLever(0.0f); r.bars(1);

  r.post(Cmd::SoloStart, 12); r.bars(3); r.post(Cmd::SoloStop, 12); r.bars(1);
  r.post(Cmd::SoloStart, 6);  r.bars(2); r.post(Cmd::SoloStop, 6);  r.bars(1);
  r.post(Cmd::SoloStart, 0);  r.bars(2); r.post(Cmd::SoloStop, 0);  r.bars(1);

  r.post(Cmd::SetStyle, 0, 3);  // dance
  r.bars(4);
  r.post(Cmd::Stop);
  r.run(1);
  r.reclaim();

  // ---- checks on the MIDI stream
  int on[16][128] = {};
  int perTick = 0, maxPerTick = 0; uint32_t lastTick = 0xFFFFFFFF;
  int noteOns = 0;
  int offGrid = 0;
  for (auto& e : r.sink.ev) {
    uint8_t type = e.st & 0xF0, ch = e.st & 0x0F;
    if (type == 0x90 && e.d2 > 0) {
      on[ch][e.d1]++; ++noteOns;
      if (e.tick != lastTick) { perTick = 0; lastTick = e.tick; }
      if (++perTick > maxPerTick) maxPerTick = perTick;
      // DnB (1) and dance (3) are played: a note-on sits on one of their
      // swung step positions, or 12 ticks after one (32nd rolls)
      const int inBeat = (int)(e.tick % kPPQN);
      bool ok = false;
      for (int st : { 1, 3 }) {
        for (int q = 0; q < 4; ++q) {
          int pos = q * kTicksPerStep + swingOffsetTicks(style(st), q);
          if (inBeat == pos || inBeat == (pos + 12) % kPPQN) ok = true;
        }
      }
      if (!ok) ++offGrid;
    } else if ((type == 0x90 && e.d2 == 0) || type == 0x80) {
      if (on[ch][e.d1] > 0) on[ch][e.d1]--;
    }
  }
  int stuck = 0;
  for (int c = 0; c < 16; ++c) for (int n = 0; n < 128; ++n) stuck += on[c][n];
  printf("  %d note-ons, max %d per tick, %zu MIDI messages\n", noteOns, maxPerTick, r.sink.ev.size());
  CHECK(stuck == 0, "%d notes left sounding after Stop", stuck);
  CHECK(maxPerTick <= Engine::kMaxNotesPerStep + 2, "note-ons per step capped (got %d)", maxPerTick);
  CHECK(offGrid == 0, "%d note-ons off the step grid", offGrid);
  CHECK(!r.eng.running(), "stopped");

  writeSmf("lm_demo.mid", r.sink.ev, style(1).bpm);
}

static void testBreakAndFill()
{
  printf("lever extremes\n");
  Runner r; r.eng.init(&r.sink, 2);
  for (int s : { 0, 5, 10 }) { Clip* c = new Clip(); defaultClip(s, 2, *c); r.post(Cmd::ReplaceClip, s, 1, c); }
  r.post(Cmd::Start);
  r.bars(1);
  r.eng.setLever(-1.0f);
  size_t from = r.sink.ev.size();
  r.bars(2);
  int kicks = 0, bassOns = 0;
  for (size_t i = from; i < r.sink.ev.size(); ++i) {
    auto& e = r.sink.ev[i];
    if ((e.st & 0xF0) == 0x90 && e.d2 > 0) {
      if ((e.st & 0x0F) == 9 && (e.d1 == 36 || e.d1 == 38)) ++kicks;
      if ((e.st & 0x0F) == 5) ++bassOns;
    }
  }
  CHECK(kicks == 0, "break mutes kick and snare (%d)", kicks);
  CHECK(bassOns == 2, "break holds one bass note per bar (%d)", bassOns);
  r.eng.setLever(1.0f);
  from = r.sink.ev.size();
  r.bars(1);
  int snares = 0, hats = 0;
  for (size_t i = from; i < r.sink.ev.size(); ++i) {
    auto& e = r.sink.ev[i];
    if ((e.st & 0xF0) == 0x90 && e.d2 > 0 && (e.st & 0x0F) == 9) { if (e.d1 == 38) ++snares; if (e.d1 == 42) ++hats; }
  }
  CHECK(snares >= 5, "fill adds a snare roll (%d)", snares);
  CHECK(hats >= 14, "16th hats when pushed up (%d)", hats);
  r.post(Cmd::Stop); r.run(1); r.reclaim();
}

// note-ons (tick in bar, channel, note) from sink index `from` on
static std::vector<uint32_t> barNotes(const RecSink& sink, size_t from, size_t to)
{
  std::vector<uint32_t> v;
  for (size_t i = from; i < to; ++i) {
    auto& e = sink.ev[i];
    if ((e.st & 0xF0) == 0x90 && e.d2 > 0) v.push_back(((e.tick % kTicksPerBar) << 16) | ((e.st & 0x0F) << 8) | e.d1);
  }
  return v;
}

static int countOns(const RecSink& sink, size_t from, int ch)
{
  int n = 0;
  for (size_t i = from; i < sink.ev.size(); ++i) {
    auto& e = sink.ev[i];
    if ((e.st & 0xF0) == 0x90 && e.d2 > 0 && (ch < 0 || (e.st & 0x0F) == ch)) ++n;
  }
  return n;
}

static void testRandomness()
{
  printf("randomness knob\n");
  Runner r; r.eng.init(&r.sink, 2);
  for (int s : { 0, 1, 2, 5, 11, 13 }) { Clip* c = new Clip(); defaultClip(s, 2, *c); r.post(Cmd::ReplaceClip, s, 1, c); }
  r.post(Cmd::SetProg, 0, 0);
  r.post(Cmd::Start);
  r.bars(1);
  // at 0 every bar repeats exactly (same chord in a one-chord stretch is not
  // needed: compare bars a whole progression apart)
  size_t a = r.sink.ev.size(); r.bars(4);
  size_t b = r.sink.ev.size(); r.bars(4);
  size_t c = r.sink.ev.size();
  CHECK(barNotes(r.sink, a, b) == barNotes(r.sink, b, c), "randomness 0 repeats the clips exactly");
  const int base = (int)barNotes(r.sink, a, b).size();

  r.eng.setRandomness(100);
  int differ = 0, total = 0;
  for (int k = 0; k < 4; ++k) {
    size_t x = r.sink.ev.size(); r.bars(4);
    auto v = barNotes(r.sink, x, r.sink.ev.size());
    if (v != barNotes(r.sink, a, b)) ++differ;
    total += (int)v.size();
  }
  printf("  4 bars: %d notes at 0, %d on average at 100\n", base, total / 4);
  CHECK(differ >= 3, "randomness 100 varies the bars (%d of 4)", differ);
  CHECK(total / 4 > base * 6 / 10 && total / 4 < base * 16 / 10, "randomness 100 stays close to the clips (%d vs %d)", total / 4, base);
  r.post(Cmd::Stop); r.run(1); r.reclaim();
}

static void testLeverUp()
{
  printf("lever up\n");
  Runner r; r.eng.init(&r.sink, 2);
  for (int s : { 0, 6, 10, 11 }) { Clip* c = new Clip(); defaultClip(s, 2, *c); r.post(Cmd::ReplaceClip, s, 1, c); }
  r.post(Cmd::Start);
  r.bars(1);
  size_t a0 = r.sink.ev.size(); r.bars(1);
  size_t a1 = r.sink.ev.size();
  const int bass0 = countOns(r.sink, a0, 6), pad0 = countOns(r.sink, a0, 0), lead0 = countOns(r.sink, a0, 1);
  r.eng.setLever(0.8f);
  r.bars(1);
  size_t a = r.sink.ev.size(); r.bars(1);
  const int bass1 = countOns(r.sink, a, 6), pad1 = countOns(r.sink, a, 0), lead1 = countOns(r.sink, a, 1);
  int top0 = 0, top1 = 0;
  for (size_t i = a0; i < r.sink.ev.size(); ++i) {
    if (i >= a1 && i < a) continue;   // the bar where the lever went up
    auto& e = r.sink.ev[i];
    if ((e.st & 0xF0) == 0x90 && e.d2 > 0 && (e.st & 0x0F) == 1) { if (i < a1) top0 = std::max(top0, (int)e.d1); else top1 = std::max(top1, (int)e.d1); }
  }
  printf("  bass %d -> %d, pad %d -> %d, arp %d -> %d (top %d -> %d)\n", bass0, bass1, pad0, pad1, lead0, lead1, top0, top1);
  CHECK(bass1 >= 8 && bass1 > bass0, "bass drives 8ths (%d -> %d)", bass0, bass1);
  CHECK(pad1 > pad0, "more chord tones (%d -> %d)", pad0, pad1);
  CHECK(lead1 > lead0 && top1 >= top0 + 12, "melody doubled an octave up (%d -> %d, top %d -> %d)", lead0, lead1, top0, top1);
  r.post(Cmd::Stop); r.run(1); r.reclaim();
}

static void testDnb()
{
  printf("dnb\n");
  CHECK(std::string(style(1).name) == "DnB" && style(1).bpm >= 170, "style 2 is a fast DnB");
  Runner r; r.eng.init(&r.sink, 1);
  for (int s : { 0, 2, 5 }) { Clip* c = new Clip(); defaultClip(s, 1, *c); r.post(Cmd::ReplaceClip, s, 1, c); }
  r.post(Cmd::Start);
  r.bars(1);
  size_t a = r.sink.ev.size(); r.bars(1);
  bool kick[kSteps] = {}, snare[kSteps] = {};
  int hats = 0, bassOns = 0;
  for (size_t i = a; i < r.sink.ev.size(); ++i) {
    auto& e = r.sink.ev[i];
    if ((e.st & 0xF0) != 0x90 || e.d2 == 0) continue;
    int step = (int)((e.tick % kTicksPerBar) / kTicksPerStep);
    if ((e.st & 0x0F) == 9) {
      if (e.d1 == 36) kick[step] = true;
      if (e.d1 == 38 && e.d2 >= 90) snare[step] = true;
      if (e.d1 == 42) ++hats;
    }
    if ((e.st & 0x0F) == 5) ++bassOns;
  }
  CHECK(kick[0] && kick[10] && !kick[8], "two-step kick: 1 and the and of 3, not on 3");
  CHECK(snare[4] && snare[12], "snare on 2 and 4");
  CHECK(hats >= 10, "16th hats (%d)", hats);
  CHECK(bassOns >= 2 && bassOns <= 6, "held sub bass with a few re-hits (%d)", bassOns);
  r.post(Cmd::Stop); r.run(1); r.reclaim();
}

static void testRit()
{
  printf("ritardando\n");
  Runner r; r.eng.init(&r.sink, 0);
  r.post(Cmd::Start); r.bars(1);
  const uint32_t q8 = r.eng.usPerTickQ8();
  r.eng.setLever(-1.0f); r.bars(2);
  const uint32_t slow = r.eng.usPerTickQ8();
  r.eng.setLever(0.0f); r.bars(1);
  printf("  tick %u -> %u (rit) -> %u (a tempo)\n", q8 >> 8, slow >> 8, r.eng.usPerTickQ8() >> 8);
  CHECK(slow > q8 * 11 / 10, "lever down slows the tempo in chill");
  CHECK(r.eng.usPerTickQ8() == q8, "a tempo at the bar head after the lever lets go");
  r.post(Cmd::Stop); r.run(1);

  for (int st : { 1, 2 }) {
    Runner k; k.eng.init(&k.sink, st);
    const uint32_t rq = k.eng.usPerTickQ8();
    k.post(Cmd::Start); k.eng.setLever(-1.0f); k.bars(2);
    CHECK(k.eng.usPerTickQ8() == rq, "no rit in %s", style(st).name);
    k.post(Cmd::Stop); k.run(1);
  }
}

int main()
{
  testTheory();
  testFeatures();
  testDeterminism();
  testUpperKinds();
  testDefaults();
  testMic();
  testBreakAndFill();
  testRandomness();
  testLeverUp();
  testDnb();
  testRit();
  testPerformance();
  printf(g_fail ? "\n%d check(s) FAILED\n" : "\nall checks passed\n", g_fail);
  return g_fail ? 1 : 0;
}
