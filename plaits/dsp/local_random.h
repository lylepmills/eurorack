// Copyright 2026 Rubato Audio.
// SPDX-License-Identifier: MIT
//
// stmlib::Random's generator, run on a local copy of its state.
//
// stmlib::Random keeps its state in a static member, which a per-sample loop
// reloads and stores on every draw. Taking a copy at the start of the loop
// and handing it back with Commit() at the end produces exactly the same
// sequence -- as long as nothing else draws from stmlib::Random in between.

#ifndef PLAITS_DSP_LOCAL_RANDOM_H_
#define PLAITS_DSP_LOCAL_RANDOM_H_

#include "stmlib/utils/random.h"

namespace plaits {

class LocalRandom {
 public:
  LocalRandom() : state_(stmlib::Random::state()) { }

  // stmlib::Random::GetWord().
  inline uint32_t GetWord() {
    state_ = state_ * 1664525L + 1013904223L;
    return state_;
  }

  // stmlib::Random::GetFloat().
  inline float GetFloat() {
    return static_cast<float>(GetWord()) / 4294967296.0f;
  }

  // GetFloat, with the generator's constants passed in, so that a caller
  // can hold them in registers (see Particle::RenderStereo).
  inline float GetFloat(uint32_t multiplier, uint32_t increment) {
    state_ = state_ * multiplier + increment;
#ifdef TEST
    return static_cast<float>(state_) / 4294967296.0f;
#else
    // On the module, one fixed-point VCVT with 32 fraction bits rather than
    // a VCVT and a multiply by 2^-32: the word is rounded to 24 bits the same
    // way, and the scaling is exact, so the result is the same.
    float result;
    __asm ("vmov %0, %1\n\tvcvt.f32.u32 %0, %0, #32"
        : "=t" (result) : "r" (state_));
    return result;
#endif  // TEST
  }

  inline void Commit() const { stmlib::Random::Seed(state_); }

 private:
  uint32_t state_;
};

}  // namespace plaits

#endif  // PLAITS_DSP_LOCAL_RANDOM_H_
