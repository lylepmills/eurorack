// Copyright 2016 Emilie Gillet.
//
// Author: Emilie Gillet (emilie.o.gillet@gmail.com)
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// 
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
// 
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.
// 
// See http://creativecommons.org/licenses/MIT/ for more information.
//
// -----------------------------------------------------------------------------
//
// Random impulse train processed by a resonant filter.

#ifndef PLAITS_DSP_NOISE_PARTICLE_H_
#define PLAITS_DSP_NOISE_PARTICLE_H_

#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/filter.h"
#include "stmlib/utils/random.h"

#include "plaits/dsp/chords/chord_snap.h"
#include "plaits/dsp/copyable_svf.h"
#include "plaits/dsp/local_random.h"

namespace plaits {

// An empty asm that claims to change two integers and a float: the compiler
// must then keep them in registers instead of rematerializing the constants.
// Only the block renders pin them. In the FM path, where the engine's own
// per-sample loop inlines the one-sample renders, the pinned float made
// GCC 4.8's reload fail with an internal compiler error.
#if defined(__arm__)
#define PLAITS_PARTICLE_PIN(a, b, f) __asm ("" : "+r" (a), "+r" (b), "+t" (f))
#else
#define PLAITS_PARTICLE_PIN(a, b, f)
#endif

#if defined(__GNUC__) && !defined(__clang__)
#define PLAITS_PARTICLE_BLOCK \
    __attribute__((noinline, optimize("no-unroll-loops")))
#else
#define PLAITS_PARTICLE_BLOCK __attribute__((noinline))
#endif

// The controls every particle shares for one block. The two values the pitch
// randomization derives from them, 1 / q and Sqrt(density), are worked out
// here once per block rather than once per particle: each was a VDIV or a
// VSQRT, 14 cycles apiece on the M4, and all six particles randomize in the
// same block when a trigger arrives.
// Each particle's random pitch can snap to a chord: set `chord` to a
// ChordSnap, or NULL to leave it free.
struct ParticleControls {
  float density;
  float gain;
  float frequency;
  float spread;
  float q;
  float r;  // 1 / q
  float sqrt_density;  // stmlib::Sqrt(density)
  const ChordSnap* chord;
};

class Particle {
 public:
  Particle() { }
  ~Particle() { }

  inline void Init() {
    pre_gain_ = 0.0f;
    filter_.Init();
  }
  
  template<bool pin_constants>
  inline void Render(
      bool sync,
      const ParticleControls& c,
      float* out,
      float* aux,
      size_t size) {
    LocalRandom random;  // see local_random.h
    float u = random.GetFloat();
    if (sync) {
      u = c.density;
    }
    bool can_radomize_frequency = true;
    CopyableSvf filter = filter_;
    float pre_gain = pre_gain_;
    // Locals that the stores to the output can't alias, and constants pinned
    // in registers: otherwise GCC reloads each of them every sample.
    const float density = c.density;
    const float gain = c.gain;
    uint32_t multiplier = 1664525U;
    uint32_t increment = 1013904223U;
    float zero = 0.0f;
    if (pin_constants) {
      PLAITS_PARTICLE_PIN(multiplier, increment, zero);
    }
    while (size--) {
      float s = zero;
      if (u <= density) {
        s = u * gain;
        if (can_radomize_frequency) {
          Randomize(c, &random, &filter, &pre_gain);
          // Keep the cutoff constant for this whole block.
          can_radomize_frequency = false;
        }
      }
      *aux++ += s;
      *out++ += filter.Process<stmlib::FILTER_MODE_BAND_PASS>(pre_gain * s);
      u = random.GetFloat(multiplier, increment);
    }
    filter_ = filter;
    pre_gain_ = pre_gain;
    random.Commit();
  }

  // alt firmware: stereo variant - the band-pass filtered particle is
  // multiply-accumulated into both channels with a pair of pan gains, and
  // the raw pulses are not sent anywhere.
  template<bool pin_constants>
  inline void RenderStereo(
      bool sync,
      const ParticleControls& c,
      float left_gain,
      float right_gain,
      float* left,
      float* right,
      size_t size) {
    LocalRandom random;  // see local_random.h
    float u = random.GetFloat();
    if (sync) {
      u = c.density;
    }
    bool can_radomize_frequency = true;
    CopyableSvf filter = filter_;
    float pre_gain = pre_gain_;
    // Locals that the stores to the output can't alias, and constants pinned
    // in registers: otherwise GCC reloads each of them every sample.
    const float density = c.density;
    const float gain = c.gain;
    uint32_t multiplier = 1664525U;
    uint32_t increment = 1013904223U;
    float zero = 0.0f;
    if (pin_constants) {
      PLAITS_PARTICLE_PIN(multiplier, increment, zero);
    }
    while (size--) {
      float s = zero;
      if (u <= density) {
        s = u * gain;
        if (can_radomize_frequency) {
          Randomize(c, &random, &filter, &pre_gain);
          // Keep the cutoff constant for this whole block.
          can_radomize_frequency = false;
        }
      }
      const float bp = filter.Process<stmlib::FILTER_MODE_BAND_PASS>(pre_gain * s);
      *left++ += left_gain * bp;
      *right++ += right_gain * bp;
      u = random.GetFloat(multiplier, increment);
    }
    filter_ = filter;
    pre_gain_ = pre_gain;
    random.Commit();
  }

  // A whole block, out of line: inlined six times into the engine's Render,
  // each particle's loop shared the registers with the engine's own state
  // and cost more per sample. Not unrolled: unrolling copied the whole loop,
  // randomization included, for 2.2 KB of flash and no measurable speed. The
  // FM path, which renders one sample per call, keeps the inline versions
  // above.
  PLAITS_PARTICLE_BLOCK void RenderBlock(
      bool sync,
      const ParticleControls& c,
      float* out,
      float* aux,
      size_t size) {
    Render<true>(sync, c, out, aux, size);
  }

  PLAITS_PARTICLE_BLOCK void RenderStereoBlock(
      bool sync,
      const ParticleControls& c,
      float left_gain,
      float right_gain,
      float* left,
      float* right,
      size_t size) {
    RenderStereo<true>(sync, c, left_gain, right_gain, left, right, size);
  }

 private:
  // A new random pitch, then the band-pass and gain for it.
  inline void Randomize(
      const ParticleControls& c,
      LocalRandom* random,
      CopyableSvf* filter,
      float* pre_gain) {
    const float u = 2.0f * random->GetFloat() - 1.0f;
    float semitones = c.spread * u;
    if (c.chord) {
      semitones = c.chord->Process(semitones);
    }
    const float f = std::min(
        stmlib::SemitonesToRatio(semitones) * c.frequency,
        0.25f);
    *pre_gain = 0.5f / stmlib::Sqrt(c.q * f * c.sqrt_density);
    filter->set_f_r<stmlib::FREQUENCY_DIRTY>(f, c.r);
  }

  // A plain-struct filter (stmlib::Svf's arithmetic) so the render loops can
  // run it, and pre_gain_, from locals: as members they were reloaded and
  // stored every sample. See copyable_svf.h.
  float pre_gain_;
  CopyableSvf filter_;
  
  DISALLOW_COPY_AND_ASSIGN(Particle);
};

}  // namespace plaits

#endif  // PLAITS_DSP_NOISE_PARTICLE_H_
