// SPDX-License-Identifier: MIT
#if defined(KANPLAY_LIVEMACHINE) || defined(LM_HOST_TEST)

#include "lm_features.hpp"

#include <math.h>

namespace lm {

static constexpr int kColW = kCanvasW / kSteps;   // 20 px

void Drawing::beginStroke()
{
  if (nstrokes > 0 && strokeStart[nstrokes - 1] == npts) { return; } // empty stroke
  if (nstrokes >= kMaxStrokes) {
    // merge the newest strokes rather than dropping points
    return;
  }
  strokeStart[nstrokes++] = (uint16_t)npts;
}

void Drawing::addPoint(int x, int y, uint32_t t)
{
  if (nstrokes == 0) { beginStroke(); }
  if (npts >= kMaxPoints) { thin(); }
  pts[npts++] = Point{ (int16_t)clampv(x, 0, kCanvasW - 1), (int16_t)clampv(y, 0, kCanvasH - 1), t };
}

// Drop every second point of each stroke (keeping the first and last).
void Drawing::thin()
{
  int out = 0;
  for (int s = 0; s < nstrokes; ++s) {
    int b = strokeStart[s];
    int e = (s + 1 < nstrokes) ? strokeStart[s + 1] : npts;
    strokeStart[s] = (uint16_t)out;
    for (int i = b; i < e; ++i) {
      if (i == b || i == e - 1 || ((i - b) & 1) == 0) { pts[out++] = pts[i]; }
    }
  }
  npts = out;
}

static inline float dist(const Point& a, const Point& b)
{
  float dx = (float)(a.x - b.x), dy = (float)(a.y - b.y);
  return sqrtf(dx * dx + dy * dy);
}

void extractFeatures(const Drawing& d, Features& f)
{
  f = Features();
  f.points = d.npts;
  if (d.npts == 0) { return; }
  f.valid = true;

  int   count[kSteps] = {};
  float sumH[kSteps] = {};
  float sumV[kSteps] = {};
  int   nV[kSteps] = {};
  int   minY = kCanvasH, maxY = 0;
  float sumHeightAll = 0;

  for (int i = 0; i < d.npts; ++i) {
    const Point& p = d.pts[i];
    int c = clampv(p.x / kColW, 0, kSteps - 1);
    float h = 1.0f - (float)p.y / (float)(kCanvasH - 1);
    count[c]++;
    sumH[c] += h;
    sumHeightAll += h;
    if (p.y < minY) { minY = p.y; }
    if (p.y > maxY) { maxY = p.y; }
  }

  int   changes = 0, samples = 0;
  float closedBest = 0;
  float straightSum = 0, straightW = 0;

  for (int s = 0; s < d.nstrokes; ++s) {
    int b = d.strokeStart[s];
    int e = (s + 1 < d.nstrokes) ? d.strokeStart[s + 1] : d.npts;
    if (e - b < 2) { continue; }

    float len = 0;
    for (int i = b + 1; i < e; ++i) {
      float seg = dist(d.pts[i - 1], d.pts[i]);
      len += seg;
      uint32_t dt = d.pts[i].t - d.pts[i - 1].t;
      if (dt > 0 && dt < 200) {
        int c = clampv(d.pts[i].x / kColW, 0, kSteps - 1);
        sumV[c] += seg / (float)dt;   // px per ms
        nV[c]++;
      }
    }

    // direction changes on a 6 px resampled path, ignoring touch jitter
    float pdx = 0, pdy = 0; bool havePrev = false;
    int anchor = b;
    for (int i = b + 1; i < e; ++i) {
      if (dist(d.pts[anchor], d.pts[i]) < 6.0f) { continue; }
      float dx = (float)(d.pts[i].x - d.pts[anchor].x);
      float dy = (float)(d.pts[i].y - d.pts[anchor].y);
      float n = sqrtf(dx * dx + dy * dy);
      dx /= n; dy /= n;
      if (havePrev) {
        ++samples;
        if (dx * pdx + dy * pdy < 0.7071f) { ++changes; }   // > 45 degrees
      }
      pdx = dx; pdy = dy; havePrev = true;
      anchor = i;
    }

    float ends = dist(d.pts[b], d.pts[e - 1]);
    if (len > 80.0f) {
      float cl = 1.0f - ends / (0.2f * len);
      if (cl > closedBest) { closedBest = cl; }
    }
    if (len > 40.0f) {
      straightSum += (ends / len) * len;
      straightW += len;
    }
  }

  int maxCount = 1;
  for (int c = 0; c < kSteps; ++c) { if (count[c] > maxCount) { maxCount = count[c]; } }
  int occupied = 0;
  for (int c = 0; c < kSteps; ++c) {
    f.occupied[c] = count[c] > 0;
    if (count[c]) {
      ++occupied;
      f.density[c] = (float)count[c] / (float)maxCount;
      f.height[c] = sumH[c] / (float)count[c];
    }
    if (nV[c]) { f.speed[c] = clampv((sumV[c] / nV[c]) / 1.5f, 0.0f, 1.0f); }
    else if (count[c]) { f.speed[c] = 0.3f; }   // tapped dots
  }

  f.fill = occupied / (float)kSteps;
  // changes per resampled point (6 px): a zigzag with ~100 px teeth -> ~0.7
  f.jagged = samples ? clampv((float)changes / (float)samples * 12.0f, 0.0f, 1.0f) : 0.0f;
  f.vspan = (maxY - minY) / (float)(kCanvasH - 1);
  f.closed = clampv(closedBest, 0.0f, 1.0f);
  f.straight = straightW > 0 ? clampv(straightSum / straightW, 0.0f, 1.0f) : 0.0f;
  f.meanHeight = sumHeightAll / (float)d.npts;

  // peaks / valleys over the occupied columns in order
  int cols[kSteps]; int n = 0;
  for (int c = 0; c < kSteps; ++c) { if (f.occupied[c]) { cols[n++] = c; } }
  static constexpr float margin = 0.03f;
  for (int i = 0; i < n; ++i) {
    float h = f.height[cols[i]];
    float l = (i > 0) ? f.height[cols[i - 1]] : -1.0f;
    float r = (i + 1 < n) ? f.height[cols[i + 1]] : -1.0f;
    bool hasL = i > 0, hasR = i + 1 < n;
    if (!hasL && !hasR) { continue; }
    bool peak = (!hasL || h > l + margin) && (!hasR || h > r + margin);
    bool valley = (!hasL || h < l - margin) && (!hasR || h < r - margin);
    if (peak) { f.peaks |= (uint16_t)(1u << cols[i]); }
    if (valley) { f.valleys |= (uint16_t)(1u << cols[i]); }
  }
}

uint32_t Features::hash() const
{
  uint32_t h = 0x811C9DC5u;
  for (int c = 0; c < kSteps; ++c) {
    h = hashMix(h, (uint32_t)(density[c] * 4.0f + 0.5f));
    h = hashMix(h, (uint32_t)(height[c] * 4.0f + 0.5f));
  }
  h = hashMix(h, (uint32_t)(jagged * 8.0f + 0.5f));
  h = hashMix(h, (uint32_t)(closed * 4.0f + 0.5f));
  h = hashMix(h, (uint32_t)(straight * 4.0f + 0.5f));
  h = hashMix(h, (uint32_t)(vspan * 4.0f + 0.5f));
  return h;
}

uint32_t MicFeatures::hash() const
{
  uint32_t h = 0x01000193u;
  for (int c = 0; c < kSteps; ++c) { h = hashMix(h, (uint32_t)(onsetHist[c] * 4.0f + 0.5f)); }
  h = hashMix(h, (uint32_t)(rms * 8.0f));
  h = hashMix(h, (uint32_t)(brightness * 8.0f));
  return h;
}

void blendMic(Features& f, const MicFeatures& m, float w)
{
  if (!m.valid || w <= 0.0f) { return; }
  w = clampv(w, 0.0f, 1.0f);

  if (!f.valid) {
    // drawing is empty: build the features from the mic alone
    f = Features();
    f.valid = true;
    int occ = 0;
    for (int c = 0; c < kSteps; ++c) {
      f.density[c] = m.onsetHist[c];
      f.occupied[c] = m.onsetHist[c] > 0.05f;
      if (f.occupied[c]) { ++occ; }
      f.height[c] = m.brightness;
      f.speed[c] = m.rms;
      f.onsetBoost[c] = m.onsetHist[c] * w;
      if (m.onsetHist[c] > 0.5f) { f.peaks |= (uint16_t)(1u << c); }
    }
    f.fill = occ / (float)kSteps;
    f.vspan = m.brightness * 0.6f;
    f.jagged = m.onsetCount;
    f.straight = 1.0f - m.onsetCount;
    f.meanHeight = m.brightness;
    f.points = occ;
    return;
  }

  for (int c = 0; c < kSteps; ++c) {
    f.speed[c] = f.speed[c] * (1.0f - w) + m.rms * w;
    if (f.occupied[c]) { f.height[c] = f.height[c] * (1.0f - w) + m.brightness * w; }
    f.onsetBoost[c] = m.onsetHist[c] * w * 0.6f;
  }
  f.meanHeight = f.meanHeight * (1.0f - w) + m.brightness * w;
  f.vspan = f.vspan * (1.0f - w) + m.brightness * 0.6f * w;
  f.jagged = f.jagged * (1.0f - w) + m.onsetCount * w;
}

} // namespace lm

#endif
