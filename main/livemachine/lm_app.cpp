// SPDX-License-Identifier: MIT
// KANTAN Play Live Arrange Machine - hardware glue and entry point.
// Built only with -DKANPLAY_LIVEMACHINE=1 (env:livemachine_s3).
//
// Reused from the KANTAN Play firmware: system_registry, task_i2c (STM32:
// buttons, encoders, LEDs, touch, ES8388), task_i2s (audio pass-through of
// the SAM2695) and task_midi (UART to the SAM2695).
//
// Tasks of this firmware:
//   lm_seq  core 1, prio 4  woken every 1 ms by esp_timer, runs the Engine
//   lm_ui   core 0, prio 1  input, LEDs, canvas, clip generation

#if defined(KANPLAY_LIVEMACHINE) && !defined(M5UNIFIED_PC_BUILD)

#include <M5Unified.h>
#include <esp_timer.h>
#include <nvs_flash.h>
#include <nvs.h>
#include <esp_random.h>
#include <stdio.h>
#include <string.h>

#include "../common_define.hpp"
#include "../system_registry.hpp"
#include "../task_i2c.hpp"
#include "../task_i2s.hpp"
#include "../task_midi.hpp"

#include "lm_core.hpp"
#include "lm_engine.hpp"
#include "lm_features.hpp"
#include "lm_generator.hpp"
#include "lm_mic.hpp"
#include "lm_music.hpp"

namespace livemachine {

namespace kp = kanplay_ns;
namespace bb = kanplay_ns::def::button_bitmask;

// --------------------------------------------------------------- settings
static constexpr uint32_t kLongPressMs     = 300;
static constexpr uint32_t kOverlayMs       = 1000;
static constexpr int      kDefaultStyle    = 1;       // POP
static constexpr int      kDefaultVolume   = 60;
static constexpr int      kInitialSelected = 12;
static constexpr float    kMicSensitivity  = 0.5f;

// Lever: the hardware lever is digital (KNOB_L / KNOB_R, spring return).
// Holding it ramps the amount from 0.5 to 1.0 over one bar, so a long push
// reaches the fill / break range.
static constexpr uint32_t kLeverUp   = bb::KNOB_R;
static constexpr uint32_t kLeverDown = bb::KNOB_L;
static constexpr uint32_t kGenerateButtons = bb::ENC2_PUSH | bb::KNOB_K;
static constexpr uint32_t kTransportButton = bb::ENC1_PUSH;
static constexpr uint32_t kShiftTempo = bb::SIDE_1;   // サイドボタンA
static constexpr uint32_t kShiftProg  = bb::SIDE_2;   // サイドボタンB

static constexpr int kEncVolume = 0;   // upper dial
static constexpr int kEncRandom = 1;   // lower dial (with side button A: mic mix)
static constexpr int kEncJog    = 2;   // jog dial (reversed direction)
static constexpr uint32_t kShiftMic = bb::SIDE_1;   // サイドボタンA + lower dial

// LED colours are 0xBBGGRR
static constexpr uint32_t kRowLed[3] = { 0x0000FF, 0xFF2000, 0x00D0FF };   // red, blue, yellow
static constexpr uint32_t kWhite = 0xFFFFFF;

// ----------------------------------------------------------------- objects
static kp::task_i2c_t  task_i2c;
static kp::task_i2s_t  task_i2s;
static kp::task_midi_t task_midi;

static lm::Engine      engine;
static lm::MicAnalyzer mic;

struct HwMidiSink : lm::MidiSink {
  volatile bool patient = false;   // during boot: wait for queue space
  void send(uint8_t st, uint8_t d1, uint8_t d2) override {
    for (int retry = 0; ; ++retry) {
      if (task_midi.sendInternalRealtime(st, d1, d2)) { return; }
      if (!patient || retry > 50) {
        kp::system_registry->midi_out_control.setMessage(st, d1, d2);
        return;
      }
      vTaskDelay(1);
    }
  }
};
static HwMidiSink sink;

static TaskHandle_t seq_task = nullptr;
static TaskHandle_t ui_task = nullptr;

// ------------------------------------------------------------ audio hook
// In mic mode the ES8388 ADC carries the synth on L and the TRRS mic on R.
// The mic is taken out here and the synth is copied to both outputs.
static volatile uint32_t sample_rate_est = 48000;

static void audio_hook(int32_t* buf, size_t samples)
{
  if (!mic.enabled()) { return; }
  static float tmp[64];
  int frames = (int)(samples / 2);
  if (frames > 64) { frames = 64; }
  for (int i = 0; i < frames; ++i) {
    tmp[i] = (float)buf[2 * i + 1] * (1.0f / 2147483648.0f);
    buf[2 * i + 1] = buf[2 * i];
  }
  // measure the real sample rate once a second
  static uint32_t count = 0;
  static int64_t since = 0;
  int64_t now = esp_timer_get_time();
  if (since == 0) { since = now; }
  count += frames;
  if (now - since >= 1000000) {
    sample_rate_est = (uint32_t)((uint64_t)count * 1000000ull / (uint64_t)(now - since));
    count = 0; since = now;
  }
  mic.feed(tmp, frames, (int)sample_rate_est, engine.barCount(), engine.tickInBar());
}

// --------------------------------------------------------------- sequencer
static void seq_timer_cb(void*)
{
  if (seq_task) { xTaskNotifyGive(seq_task); }
}

static void seq_func(void*)
{
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));
    engine.process((uint64_t)esp_timer_get_time());
  }
}

// --------------------------------------------------------------------- UI
struct UiState {
  int  selected = kInitialSelected;
  int  style = kDefaultStyle;
  int  bpm = 110;
  int  prog = 0;
  int  transpose = 0;
  int  micMix = 0;          // 0..100 %
  int  volume = kDefaultVolume;
  int  randomness = 0;      // 0..100 %

  uint32_t prevButtons = 0;
  uint32_t pressMs[lm::kSlots] = {};
  bool     longFired[lm::kSlots] = {};
  bool     selectOnly[lm::kSlots] = {};

  uint8_t  prevEnc[3] = {};
  bool     encInit = false;

  int      leverDir = 0;
  uint32_t leverStartMs = 0;

  lm::Recipe  recipe[lm::kSlots];   // what each slot was made from
  uint16_t    recipeDirty = 0;      // slots to save
  bool        settingsDirty = false;
  uint32_t    lastChangeMs = 0;

  lm::Drawing drawing;
  bool     touching = false;
  int      lastX = 0, lastY = 0;

  uint32_t overlayUntil = 0;
  bool     overlayShown = false;
  uint32_t ledCache[kp::def::hw::max_rgb_led] = {};
  uint32_t lastLedMs = 0;
  uint32_t lastLedRefreshMs = 0;
  int      ledRefreshIndex = 0;
  uint32_t lastMeterMs = 0;
  bool     meterShown = false;
  uint32_t volBarUntil = 0;
  bool     volBarShown = false;
};
static UiState ui;

