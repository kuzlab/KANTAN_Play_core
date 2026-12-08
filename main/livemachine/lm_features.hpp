// SPDX-License-Identifier: MIT
// Drawing capture and feature extraction (模様の特徴量), plus the mic
// features and how the two are blended.

#ifndef KANPLAY_LM_FEATURES_HPP
#define KANPLAY_LM_FEATURES_HPP

#include "lm_core.hpp"

namespace lm {

// The KANTAN Play display is used in portrait (rotation 0): 240 x 320.
static constexpr int kCanvasW = 240;
static constexpr int kCanvasH = 320;
static constexpr int kMaxPoints = 512;
static constexpr int kMaxStrokes = 32;

struct Point { int16_t x, y; uint32_t t; };

// The drawn pattern: points split into strokes. Thinned when full.
struct Drawing {
  Point   pts[kMaxPoints];
  int     npts = 0;
  uint16_t strokeStart[kMaxStrokes];
  int     nstrokes = 0;

  void clear() { npts = 0; nstrokes = 0; }
  bool empty() const { return npts == 0; }
  void beginStroke();
  void addPoint(int x, int y, uint32_t t);
private:
  void thin();
};

// Features of the 16 columns plus whole-pattern values. All 0..1.
struct Features {
  float density[kSteps] = {};   // points per column, normalized to max
  float height[kSteps]  = {};   // mean height (1 = top of screen)
  float speed[kSteps]   = {};   // drawing speed, normalized
  float onsetBoost[kSteps] = {};// extra probability from mic onsets
  bool  occupied[kSteps] = {};
  uint16_t peaks = 0;           // columns that are local maxima of height
  uint16_t valleys = 0;         // local minima
  float jagged = 0;             // direction changes >= 45 deg per point
  float vspan = 0;              // vertical range
  float closed = 0;             // how closed the strokes are
  float straight = 0;           // straightness
  float meanHeight = 0.5f;
  float fill = 0;               // occupied columns / 16
  int   points = 0;
  bool  valid = false;

  uint32_t hash() const;        // of quantized values, for the seed
};

void extractFeatures(const Drawing& d, Features& f);

// Mic features of the last two bars.
struct MicFeatures {
  float onsetHist[kSteps] = {}; // onsets snapped to steps, normalized
  float rms = 0;                // 0..1
  float brightness = 0.5f;      // 0..1
  float onsetCount = 0;         // onsets in 2 bars / 32
  bool  valid = false;

  uint32_t hash() const;
};

// Blend: value = drawing * (1 - w) + mic * w. With an empty drawing the
// mic alone is used. Onsets never place notes directly, they only raise
// the probability (onsetBoost, proportional to w).
void blendMic(Features& f, const MicFeatures& m, float w);

} // namespace lm

#endif
