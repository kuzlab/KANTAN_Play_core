// SPDX-License-Identifier: MIT
// Rule based clip generation from drawing (and mic) features.

#ifndef KANPLAY_LM_GENERATOR_HPP
#define KANPLAY_LM_GENERATOR_HPP

#include "lm_core.hpp"
#include "lm_features.hpp"
#include "lm_music.hpp"

namespace lm {

// Seed from the quantized features and the target slot. When the mic is
// mixed in, its features are part of the seed too.
uint32_t makeSeed(const Features& f, int slot, const MicFeatures* mic);

// Generates a one-bar clip for `slot`. Returns false when there is nothing
// to build from (no drawing and no mic).
// With allowRoleBreak false the row keeps its usual role (no percussion in
// the upper row, no percussion-only clip in the rhythm row).
bool generateClip(int slot, int styleIndex, const Features& f, uint32_t seed, Clip& out,
                 bool allowRoleBreak = true);

// What a slot was generated from: the drawing (and mic) features and the
// seed. Kept per slot so the clip can be rebuilt in another style and
// restored after a reboot.
struct Recipe {
  Features f;
  uint32_t seed = 0;
  bool     valid = false;
  bool     fixedRole = false;   // built-in recipes keep the row's usual role
};

// Built-in recipe for every slot (a synthetic drawing per slot), so no slot
// is empty after boot.
void makeDefaultRecipe(int slot, Recipe& r);

// Builds the clip of `slot` in `styleIndex`. The style is mixed into the
// seed, so each style gives its own variation of the same drawing, and
// going back to a style gives back the same clip.
bool buildClip(int slot, int styleIndex, const Recipe& r, Clip& out);

// Re-resolves the GM program of a clip for another style (the clip keeps
// its candidate index, only the sound changes).
void applyStyleProgram(Clip& c, int styleIndex);

} // namespace lm

#endif