// countdown pie (drawn by updatePie)
static M5Canvas pie(&M5.Display);
static uint32_t lastPieMs = 0;
static int lastPieKey = -1;
// randomness pie (top right)
static M5Canvas rpie(&M5.Display);
static int lastRandKey = -1;
static uint32_t lastRandMs = 0;

// something was drawn over the pies: redraw them
static void invalidatePies() { lastPieKey = -1; lastRandKey = -1; }

static void post(lm::Cmd type, int slot = -1, int value = 0, lm::Clip* clip = nullptr)
{
  lm::Command c;
  c.type = type; c.slot = (int8_t)slot; c.value = (int16_t)value; c.clip = clip;
  if (!engine.post(c) && clip) { delete clip; }
}

static uint32_t strokeColor(int slot, int dim = 0)
{
  static constexpr uint8_t rgb[3][3] = { { 255, 70, 70 }, { 80, 140, 255 }, { 255, 215, 40 } };
  const uint8_t* c = rgb[(int)lm::slotRow(slot)];
  return M5.Display.color888(c[0] >> dim, c[1] >> dim, c[2] >> dim);
}

static void redrawStrokes(int dim = 0)
{
  const lm::Drawing& d = ui.drawing;
  uint32_t col = strokeColor(ui.selected, dim);
  for (int s = 0; s < d.nstrokes; ++s) {
    int b = d.strokeStart[s];
    int e = (s + 1 < d.nstrokes) ? d.strokeStart[s + 1] : d.npts;
    if (e - b == 1) { M5.Display.fillCircle(d.pts[b].x, d.pts[b].y, 3, col); }
    for (int i = b + 1; i < e; ++i) {
      M5.Display.drawWideLine(d.pts[i - 1].x, d.pts[i - 1].y, d.pts[i].x, d.pts[i].y, 2.5f, col);
    }
  }
  invalidatePies();
}

// The display is portrait (240 x 320). The overlay sits at the top, between
// the countdown pie (top left) and the randomness pie (top right).
static constexpr int kPieSize = 30;
static constexpr int kOverlayX = kPieSize + 2, kOverlayW = lm::kCanvasW - 2 * kOverlayX, kOverlayH = 54;
static constexpr int kOverlayTextX = kOverlayX + kOverlayW - 2;

static void showOverlay(const char* l1, const char* l2 = nullptr, const char* l3 = nullptr)
{
  M5.Display.fillRect(kOverlayX, 0, kOverlayW, kOverlayH, TFT_BLACK);
  M5.Display.setFont(&fonts::Font2);
  M5.Display.setTextSize(1);
  M5.Display.setTextDatum(top_right);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  const char* lines[3] = { l1, l2, l3 };
  for (int i = 0; i < 3; ++i) { if (lines[i]) { M5.Display.drawString(lines[i], kOverlayTextX, 2 + i * 17); } }
  ui.overlayUntil = millis() + kOverlayMs;
  ui.overlayShown = true;
}

static void showMusicOverlay()
{
  char key[24], prog[40], bpm[16];
  snprintf(key, sizeof(key), "KEY %s", lm::keyName(ui.transpose));
  const lm::Style& st = lm::style(ui.style);
  snprintf(prog, sizeof(prog), "%s  %s", st.name, st.progs[ui.prog].name);
  snprintf(bpm, sizeof(bpm), "%d BPM", ui.bpm);
  showOverlay(key, prog, bpm);
}

static void clearedBottom();
static void statusStyle(int s);

static void clearCanvas()
{
  // short fade, then clear
  redrawStrokes(1); delay(45);
  redrawStrokes(2); delay(45);
  M5.Display.fillScreen(TFT_BLACK);
  invalidatePies();          // the pies were cleared too
  ui.drawing.clear();
  ui.overlayShown = false;
  ui.meterShown = false;
  ui.volBarShown = false;
  clearedBottom();
}

// ------------------------------------------------------------ persistence
// Recipes and the music settings live in NVS, so generated clips come back
// after a reboot. Saved 2 s after the last change (a flash write stalls
// both cores for a few ms, so not on every turn of a dial).
static nvs_handle_t nvs = 0;
static constexpr uint32_t kStoreVersion = 0x4C4D0000u | (uint32_t)sizeof(lm::Recipe);
static constexpr uint32_t kSaveDelayMs = 2000;

static void markRecipeDirty(int slot) { ui.recipeDirty |= (uint16_t)(1u << slot); ui.lastChangeMs = millis(); }
static void markSettingsDirty() { ui.settingsDirty = true; ui.lastChangeMs = millis(); }

static void loadStore()
{
  if (nvs_open("livemachine", NVS_READWRITE, &nvs) != ESP_OK) {
    nvs_flash_init();
    if (nvs_open("livemachine", NVS_READWRITE, &nvs) != ESP_OK) { nvs = 0; }
  }
  auto getU8  = [](const char* k, int d) { uint8_t v;  return (nvs && nvs_get_u8(nvs, k, &v) == ESP_OK) ? (int)v : d; };
  auto getI8  = [](const char* k, int d) { int8_t v;   return (nvs && nvs_get_i8(nvs, k, &v) == ESP_OK) ? (int)v : d; };
  auto getU16 = [](const char* k, int d) { uint16_t v; return (nvs && nvs_get_u16(nvs, k, &v) == ESP_OK) ? (int)v : d; };
  uint32_t ver = 0;
  const bool ok = nvs && nvs_get_u32(nvs, "ver", &ver) == ESP_OK && ver == kStoreVersion;
  for (int s = 0; s < lm::kSlots; ++s) {
    char key[8]; snprintf(key, sizeof(key), "r%d", s);
    lm::Recipe r;
    size_t len = sizeof(r);
    if (ok && nvs_get_blob(nvs, key, &r, &len) == ESP_OK && len == sizeof(r) && r.valid) {
      ui.recipe[s] = r;
    } else {
      lm::makeDefaultRecipe(s, ui.recipe[s]);
    }
  }
  if (ok) {
    ui.style     = lm::clampv(getU8("style", kDefaultStyle), 0, lm::kStyleCount - 1);
    ui.bpm       = lm::clampv(getU16("bpm", lm::style(ui.style).bpm), lm::kMinBpm, lm::kMaxBpm);
    ui.prog      = lm::clampv(getU8("prog", 0), 0, lm::style(ui.style).nProgs - 1);
    ui.transpose = lm::clampv(getI8("tr", 0), -5, 6);
    ui.volume    = lm::clampv(getU8("vol", kDefaultVolume), 0, 100);
    ui.randomness = lm::clampv(getU8("rnd", 0), 0, 100);
  } else {
    ui.style = kDefaultStyle;
    ui.bpm = lm::style(ui.style).bpm;
  }
}

