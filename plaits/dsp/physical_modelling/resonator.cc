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
// Resonator, taken from Rings' code but with fixed position.

#include "plaits/dsp/physical_modelling/resonator.h"

#include <algorithm>

#include "stmlib/dsp/cosine_oscillator.h"
#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/units.h"
#include "stmlib/stmlib.h"

#include "plaits/dsp/engine/engine.h"
#include "plaits/resources.h"

namespace plaits {

using namespace std;
using namespace stmlib;

void Resonator::Init(float position, int resolution) {
  resolution_ = min(resolution, kMaxNumModes);
  
  CosineOscillator amplitudes;
  amplitudes.Init<COSINE_OSCILLATOR_APPROXIMATE>(position);
  
  for (int i = 0; i < resolution; ++i) {
    mode_amplitude_[i] = amplitudes.Next() * 0.25f;
  }
  
  fill(&mode_state_[0], &mode_state_[2 * kMaxNumModes], 0.0f);
}

inline float NthHarmonicCompensation(int n, float stiffness) {
  float stretch_factor = 1.0f;
  for (int i = 0; i < n - 1; ++i) {
    stretch_factor += stiffness;
    if (stiffness < 0.0f) {
      stiffness *= 0.93f;
    } else {
      stiffness *= 0.98f;
    }
  }
  return 1.0f / stretch_factor;
}

// x >= threshold, for a positive threshold, compared as the integers that
// share the floats' bits. Floats of either sign order the same way as those
// integers do against a positive threshold, so the answer is the float
// compare's for every value but NaN, which a mode frequency never is, and it
// avoids the VCMP and VMRS that stall this core.
static inline bool AtOrAbove(float x, float threshold) {
  union { float f; int32_t i; } a, b;
  a.f = x;
  b.f = threshold;
  return a.i >= b.i;
}

// The value of x, which GCC 4.8 then keeps in an FPU register. Without this,
// it reloads constants such as these from a literal pool in flash, at a few
// cycles each, every time it uses them in a loop.
static inline float InRegister(float x) {
#ifdef __arm__
  __asm__("" : "+t"(x));
#endif
  return x;
}

// The constants of OnePole::tan<FREQUENCY_FAST>().
struct TanConstants {
  float pi;
  float a;
  float b;
};

// One mode's coefficients, kModeBatchSize apart at `c`: g = tan(pi f), r + g
// with r = 1 / q, h, and the output gain. These are the coefficients
// ResonatorSvf::Process() works out from f and q, by the same operations and
// with its single divide, and g is OnePole::tan<FREQUENCY_FAST>(f), by the
// same operations.
static inline void PrepareMode(
    float f, float q, float gain, const TanConstants& k, float* c) {
  const float f2 = f * f;
  const float g = f * (k.pi + f2 * (k.a + k.b * f2));
  const float d = q + g + q * g * g;
  const float inverse = 1.0f / (q * d);
  const float r = d * inverse;
  c[0] = g;
  c[kModeBatchSize] = r + g;
  c[2 * kModeBatchSize] = q * q * inverse;
  c[3 * kModeBatchSize] = gain;
}

// One sample of one mode's band-pass, as ResonatorSvf::Process() runs it.
static inline float BandPass(
    float in, float g, float r_plus_g, float h, float& state_1, float& state_2) {
  const float hp = (in - r_plus_g * state_1 - state_2) * h;
  const float bp = g * hp + state_1;
  state_1 = g * hp + bp;
  const float lp = g * bp + state_2;
  state_2 = g * bp + lp;
  return bp;
}

STATIC_ASSERT(kModeBatchSize == 4, four_modes_per_batch);

// a * b, rounded to a float before it is added to anything: GCC cannot fuse
// this multiply into the add that follows.
static inline float Product(float a, float b) {
  float p = a * b;
#ifdef __arm__
  __asm__("" : "+t"(p));
#endif
  return p;
}

// The four modes of a batch, with the coefficients PrepareMode() wrote at
// `c`, as plain variables: GCC 4.8 does keep a batch's 24 coefficients and
// states in FPU registers, but as arrays it also copied them through the stack
// before and after every batch. A sum's first term is its plain product, which
// is what adding it to 0.0f gave but for the sign of a zero sum, and it is
// rounded on its own, so that GCC fuses the second term's multiply, not the
// first's, into the first add, as it did.
static inline void FilterBatch(
    const float* c, float* state, const float* in, float* out, size_t size) {
  const float g_0 = c[0], g_1 = c[1], g_2 = c[2], g_3 = c[3];
  const float rg_0 = c[4], rg_1 = c[5], rg_2 = c[6], rg_3 = c[7];
  const float h_0 = c[8], h_1 = c[9], h_2 = c[10], h_3 = c[11];
  const float a_0 = c[12], a_1 = c[13], a_2 = c[14], a_3 = c[15];
  float s1_0 = state[0], s1_1 = state[1], s1_2 = state[2], s1_3 = state[3];
  float s2_0 = state[4], s2_1 = state[5], s2_2 = state[6], s2_3 = state[7];
  while (size--) {
    const float x = *in++;
    float s = Product(a_0, BandPass(x, g_0, rg_0, h_0, s1_0, s2_0));
    s += a_1 * BandPass(x, g_1, rg_1, h_1, s1_1, s2_1);
    s += a_2 * BandPass(x, g_2, rg_2, h_2, s1_2, s2_2);
    s += a_3 * BandPass(x, g_3, rg_3, h_3, s1_3, s2_3);
    *out++ += s;
  }
  state[0] = s1_0; state[1] = s1_1; state[2] = s1_2; state[3] = s1_3;
  state[4] = s2_0; state[5] = s2_1; state[6] = s2_2; state[7] = s2_3;
}

// The same batch, its even modes summed into `even` and its odd ones into
// `odd`.
static inline void FilterBatchEvenOdd(
    const float* c,
    float* state,
    const float* in,
    float* even,
    float* odd,
    size_t size) {
  const float g_0 = c[0], g_1 = c[1], g_2 = c[2], g_3 = c[3];
  const float rg_0 = c[4], rg_1 = c[5], rg_2 = c[6], rg_3 = c[7];
  const float h_0 = c[8], h_1 = c[9], h_2 = c[10], h_3 = c[11];
  const float a_0 = c[12], a_1 = c[13], a_2 = c[14], a_3 = c[15];
  float s1_0 = state[0], s1_1 = state[1], s1_2 = state[2], s1_3 = state[3];
  float s2_0 = state[4], s2_1 = state[5], s2_2 = state[6], s2_3 = state[7];
  while (size--) {
    const float x = *in++;
    float s_even = Product(a_0, BandPass(x, g_0, rg_0, h_0, s1_0, s2_0));
    float s_odd = Product(a_1, BandPass(x, g_1, rg_1, h_1, s1_1, s2_1));
    s_even += a_2 * BandPass(x, g_2, rg_2, h_2, s1_2, s2_2);
    s_odd += a_3 * BandPass(x, g_3, rg_3, h_3, s1_3, s2_3);
    *even++ += s_even;
    *odd++ += s_odd;
  }
  state[0] = s1_0; state[1] = s1_1; state[2] = s1_2; state[3] = s1_3;
  state[4] = s2_0; state[5] = s2_1; state[6] = s2_2; state[7] = s2_3;
}

uint32_t Resonator::PrepareModes(
    float f0,
    float structure,
    float brightness,
    float damping) {
  float stiffness = Interpolate(lut_stiffness, structure, 64.0f);
  f0 *= NthHarmonicCompensation(3, stiffness);
  
  float harmonic = f0;
  float stretch_factor = 1.0f;
  float q_sqrt = SemitonesToRatio(damping * 79.7f);
  float q = 500.0f * q_sqrt * q_sqrt;
  brightness *= 1.0f - structure * 0.3f;
  brightness *= 1.0f - damping * 0.3f;
  float q_loss = brightness * (2.0f - brightness) * 0.85f + 0.15f;
  
  // Stiffness keeps its sign as it decays, so the decay factor is chosen once.
  const float stiffness_decay = stiffness < 0.0f ? 0.93f : 0.98f;
  TanConstants k;
  k.pi = InRegister(M_PI_F);
  k.a = InRegister(3.260e-01f * M_PI_POW_3);
  k.b = InRegister(1.823e-01f * M_PI_POW_5);
  const float nyquist = InRegister(0.499f);

  float* c = coefficients_;
  uint32_t at_nyquist = 0;
  uint32_t batch_bit = 1;
  int batch_counter = 0;
  int clamped = 0;
  for (int i = 0; i < resolution_; ++i) {
    float mode_frequency = harmonic * stretch_factor;
    if (AtOrAbove(mode_frequency, 0.499f)) {
      mode_frequency = nyquist;
      ++clamped;
    }
    const float mode_attenuation = 1.0f - mode_frequency * 2.0f;
    PrepareMode(
        mode_frequency,
        1.0f + mode_frequency * q,
        mode_amplitude_[i] * mode_attenuation,
        k,
        &c[batch_counter]);

    if (++batch_counter == kModeBatchSize) {
      if (clamped == kModeBatchSize) {
        at_nyquist |= batch_bit;
      }
      batch_bit <<= 1;
      c += 4 * kModeBatchSize;
      batch_counter = 0;
      clamped = 0;
    }

    stretch_factor += stiffness;
    // Negative stiffness decays faster, so that the partials do not fold back
    // into negative frequencies; positive stiffness adds a few extra partials
    // in the highest frequencies.
    stiffness *= stiffness_decay;
    harmonic += f0;
    q *= q_loss;
  }
  return at_nyquist;
}

// A batch whose four modes are all clamped at 0.499 is not filtered. Such
// modes are scaled by mode_attenuation = 0.002 and all ring on one tone near
// 21 kHz; at the top of the keyboard they are most of the modes, and filtering
// them cost about half of Modal's block. Skipping them (and clearing their
// state, so a mode that comes back below the clamp starts from rest) changes
// the output by about -39 dB at 20-22 kHz and -60 dB below 16 kHz at note 108.
static inline void ClearBatch(float* state) {
  fill(&state[0], &state[2 * kModeBatchSize], 0.0f);
}

void Resonator::Process(
    float f0,
    float structure,
    float brightness,
    float damping,
    const float* in,
    float* out,
    size_t size) {
  uint32_t at_nyquist = PrepareModes(f0, structure, brightness, damping);
  const float* c = coefficients_;
  float* state = mode_state_;
  for (int i = 0; i < resolution_ / kModeBatchSize; ++i) {
    if (at_nyquist & 1) {
      ClearBatch(state);
    } else {
      FilterBatch(c, state, in, out, size);
    }
    at_nyquist >>= 1;
    c += 4 * kModeBatchSize;
    state += 2 * kModeBatchSize;
  }
}

void Resonator::ProcessStereo(
    float f0,
    float structure,
    float brightness,
    float damping,
    const float* in,
    float* left,
    float* right,
    size_t size) {
  // Exact binary32 results of sqrtf(0.83f) and sqrtf(0.17f). The positions are
  // mirror images, so the odd-mode gains are the even-mode gains swapped.
  // Keeping these fixed values avoids four square roots on every audio block.
  const float even_left = 0x1.d27446p-1f;
  const float even_right = 0x1.a634bep-2f;
  const float odd_left = even_right;
  const float odd_right = even_left;

  // Batches start at mode multiples of kModeBatchSize, so a mode's parity is
  // its position's parity within the batch: the even modes are summed into
  // `left` and the odd ones into `right`, and the two sums are panned below.
  uint32_t at_nyquist = PrepareModes(f0, structure, brightness, damping);
  const float* c = coefficients_;
  float* state = mode_state_;
  for (int i = 0; i < resolution_ / kModeBatchSize; ++i) {
    if (at_nyquist & 1) {
      ClearBatch(state);
    } else {
      FilterBatchEvenOdd(c, state, in, left, right, size);
    }
    at_nyquist >>= 1;
    c += 4 * kModeBatchSize;
    state += 2 * kModeBatchSize;
  }

  // left and right hold the even- and odd-mode sums (they start at zero: the
  // voice clears both before rendering). Pan them to the two sides.
  for (size_t n = 0; n < size; ++n) {
    const float even = left[n];
    const float odd = right[n];
    left[n] = even_left * even + odd_left * odd;
    right[n] = even_right * even + odd_right * odd;
  }
}

}  // namespace plaits
