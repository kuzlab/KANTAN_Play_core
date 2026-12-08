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
bool generateClip(int slot, int styleIndex, const Features& f, uint32_t seed, Clip& out);

// Built-in test data so the machine plays right after boot.
void makeDefaultClip(int slot, int styleIndex, Clip& out);

// Re-resolves the GM program of a clip for another style (the clip keeps
// its candidate index, only the sound changes).
void applyStyleProgram(Clip& c, int styleIndex);

} // namespace lm

#endif