static void saveStore(uint32_t now)
{
  if (!ui.recipeDirty && !ui.settingsDirty) { return; }
  if (now - ui.lastChangeMs < kSaveDelayMs) { return; }
  if (!nvs) { ui.recipeDirty = 0; ui.settingsDirty = false; return; }
  nvs_set_u32(nvs, "ver", kStoreVersion);
  for (int s = 0; s < lm::kSlots; ++s) {
    if (!(ui.recipeDirty & (1u << s))) { continue; }
    char key[8]; snprintf(key, sizeof(key), "r%d", s);
    nvs_set_blob(nvs, key, &ui.recipe[s], sizeof(lm::Recipe));
  }
  if (ui.settingsDirty) {
    nvs_set_u8(nvs, "style", (uint8_t)ui.style);
    nvs_set_u16(nvs, "bpm", (uint16_t)ui.bpm);
    nvs_set_u8(nvs, "prog", (uint8_t)ui.prog);
    nvs_set_i8(nvs, "tr", (int8_t)ui.transpose);
    nvs_set_u8(nvs, "vol", (uint8_t)ui.volume);
    nvs_set_u8(nvs, "rnd", (uint8_t)ui.randomness);
  }
  nvs_commit(nvs);
  ui.recipeDirty = 0;
  ui.settingsDirty = false;
}

// Rebuilds every slot in the current style (from the next bar head, keeping
// which slots play).
static void rebuildAll()
{
  for (int s = 0; s < lm::kSlots; ++s) {
    if (!ui.recipe[s].valid) { continue; }
    lm::Clip* c = new lm::Clip();
    if (!lm::buildClip(s, ui.style, ui.recipe[s], *c)) { delete c; continue; }
    post(lm::Cmd::ReplaceClip, s, 0, c);
  }
}

static void generate()
{
  lm::Features f;
  lm::extractFeatures(ui.drawing, f);
  lm::MicFeatures mf;
  const bool useMic = ui.micMix > 0;
  if (useMic) {
    mic.snapshot(mf, engine.barCount());
    lm::blendMic(f, mf, ui.micMix / 100.0f);
  }
  if (!f.valid) {
    showOverlay("DRAW FIRST");
    return;
  }
  lm::Recipe r;
  r.f = f;
  r.seed = lm::makeSeed(f, ui.selected, useMic ? &mf : nullptr);
  r.valid = true;
  lm::Clip* c = new lm::Clip();
  if (!lm::buildClip(ui.selected, ui.style, r, *c)) { delete c; return; }
  ui.recipe[ui.selected] = r;
  markRecipeDirty(ui.selected);
  char msg[32];
  snprintf(msg, sizeof(msg), "%s -> %d", lm::clipTypeName(c->type), ui.selected + 1);
  post(lm::Cmd::ReplaceClip, ui.selected, 1, c);   // 1: plays from the next bar
  if (!engine.running()) { post(lm::Cmd::Start); }
  clearCanvas();
  showOverlay(msg);
}

static void selectSlot(int slot)
{
  if (slot == ui.selected) { return; }
  ui.selected = slot;
  redrawStrokes();   // the stroke colour follows the target row
}

static void handleButtons(uint32_t now)
{
  uint32_t bm = kp::system_registry->internal_input.getButtonBitmask();
  uint32_t pressed = bm & ~ui.prevButtons;
  uint32_t released = ui.prevButtons & ~bm;
  ui.prevButtons = bm;

  // clip buttons
  for (int s = 0; s < lm::kSlots; ++s) {
    uint32_t mask = 1u << s;
    if (pressed & mask) {
      ui.pressMs[s] = now;
      ui.longFired[s] = false;
      ui.selectOnly[s] = (bm & kShiftTempo) != 0;
    }
    if ((bm & mask) && !ui.longFired[s] && !ui.selectOnly[s] && now - ui.pressMs[s] >= kLongPressMs) {
      ui.longFired[s] = true;
      if (engine.filledMask() & mask) {
        post(lm::Cmd::SoloStart, s);
        if (!engine.running()) { post(lm::Cmd::Start); }
        char m[16]; snprintf(m, sizeof(m), "SOLO %d", s + 1);
        showOverlay(m);
      } else {
        showOverlay("EMPTY SLOT");
      }
    }
    if (released & mask) {
      if (ui.longFired[s]) {
        post(lm::Cmd::SoloStop, s);
      } else {
        selectSlot(s);
        if (!ui.selectOnly[s] && (engine.filledMask() & mask)) {
          post(lm::Cmd::Toggle, s);
          bool turningOn = !(engine.playingMask() & mask) && !(engine.pendingMask() & mask);
          if (turningOn && !engine.running()) { post(lm::Cmd::Start); }
        }
      }
    }
  }

  // style buttons (top four)
  static constexpr uint32_t subMask[4] = { bb::SUB_1, bb::SUB_2, bb::SUB_3, bb::SUB_4 };
  for (int i = 0; i < 4; ++i) {
    if (pressed & subMask[i]) {
      ui.style = i;
      ui.bpm = lm::style(i).bpm;
      ui.prog = 0;
      post(lm::Cmd::SetStyle, -1, i);
      statusStyle(i);
      rebuildAll();          // each style plays its own variation of every slot
      markSettingsDirty();
      showMusicOverlay();
    }
  }

  if (pressed & kGenerateButtons) { generate(); }
  if (pressed & kTransportButton) {
    post(engine.running() ? lm::Cmd::Stop : lm::Cmd::Start);
  }

  // lever
  int dir = (bm & kLeverUp) ? 1 : ((bm & kLeverDown) ? -1 : 0);
  if (dir != ui.leverDir) { ui.leverDir = dir; ui.leverStartMs = now; }
  float amount = 0;
  if (dir) {
    float barMs = 240000.0f / (float)ui.bpm;
    float t = (now - ui.leverStartMs) / barMs;
    amount = dir * (0.5f + 0.5f * (t > 1.0f ? 1.0f : t));
  }
  engine.setLever(amount);
}

// Volume bar along the bottom edge, shown while the volume dial turns and
// for a second after it stops (it covers the mic meter meanwhile).
static constexpr int kVolBarH = 16, kVolBarY = lm::kCanvasH - kVolBarH;
static constexpr uint32_t kVolBarMs = 1000;

static void drawVolumeBar()
{
  const int x0 = 52, w = lm::kCanvasW - x0 - 6;
  M5.Display.fillRect(0, kVolBarY, lm::kCanvasW, kVolBarH, TFT_BLACK);
  M5.Display.setFont(&fonts::Font0);
  M5.Display.setTextSize(1);
  M5.Display.setTextDatum(middle_left);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  char s[12]; snprintf(s, sizeof(s), "VOL %d", ui.volume);
  M5.Display.drawString(s, 4, kVolBarY + kVolBarH / 2);
  M5.Display.drawRect(x0, kVolBarY + 3, w, kVolBarH - 6, M5.Display.color888(110, 110, 110));
  const int fw = (w - 2) * ui.volume / 100;
  if (fw > 0) { M5.Display.fillRect(x0 + 1, kVolBarY + 4, fw, kVolBarH - 8, M5.Display.color888(255, 255, 255)); }
  ui.volBarShown = true;
  ui.volBarUntil = millis() + kVolBarMs;
}

// Status line along the bottom edge: short English notes of what just
// changed (a clip turned on or off at the bar head, the style, start/stop).
// Notes that come close together share the line; all of them go away
// kStatusMs after the last one. One note is centred; several are packed
// from the left, in a smaller font and shorter wording if they would not fit.
// The volume bar wins over it, and it wins over the mic meter.
static constexpr int kStatusH = kVolBarH, kStatusY = kVolBarY;   // the same strip
static constexpr uint32_t kStatusMs = 1500;

struct StatusLine {
  uint16_t on = 0, off = 0;   // clips turned on / off
  int      style = -1;        // style changed to
  int      transport = 0;     // 1 PLAY, -1 STOP
  uint32_t until = 0;
  bool     active = false;    // notes are being collected / shown
  bool     dirty = false;     // needs drawing
  bool     shown = false;     // something is on the screen
  uint16_t lastPlaying = 0;
  bool     lastRunning = false;
};
static StatusLine status;

static void statusTouch()
{
  if (!status.active) { status.on = status.off = 0; status.style = -1; status.transport = 0; }
  status.active = true;
  status.dirty = true;
  status.until = millis() + kStatusMs;
}

static void statusClip(int slot, bool on)
{
  statusTouch();
  const uint16_t m = (uint16_t)(1u << slot);
  if (on) { status.on |= m; status.off &= ~m; } else { status.off |= m; status.on &= ~m; }
}

static void statusStyle(int s) { statusTouch(); status.style = s; }
static void statusTransport(bool run) { statusTouch(); status.transport = run ? 1 : -1; }

// "1,3,7"
static void slotList(uint16_t mask, char* out, size_t n)
{
  size_t len = 0;
  out[0] = 0;
  for (int s = 0; s < lm::kSlots && len + 4 < n; ++s) {
    if (mask & (1u << s)) { len += snprintf(out + len, n - len, len ? ",%d" : "%d", s + 1); }
  }
}

// Builds the notes; short = without the "CLIP"/"STYLE" words.
static int statusItems(char items[4][48], bool shortForm)
{
  int n = 0;
  char list[40];
  if (status.on)  { slotList(status.on, list, sizeof(list));  snprintf(items[n++], 48, shortForm ? "%s ON" : "CLIP %s ON", list); }
  if (status.off) { slotList(status.off, list, sizeof(list)); snprintf(items[n++], 48, shortForm ? "%s OFF" : "CLIP %s OFF", list); }
  if (status.style >= 0) { snprintf(items[n++], 48, shortForm ? "%s" : "STYLE %s", lm::style(status.style).name); }
  if (status.transport) { snprintf(items[n++], 48, "%s", status.transport > 0 ? "PLAY" : "STOP"); }
  return n;
}

static void drawStatus()
{
  char items[4][48];
  struct Try { bool shortForm; const lgfx::IFont* font; int gap; };
  const Try tries[] = { { false, &fonts::Font2, 14 }, { false, &fonts::Font0, 10 },
                        { true,  &fonts::Font2, 12 }, { true,  &fonts::Font0, 8 } };
  int n = 0, total = 0;
  const Try* use = &tries[3];
  for (const Try& t : tries) {
    n = statusItems(items, t.shortForm);
    M5.Display.setFont(t.font);
    M5.Display.setTextSize(1);
    total = 0;
    for (int i = 0; i < n; ++i) { total += M5.Display.textWidth(items[i]) + (i ? t.gap : 0); }
    use = &t;
    if (total <= lm::kCanvasW - 8) { break; }
  }
  M5.Display.fillRect(0, kStatusY, lm::kCanvasW, kStatusH, TFT_BLACK);
  M5.Display.setTextDatum(middle_left);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  int x = (n == 1) ? (lm::kCanvasW - total) / 2 : 4;   // one note centred, several from the left
  if (x < 4) { x = 4; }
  const uint32_t colOn = M5.Display.color888(120, 255, 140), colOff = M5.Display.color888(150, 150, 150);
  for (int i = 0; i < n; ++i) {
    const bool isOff = strstr(items[i], "OFF") != nullptr, isOn = !isOff && strstr(items[i], " ON") != nullptr;
    M5.Display.setTextColor(isOn ? colOn : (isOff ? colOff : TFT_WHITE), TFT_BLACK);
    M5.Display.drawString(items[i], x, kStatusY + kStatusH / 2);
    x += M5.Display.textWidth(items[i]) + use->gap;
  }
  status.shown = true;
}

// Watches the engine for what actually changed (clips switch at the bar head).
static void pollStatus()
{
  const uint16_t p = engine.playingMask();
  const uint16_t diff = p ^ status.lastPlaying;
  for (int s = 0; s < lm::kSlots; ++s) {
    if (diff & (1u << s)) { statusClip(s, (p >> s) & 1); }
  }
  status.lastPlaying = p;
  const bool run = engine.running();
  if (run != status.lastRunning) { statusTransport(run); status.lastRunning = run; }
}

// ---------------------------------------------------------- solo dancers
// While a solo plays, an ASCII-art figure dances in the middle of the
// screen: a new pose on every beat and a hop on every off-beat. Which
// figure comes out is random per solo (never the same one twice in a row).
// The Japanese text-board figures (Mona, Giko, Shobon, "kita", the dancing
// one) use the monospaced IPA Gothic 16 px, where full-width characters are
// 16 px and half-width ones 8 px; their spacing is laid out for that grid.
static constexpr int kDanceFrames = 4, kDanceLines = 5;
static constexpr int kDanceW = lm::kCanvasW, kDanceHop = 8;
static constexpr int kDanceH = kDanceLines * 16 + kDanceHop;
static constexpr int kDanceX = 0, kDanceY = (lm::kCanvasH - kDanceH) / 2 + 10;

struct Dancer {
  const lgfx::IFont* font;
  int size;
  const char* f[kDanceFrames][kDanceLines];
};

static const Dancer kDancers[] = {
  { &fonts::Font0, 2, {   // stick figure
    { " \\o/", "  |", " / \\" },
    { "  o", " /|\\", " / \\" },
    { " \\o", "  |\\", " / >" },
    { "  o/", " /|", " < \\" } } },
  { &fonts::Font0, 2, {   // cat
    { "  /\\_/\\", " ( ^.^ )", " /|   |\\", "  \"   \"" },
    { "  /\\_/\\", "\\( ^o^ )/", "  |   |", "  \"   \"" },
    { "  /\\_/\\", " ( ^_^ )", " /|   |\\", "  \"   \"" },
    { "  /\\_/\\", "\\( >o< )/", "  |   |", " \"     \"" } } },
  { &fonts::Font0, 2, {   // robot
    { "  [o_o]", " /|___|\\", "  |   |", "  d   b" },
    { "  [-_-]", " \\|___|/", "  |   |", " _d   b_" },
    { "  [o_o]", " /|___|/", "  |   |", "  d   b" },
    { "  [^_^]", " \\|___|\\", "  |   |", "  d   b" } } },
  { &fonts::Font0, 2, {   // two friends
    { " o    o", "/|\\  /|\\", "/ \\  / \\" },
    { "\\o/  \\o/", " |    |", "/ \\  / \\" },
    { " o/  \\o", "/|    |\\", "/ >  < \\" },
    { "\\o/  \\o/", " |    |", "< \\  / >" } } },
  { &fonts::lgfxJapanGothic_16, 1, {   // Mona
    { "    ∧＿∧", " （ ´∀｀）", "   （    ）", "    | | |", "   (__)__)" },
    { "    ∧＿∧", "＼( ´∀｀)／", "     |  |", "     |  |", "    ノ  ヽ" },
    { "     ∧＿∧", "   ( ´∀｀)", "   ⊂    つ", "     ) ) )", "    (_(__)" },
    { "    ∧＿∧", "ヽ( ´∀｀)ノ", "     |  |", "    く  >", "    ∪ ∪" } } },
  { &fonts::lgfxJapanGothic_16, 1, {   // Giko
    { "     ∧∧", "  (,,ﾟДﾟ)", "  /   つ", " 〜(＿__ﾉ" },
    { "     ∧∧", " ﾍ(,,ﾟДﾟ)ﾉ", "    |  |", "    ﾉ  ﾍ" },
    { "   ∧∧", "  (ﾟДﾟ,,)", "  ⊂   ヽ", "   (__ﾉ〜" },
    { "      ∧∧", " ヽ(,,ﾟДﾟ)ﾉ", "     ||", "    ﾉ ヽ" } } },
  { &fonts::lgfxJapanGothic_16, 1, {   // Shobon
    { "  (´・ω・｀)", "    ⊂    ⊃", "      ) ) )" },
    { "ヽ(´・ω・｀)ノ", "      |  |", "      ﾉ  ﾍ" },
    { "  (´・ω・｀)", "    /    つ", "     し  J" },
    { "＼(´・ω・｀)／", "      |  |", "      <  >" } } },
  { &fonts::lgfxJapanGothic_16, 1, {   // "kita": the face turns round
    { "ｷﾀ━━━(ﾟ∀ﾟ)━━━!!" },
    { "ｷﾀ━━━( ﾟ∀)━━━!!" },
    { "ｷﾀ━━━(    )━━━!!" },
    { "ｷﾀ━━━(∀ﾟ )━━━!!" } } },
  { &fonts::lgfxJapanGothic_16, 2, {   // the dancing one
    { "┏(・o･)┛" },
    { "┗( ･o･)┓" },
    { "┏(    )┛" },
    { "┗(･o･ )┓" } } },
};
static constexpr int kDancerCount = sizeof(kDancers) / sizeof(kDancers[0]);

static M5Canvas dance(&M5.Display);
static int danceSlot = -1, dancer = 0, lastDanceKey = -1;
static lm::Rng danceRng(0);

static void updateDancer()
{
  const int solo = engine.running() ? engine.soloSlot() : -1;
  if (solo != danceSlot) {
    if (danceSlot >= 0) {
      // the solo ended: take the figure away and give the strokes back
      M5.Display.fillRect(kDanceX, kDanceY, kDanceW, kDanceH, TFT_BLACK);
      redrawStrokes();
    }
    danceSlot = solo;
    if (solo < 0) { return; }
    if (danceRng.s == 0x9E3779B9u) { danceRng = lm::Rng(esp_random()); }
    int d = danceRng.range(kDancerCount);
    if (kDancerCount > 1 && d == dancer) { d = (d + 1 + danceRng.range(kDancerCount - 1)) % kDancerCount; }
    dancer = d;
    lastDanceKey = -1;
  }
  if (solo < 0) { return; }
  const uint32_t tick = engine.tickInBar();
  const int beat = (int)(engine.barCount() * 4 + tick / lm::kPPQN);
  const int frame = beat % kDanceFrames;
  const int hop = (tick % lm::kPPQN) < (uint32_t)(lm::kPPQN / 2) ? 0 : kDanceHop;   // up on the beat
  const int key = frame * 2 + (hop ? 1 : 0);
  if (key == lastDanceKey) { return; }
  lastDanceKey = key;
  if (!dance.getBuffer()) {
    dance.setColorDepth(16);
    if (!dance.createSprite(kDanceW, kDanceH)) { return; }
  }
  const Dancer& d = kDancers[dancer];
  dance.fillSprite(TFT_BLACK);
  dance.setFont(d.font);
  dance.setTextSize(d.size);
  dance.setTextDatum(top_left);
  dance.setTextColor(strokeColor(solo));
  // one left edge for all poses, so the figure does not jump sideways
  int maxW = 0, maxLines = 0;
  for (int f = 0; f < kDanceFrames; ++f) {
    for (int i = 0; i < kDanceLines && d.f[f][i]; ++i) {
      int w = dance.textWidth(d.f[f][i]);
      if (w > maxW) { maxW = w; }
      if (i + 1 > maxLines) { maxLines = i + 1; }
    }
  }
  const int lh = dance.fontHeight();
  const int x0 = (kDanceW - maxW) / 2;
  const int y0 = (kDanceH - kDanceHop - maxLines * lh) / 2;
  for (int i = 0; i < kDanceLines && d.f[frame][i]; ++i) {
    dance.drawString(d.f[frame][i], x0, y0 + hop + i * lh);
  }
  dance.pushSprite(kDanceX, kDanceY);
}

static void handleEncoders()
{
  int8_t delta[3] = {};
  for (int i = 0; i < 3; ++i) {
    uint8_t v = (uint8_t)kp::system_registry->internal_input.getEncValue(i);
    if (ui.encInit) { delta[i] = (int8_t)(v - ui.prevEnc[i]); }
    ui.prevEnc[i] = v;
  }
  ui.encInit = true;
  delta[kEncJog] = -delta[kEncJog];

  if (delta[kEncVolume]) {
    ui.volume = lm::clampv(ui.volume + delta[kEncVolume] * 5, 0, 100);
    kp::system_registry->user_setting.setMasterVolume(ui.volume);
    markSettingsDirty();
    drawVolumeBar();
  }
  const bool micShift = (kp::system_registry->internal_input.getButtonBitmask() & kShiftMic) != 0;
  if (delta[kEncRandom] && !micShift) {
    ui.randomness = lm::clampv(ui.randomness + delta[kEncRandom] * 5, 0, 100);
    engine.setRandomness(ui.randomness);
    markSettingsDirty();
    char s[20]; snprintf(s, sizeof(s), "RANDOM %d%%", ui.randomness);
    showOverlay(s);
  }
  if (delta[kEncRandom] && micShift) {
    int before = ui.micMix;
    ui.micMix = lm::clampv(ui.micMix + delta[kEncRandom] * 5, 0, 100);
    if ((before > 0) != (ui.micMix > 0)) {
      // 0 % stops the capture and the analysis
      task_i2c.requestExternalInputEnabled(ui.micMix > 0);
      mic.setEnabled(ui.micMix > 0);
    }
    char s[16]; snprintf(s, sizeof(s), "MIC %d%%", ui.micMix);
    showOverlay(s);
  }
  if (delta[kEncJog]) {
    uint32_t bm = kp::system_registry->internal_input.getButtonBitmask();
    if (bm & kShiftTempo) {
      ui.bpm = lm::clampv(ui.bpm + delta[kEncJog], lm::kMinBpm, lm::kMaxBpm);
      post(lm::Cmd::SetTempo, -1, ui.bpm);
    } else if (bm & kShiftProg) {
      int n = lm::style(ui.style).nProgs;
      ui.prog = ((ui.prog + delta[kEncJog]) % n + n) % n;
      post(lm::Cmd::SetProg, -1, ui.prog);
    } else {
      ui.transpose = lm::clampv(ui.transpose + delta[kEncJog], -5, 6);
      post(lm::Cmd::SetTranspose, -1, ui.transpose);
    }
    markSettingsDirty();
    showMusicOverlay();
  }
}

static void handleTouch(uint32_t now)
{
  auto& in = kp::system_registry->internal_input;
  bool down = in.getTouchPressed();
  if (!down) { ui.touching = false; return; }
  int x = in.getTouchX(), y = in.getTouchY();
  if (x < 0 || y < 0 || x >= lm::kCanvasW || y >= lm::kCanvasH) { return; }
  uint32_t col = strokeColor(ui.selected);
  if (!ui.touching || abs(x - ui.lastX) + abs(y - ui.lastY) > 80) {
    ui.touching = true;
    ui.drawing.beginStroke();
    ui.drawing.addPoint(x, y, now);
    M5.Display.fillCircle(x, y, 3, col);
  } else if (abs(x - ui.lastX) + abs(y - ui.lastY) >= 2) {
    ui.drawing.addPoint(x, y, now);
    M5.Display.drawWideLine(ui.lastX, ui.lastY, x, y, 2.5f, col);
  } else {
    return;
  }
  ui.lastX = x; ui.lastY = y;
}

static uint32_t scaleColor(uint32_t c, int num, int den)
{
  uint32_t r = (c & 0xFF) * num / den, g = ((c >> 8) & 0xFF) * num / den, b = ((c >> 16) & 0xFF) * num / den;
  return r | (g << 8) | (b << 16);
}

// The STM32 keeps its LED colours across an ESP32 reset, and the registry only
// queues a value that differs from the stored one. So all LEDs are forced once
// at boot (initLeds), and one LED is rewritten every 50 ms in turn, which also
// repairs a colour lost if the 64-entry queue ever overflows.
static void setLed(int index, uint32_t color, bool force = false)
{
  if (!force && ui.ledCache[index] == color) { return; }
  ui.ledCache[index] = color;
  kp::system_registry->rgbled_control.set32(index * 4, color, true);
}

static void initLeds()
{
  for (int i = 0; i < kp::def::hw::max_rgb_led; ++i) { setLed(i, 0, true); }
}

// LED rules (one look per state):
//   colour     = the row (rhythm red, bass blue, upper yellow)
//   brightness = playing (bright) or only filled (dim); empty slots are off
//   slow pulse = the slot selected as the drawing target
//   beat blink = starts or stops at the next bar head
//   white flash on each note = solo
// Top four: the style colours, the current style bright, the others dim;
// the current one flashes white at each bar head.
static void updateLeds(uint32_t now)
{
  if (now - ui.lastLedMs < 15) { return; }
  ui.lastLedMs = now;
  const bool run = engine.running();
  const uint32_t tick = engine.tickInBar();
  const bool beatOn = run ? (tick % lm::kPPQN) < (uint32_t)(lm::kPPQN / 2) : ((now / 250) & 1);
  const uint16_t playing = engine.playingMask(), pending = engine.pendingMask(), filled = engine.filledMask();
  const int solo = engine.soloSlot();
  const uint32_t flash = engine.noteFlash();
  // 0..1..0 over 1.2 s (triangle, eased)
  float ph = (float)(now % 1200) / 600.0f;
  float tri = ph < 1.0f ? ph : 2.0f - ph;
  const float pulse = tri * tri * (3.0f - 2.0f * tri);

  for (int s = 0; s < lm::kSlots; ++s) {
    const uint32_t mask = 1u << s;
    const uint32_t row = kRowLed[(int)lm::slotRow(s)];
    const bool sel = s == ui.selected;
    const bool on = playing & mask;
    // brightness in 1/256
    int level;
    if (on) { level = 256; }
    else if (filled & mask) { level = 40; }
    else { level = sel ? 24 : 0; }          // an empty target still shows where it is
    if (sel) {
      // pulse between the level and a darker/brighter partner so it stays readable
      int lo = on ? 70 : 10, hi = on ? 256 : 150;
      level = lo + (int)((hi - lo) * pulse);
    }
    uint32_t c = scaleColor(row, level, 256);
    if (pending & mask) { c = beatOn ? row : 0; }
    if (s == solo) { c = (flash & mask) ? kWhite : row; }
    setLed(s, c);
  }
  for (int i = 0; i < 4; ++i) {
    uint32_t c = lm::style(i).ledColor;
    if (i == ui.style) {
      if (run && tick < (uint32_t)lm::kTicksPerStep) { c = kWhite; }   // bar head flash
    } else {
      c = scaleColor(c, 1, 8);
    }
    setLed(15 + i, c);
  }
  if (now - ui.lastLedRefreshMs >= 50) {
    ui.lastLedRefreshMs = now;
    int i = ui.ledRefreshIndex;
    ui.ledRefreshIndex = (i + 1) % kp::def::hw::max_rgb_led;
    setLed(i, ui.ledCache[i], true);
  }
}

static constexpr int kMeterX = 44, kMeterW = 80;

// Countdown pie, top left. The wedge is what is left of the bar and shrinks
// to nothing at the next bar head, where queued changes take effect. It is
// bright while something is queued for that bar head and dim otherwise.
// The thin outer ring does the same for the chord progression (key and
// progression changes wait for its end).
static constexpr int kPieR = 10, kRingR0 = 12, kRingR1 = 14;

static void updatePie(uint32_t now)
{
  if (now - lastPieMs < 30) { return; }
  lastPieMs = now;
  if (!pie.getBuffer()) {
    pie.setColorDepth(16);
    if (!pie.createSprite(kPieSize, kPieSize)) { return; }
  }
  const bool run = engine.running();
  const uint32_t tick = engine.tickInBar();
  const bool barPending = engine.barChangePending(), progPending = engine.progChangePending();
  const int progLen = engine.progLength() > 0 ? engine.progLength() : 4;
  const int progBar = engine.progBar();
  const float barLeft = run ? 1.0f - (float)tick / (float)lm::kTicksPerBar : 1.0f;
  const float progLeft = run ? 1.0f - ((float)progBar + (float)tick / lm::kTicksPerBar) / (float)progLen : 1.0f;
  // redraw only when the picture changes (one degree steps)
  const int key = ((int)(barLeft * 360.0f)) | ((int)(progLeft * 360.0f) << 9) | (barPending << 18) | (progPending << 19) | (run << 20);
  if (key == lastPieKey) { return; }
  lastPieKey = key;

  const int c = kPieSize / 2;
  const uint32_t barCol  = barPending  ? M5.Display.color888(255, 255, 255) : M5.Display.color888(90, 90, 90);
  const uint32_t progCol = progPending ? M5.Display.color888(255, 190, 40)  : M5.Display.color888(60, 60, 60);
  pie.fillSprite(TFT_BLACK);
  pie.drawCircle(c, c, kPieR, M5.Display.color888(50, 50, 50));
  if (run) {
    // clockwise from 12 o'clock; what remains is drawn
    const float a0 = -90.0f + 360.0f * (1.0f - barLeft);
    if (barLeft > 0.003f) { pie.fillArc(c, c, 0, kPieR, a0, 270.0f, barCol); }
    const float r0 = -90.0f + 360.0f * (1.0f - progLeft);
    if (progLeft > 0.003f) { pie.fillArc(c, c, kRingR0, kRingR1, r0, 270.0f, progCol); }
  }
  pie.pushSprite(0, 0);
}

// Randomness pie, top right: the wedge grows clockwise from 12 o'clock with
// the randomness knob, an empty circle at 0.
static void updateRandPie(uint32_t now)
{
  // redraw when the value changes, and every second in case a stroke covered it
  if (ui.randomness == lastRandKey && now - lastRandMs < 1000) { return; }
  lastRandKey = ui.randomness;
  lastRandMs = now;
  if (!rpie.getBuffer()) {
    rpie.setColorDepth(16);
    if (!rpie.createSprite(kPieSize, kPieSize)) { return; }
  }
  const int c = kPieSize / 2;
  const uint32_t col = M5.Display.color888(60, 230, 200);
  rpie.fillSprite(TFT_BLACK);
  rpie.drawCircle(c, c, kRingR1, M5.Display.color888(70, 70, 70));
  if (ui.randomness > 0) {
    rpie.fillArc(c, c, 0, kRingR1 - 1, -90.0f, -90.0f + 3.6f * ui.randomness, col);
  }
  rpie.pushSprite(lm::kCanvasW - kPieSize, 0);
}

static void updateScreen(uint32_t now)
{
  if (ui.overlayShown && (int32_t)(now - ui.overlayUntil) >= 0) {
    ui.overlayShown = false;
    M5.Display.fillRect(kOverlayX, 0, kOverlayW, kOverlayH, TFT_BLACK);
    redrawStrokes();
  }
  if (ui.volBarShown && (int32_t)(now - ui.volBarUntil) >= 0) {
    ui.volBarShown = false;
    ui.meterShown = false;     // the mic meter comes back with its label
    M5.Display.fillRect(0, kStatusY, lm::kCanvasW, kStatusH, TFT_BLACK);
    if (status.active) { status.dirty = true; }
    redrawStrokes();
  }
  if (status.active && (int32_t)(now - status.until) >= 0) {
    status.active = false;
    status.dirty = false;
    if (status.shown && !ui.volBarShown) {
      M5.Display.fillRect(0, kStatusY, lm::kCanvasW, kStatusH, TFT_BLACK);
      ui.meterShown = false;
      redrawStrokes();
    }
    status.shown = false;
  }
  if (ui.volBarShown) {
    // the volume bar covers the bottom edge
    status.shown = false;
  } else if (status.active) {
    if (status.dirty) { status.dirty = false; ui.meterShown = false; drawStatus(); }
  } else if (ui.micMix > 0 && now - ui.lastMeterMs >= 50) {
    ui.lastMeterMs = now;
    // mic input level, shown only while the mic is mixed in
    int w = (int)(mic.level() * kMeterW);
    if (!ui.meterShown) {
      M5.Display.setFont(&fonts::Font0);
      M5.Display.setTextSize(1);
      M5.Display.setTextDatum(bottom_left);
      M5.Display.setTextColor(M5.Display.color888(80, 255, 120), TFT_BLACK);
      M5.Display.drawString("MIC IN", 4, lm::kCanvasH - 2);
    }
    M5.Display.fillRect(kMeterX, lm::kCanvasH - 8, kMeterW, 5, M5.Display.color888(40, 40, 40));
    M5.Display.fillRect(kMeterX, lm::kCanvasH - 8, w, 5, M5.Display.color888(80, 255, 120));
    ui.meterShown = true;
  } else if (ui.micMix == 0 && ui.meterShown) {
    ui.meterShown = false;
    M5.Display.fillRect(0, lm::kCanvasH - 12, kMeterX + kMeterW, 12, TFT_BLACK);
  }
}

static void clearedBottom()
{
  // the whole screen was cleared: draw the status line and the dancer again
  status.shown = false;
  if (status.active) { status.dirty = true; }
  lastDanceKey = -1;
}

static void ui_func(void*)
{
  M5.Display.fillScreen(TFT_BLACK);
  initLeds();
  showMusicOverlay();
  for (;;) {
    uint32_t now = millis();
    handleButtons(now);
    handleEncoders();
    handleTouch(now);
    updateLeds(now);
    pollStatus();
    updateScreen(now);
    updatePie(now);
    updateRandPie(now);
    updateDancer();
    saveStore(now);
    lm::Clip* old;
    while (engine.takeFreed(old)) { delete old; }
    vTaskDelay(pdMS_TO_TICKS(3));
  }
}

// ------------------------------------------------------------------- boot
static void power_on_base(void)
{
  static constexpr const uint8_t aw9523_i2c_addr = 0x58;
  static constexpr const uint8_t port0_reg = 0x02;
  static constexpr const uint8_t port1_reg = 0x03;
  static constexpr const uint32_t port0_bitmask_bus_en = 0b00000010; // BUS EN
  static constexpr const uint32_t port1_bitmask_boost = 0b10000000;  // BOOST_EN

  uint8_t buf[2];
  M5.In_I2C.readRegister(aw9523_i2c_addr, port0_reg, buf, sizeof(buf), 100000);
  uint8_t bus_en_on = buf[0] | port0_bitmask_bus_en;
  uint8_t boost_on = buf[1] | port1_bitmask_boost;
  uint8_t bus_en_off = bus_en_on & ~port0_bitmask_bus_en;

  M5.In_I2C.writeRegister8(aw9523_i2c_addr, port0_reg, bus_en_off, 100000);
  M5.In_I2C.writeRegister8(aw9523_i2c_addr, port1_reg, boost_on, 100000);
  // soft start of the base power (same as the KANTAN Play firmware)
  for (int i = 0; i < 256; ++i) {
    M5.In_I2C.writeRegister8(aw9523_i2c_addr, port0_reg, bus_en_off, 400000);
    M5.In_I2C.writeRegister8(aw9523_i2c_addr, port0_reg, bus_en_on, 400000);
    m5gfx::delayMicroseconds(i);
  }
}

// Boot title: "KANTAN Play / 4 loop" falls slowly from the top, stops in
// the middle with a coin sound, and goes away.
static void bootTitle()
{
  static constexpr const char* kLine1 = "KANTAN Play";
  static constexpr const char* kLine2 = "4 loop";
  static constexpr uint8_t kCoinCh = 15;   // not used by any slot
  const lgfx::IFont* f1 = &fonts::FreeSansBold18pt7b;
  const lgfx::IFont* f2 = &fonts::FreeSansBold12pt7b;
  M5.Display.setTextSize(1);
  M5.Display.setFont(f1);
  if (M5.Display.textWidth(kLine1) > lm::kCanvasW - 12) { f1 = f2; M5.Display.setFont(f1); }
  const int w1 = M5.Display.textWidth(kLine1), h1 = M5.Display.fontHeight();
  M5.Display.setFont(f2);
  const int h2 = M5.Display.fontHeight();
  const int gap = 4, contentH = h1 + gap + h2;
  // black rows above the text wipe the trail of the previous frame
  const int margin = 16;

  M5Canvas t(&M5.Display);
  t.setColorDepth(16);
  if (!t.createSprite(lm::kCanvasW, contentH + margin)) { return; }
  t.fillSprite(TFT_BLACK);
  t.setTextSize(1);
  t.setFont(f1); t.setTextDatum(top_center); t.setTextColor(TFT_WHITE);
  t.drawString(kLine1, lm::kCanvasW / 2, margin);
  t.setFont(f2); t.setTextDatum(top_right); t.setTextColor(M5.Display.color888(255, 200, 40));
  t.drawString(kLine2, lm::kCanvasW / 2 + w1 / 2, margin + h1 + gap);

  M5.Display.fillScreen(TFT_BLACK);
  const int yStart = -(contentH + margin);
  const int yEnd = (lm::kCanvasH - contentH) / 2 - margin;
  const uint32_t fallMs = 1800;
  const uint32_t t0 = millis();
  for (;;) {
    uint32_t e = millis() - t0;
    float a = e >= fallMs ? 1.0f : (float)e / fallMs;
    float k = 1.0f - (1.0f - a) * (1.0f - a) * (1.0f - a);   // slows down into the stop
    t.pushSprite(0, yStart + (int)((yEnd - yStart) * k));
    if (e >= fallMs) { break; }
    delay(12);
  }

  // coin: two quick square-wave notes
  sink.patient = true;
  sink.send(0xB0 | kCoinCh, 121, 0);
  sink.send(0xB0 | kCoinCh, 7, 110);
  sink.send(0xB0 | kCoinCh, 91, 30);
  sink.send(0xC0 | kCoinCh, 80, 0);
  sink.send(0x90 | kCoinCh, 84, 110);
  delay(80);
  sink.send(0x90 | kCoinCh, 84, 0);
  sink.send(0x90 | kCoinCh, 91, 110);
  delay(500);
  sink.send(0x90 | kCoinCh, 91, 0);
  sink.patient = false;
  delay(250);
  t.deleteSprite();
  M5.Display.fillScreen(TFT_BLACK);
}

static void init(void)
{
  auto cfg = M5.config();
  cfg.output_power = false;
  cfg.internal_spk = false;
  M5.begin(cfg);
  M5.Display.setRotation(0);

#if defined (CONFIG_IDF_TARGET_ESP32S3)
  // CoreS3's own speaker amp (AW88298) and camera stay off: sound comes from the SAM2695
  M5.Power.Axp2101.setALDO1(0);
  M5.Power.Axp2101.setBLDO2(0);
  M5.Power.Axp2101.setALDO3(0);
  M5.Power.Axp2101.setBLDO1(0);
#endif

  M5.Display.setTextSize(2);
  M5.Display.print("KANTAN Live Arrange\n(prototype)\n\nboot");

  power_on_base();
  M5.Power.setChargeCurrent(200);

  kp::system_registry = new kp::system_registry_t();
  kp::system_registry->init();
  kp::system_registry->user_setting.setMasterVolume(kDefaultVolume);
  kp::system_registry->user_setting.setLedBrightness(2);

  M5.Display.print(".");
  task_i2s.start();
  M5.Display.print(".");
  if (!task_i2c.start()) {
    M5.Display.print("\nhardware not found.\n");
    M5.delay(4096);
    M5.Power.powerOff();
  }
  M5.Display.print(".");
  task_midi.start();
  M5.delay(100);

  kp::task_i2s_audio_hook = audio_hook;
  mic.setSensitivity(kMicSensitivity);

  // saved recipes and settings (built-in recipes for slots never generated)
  loadStore();
  kp::system_registry->user_setting.setMasterVolume(ui.volume);
  initLeds();
  bootTitle();

  // engine + a clip in every slot (not playing until a button is pressed)
  sink.patient = true;
  engine.init(&sink, ui.style);
  engine.setRandomness(ui.randomness);
  if (ui.bpm != lm::style(ui.style).bpm) { post(lm::Cmd::SetTempo, -1, ui.bpm); }
  if (ui.prog != 0) { post(lm::Cmd::SetProg, -1, ui.prog); }
  if (ui.transpose != 0) { post(lm::Cmd::SetTranspose, -1, ui.transpose); }
  rebuildAll();
  engine.drainCommands();
  sink.patient = false;

  xTaskCreatePinnedToCore(seq_func, "lm_seq", 6 * 1024, nullptr, 4, &seq_task, 1);
  esp_timer_create_args_t targs = {};
  targs.callback = seq_timer_cb;
  targs.name = "lm_clock";
  esp_timer_handle_t timer;
  esp_timer_create(&targs, &timer);
  esp_timer_start_periodic(timer, 1000);

  xTaskCreatePinnedToCore(ui_func, "lm_ui", 8 * 1024, nullptr, 1, &ui_task, 0);
}

} // namespace livemachine

void setup()
{
  livemachine::init();
}

void loop()
{
  vTaskDelay(pdMS_TO_TICKS(1000));
}

#if !defined (ARDUINO)
extern "C" void app_main(void)
{
  setup();
  for (;;) { loop(); }
}
#endif

#endif // KANPLAY_LIVEMACHINE
