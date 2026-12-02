// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// The wave scroll: one canonical sweep through the basic waveforms, shared by
// every engine (and screen) that fades between them, so a control that
// "scrolls the waves" behaves and looks the same everywhere.
//
//   s = 0  sine      s = 1  triangle      s = 2  saw      s = 3  square
//   s = 4  narrow pulse (2% duty)
//
// Each step is a change of SHAPE, not a crossfade between unrelated waves,
// and every stage shares one phase convention (phase 0 is the wave's trough
// or falling edge, so the shapes line up):
//   0..1  sine -> triangle   -cos and the triangle share trough (0) and peak
//                             (0.5), so the curve straightens in place
//   1..2  triangle -> saw    the peak slides from 0.5 to the end of the
//                             cycle: the falling side steepens into the edge
//   2..3  saw -> square      a square is the saw minus the same saw half a
//                             cycle on, saw(p) - saw(p + 1/2): the shifted
//                             copy has its even harmonics inverted, so the
//                             difference cancels the evens and doubles the
//                             odds. The copy is taken through a high-pass
//                             that tracks the pitch, its cutoff falling from
//                             far above the top harmonic to zero, so the
//                             high evens cancel first and the octave last
//                             (a plain blend, saw - q copy, fades every even
//                             harmonic together and sounds like a
//                             crossfade). In the wave, a step appears at
//                             mid-cycle and its tail lengthens into a plateau
//   3..4  square -> pulse    the high part narrows from 50% to 2%
//
// WaveScrollOscillator is the audio version: VariableShapeOscillator (band-
// limited, from Plaits' VA engines) for triangle..saw, with a phase-locked
// sine for the first stage. From 2 to 4 it holds the saw and subtracts its
// own band-limited copy, locked to the saw's phase: high-passed at 2..3, and
// at 3..4 moved to saw(p + 1 - pw), which makes the same pulse as Mutable's,
// DC-free by construction, so nothing switches at s = 3. WaveScrollShape()
// is the naive version of the same curve for things laid out in space (a
// strike shape on a string).
//
// The firmware links none of libm's sinf, cosf, expf or sqrtf, so this file
// uses Plaits' sine table, stmlib's Sqrt and WaveScrollExp() below instead.

#ifndef PLAITS_DSP_OSCILLATOR_WAVE_SCROLL_H_
#define PLAITS_DSP_OSCILLATOR_WAVE_SCROLL_H_

#include <algorithm>
#include <cmath>

#include "plaits/dsp/oscillator/sine_oscillator.h"
#include "plaits/dsp/oscillator/variable_shape_oscillator.h"
#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/parameter_interpolator.h"
#include "stmlib/dsp/polyblep.h"

namespace plaits {

const float kWaveScrollMax = 4.0f;
const float kWaveScrollNarrowest = 0.02f;  // the pulse's duty cycle at s = 4

// e^x for x <= 0 (and modestly above), to about 2e-7: 2^(x log2 e) split into
// an exponent, set directly in the float's bits, and a quintic for the
// fraction. Only the naive curve's 2..3 stage needs it, twice per point, so
// it is kept out of line to save the flash of a second copy.
__attribute__((noinline)) inline float WaveScrollExp(float x) {
  const float y = x * 1.44269504f;
  if (y < -126.0f) return 0.0f;
  int integral = static_cast<int>(y);
  if (static_cast<float>(integral) > y) --integral;
  const float f = y - static_cast<float>(integral);
  union {
    float f;
    uint32_t i;
  } scale;
  scale.i = static_cast<uint32_t>(integral + 127) << 23;
  return scale.f * (((((0.0018762343f * f + 0.008992595f) * f +
      0.055823583f) * f + 0.24015455f) * f + 0.69315296f) * f + 1.0f);
}

// Where the triangle's peak (1..2) or the pulse's rising edge (3..4) sits;
// 0.5 between.
inline float WaveScrollPulseWidth(float s) {
  if (s < 2.0f) return 0.5f + 0.5f * (std::max(s, 1.0f) - 1.0f);
  if (s < 3.0f) return 0.5f;
  return 0.5f + (0.5f - kWaveScrollNarrowest) * (std::min(s, 4.0f) - 3.0f);
}

// The 2..3 high-pass cutoff, in harmonics of the note, at q (0 at the saw, 1
// at the square): infinite at the saw (none of the copy), 4 halfway, 0 at
// the square (all of it).
inline float WaveScrollCutoff(float q) {
  if (q <= 0.0f) return 1.0e9f;
  if (q >= 1.0f) return 0.0f;
  const float r = (1.0f - q) / q;
  return 4.0f * r * stmlib::Sqrt(r);
}

// The naive curve at `phase` in [0, 1), for shapes laid out in space.
inline float WaveScrollShape(float s, float phase) {
  s = std::min(std::max(s, 0.0f), kWaveScrollMax);
  phase -= floorf(phase);
  const float saw = 2.0f * phase - 1.0f;
  if (s < 1.0f) {
    const float sine = -Sine(phase + 0.25f);
    const float triangle = phase < 0.5f
        ? -1.0f + 4.0f * phase : 3.0f - 4.0f * phase;
    return sine + (triangle - sine) * s;
  }
  const float pw = WaveScrollPulseWidth(s);
  if (s < 2.0f) {
    return phase < pw
        ? -1.0f + 2.0f * phase / pw
        : 1.0f - 2.0f * (phase - pw) / (1.0f - pw);
  }
  if (s < 3.0f) {
    // The copy (phase u), high-passed (one pole, time constant tau cycles),
    // in its steady state: its edge through the filter decays as exp(-u/tau).
    float u = phase + 0.5f;
    u -= floorf(u);
    const float tau = 1.0f / (6.2831853f * WaveScrollCutoff(s - 2.0f));
    if (tau < 1.0e-4f) return saw;
    if (tau > 1.0e3f) return saw - (2.0f * u - 1.0f);
    const float a = 2.0f / (1.0f - WaveScrollExp(-1.0f / tau));
    return saw - (2.0f * tau - a * WaveScrollExp(-u / tau));
  }
  // The pulse, less its average (1 - 2 pw), so a narrow pulse has no DC.
  return (phase < pw ? -1.0f : 1.0f) - (1.0f - 2.0f * pw);
}

// The 3..4 stage's gain for a pulse of width pw (the high part 1 - pw).
inline float WaveScrollPulseGain(float pw) {
  const float duty = 1.0f - pw;
  return 0.57735f / std::max(0.1f, 2.0f * stmlib::Sqrt(duty * (1.0f - duty)));
}

// A gain that keeps the scroll at the saw's loudness (RMS) all the way.
inline float WaveScrollGain(float s) {
  s = std::min(std::max(s, 0.0f), kWaveScrollMax);
  if (s < 1.0f) return 0.57735f / (0.70711f + (0.57735f - 0.70711f) * s);
  if (s < 2.0f) return 1.0f;
  if (s < 3.0f) {
    // Summed over the harmonics (|1 - (-1)^n HP(n)|^2 / n^2) offline, in
    // sixteenths of the stage.
    static const float kSawToSquare[17] = {
        1.00000f, 0.99802f, 0.99366f, 0.98698f, 0.97753f, 0.96457f,
        0.94706f, 0.92349f, 0.89172f, 0.84878f, 0.79166f, 0.72249f,
        0.65542f, 0.60824f, 0.58525f, 0.57816f, 0.57734f };
    const float x = (s - 2.0f) * 16.0f;
    const int i = std::min(static_cast<int>(x), 15);
    return kSawToSquare[i] + (kSawToSquare[i + 1] - kSawToSquare[i]) * (x - i);
  }
  return WaveScrollPulseGain(WaveScrollPulseWidth(s));
}

class WaveScrollOscillator {
 public:
  void Init() {
    shape_.Init();
    phase_ = 0.0f;
    amplitude_ = 0.0f;
    // The copy's phase runs exactly as VariableShapeOscillator's: the same
    // frequency interpolation from the same starting value.
    frequency_ = 0.01f;
    copy_phase_ = 0.0f;
    copy_offset_ = 0.5f;
    copy_next_sample_ = 0.0f;
    hp_coefficient_ = 1.0f;
    hp_state_ = 0.0f;
  }

  // Renders (replacing) `size` samples of the scroll at position s, scaled by
  // `amplitude` and kept at the saw's loudness.
  void Render(float frequency, float s, float amplitude, float* out, size_t size) {
    s = std::min(std::max(s, 0.0f), kWaveScrollMax);
    const float f = std::min(frequency, kMaxFrequency);
    float pw = WaveScrollPulseWidth(s);
    float shape_gain = WaveScrollGain(s);
    // The amplitude ramps across the block from where the last block left
    // it, as Plaits' oscillators do; a per-block step would buzz under a
    // fast-moving envelope.
    const float step = (amplitude - amplitude_) / static_cast<float>(size);
    float a = amplitude_;
    amplitude_ = amplitude;

    // The copy: its offset d (in cycles) and the high-pass's coefficient (0
    // passes everything, 1 nothing).
    float d = 0.5f, hp = 1.0f;
    if (s >= 3.0f) {
      // VariableShapeOscillator keeps the pulse at least two samples wide
      // (and square from a quarter of the sample rate up); the gain follows
      // the pulse actually played. The copy's edge is its rising edge.
      pw = f >= 0.25f ? 0.5f : std::min(pw, 1.0f - 2.0f * f);
      shape_gain = WaveScrollPulseGain(pw);
      d = 1.0f - pw;
      hp = 0.0f;
    } else if (s >= 2.0f) {
      const float x = WaveScrollCutoff(s - 2.0f) * f;
      if (x <= 0.0f) {
        hp = 0.0f;
      } else if (x < 0.5f) {
        const float sn = Sine(0.5f * x);  // sin(pi x)
        hp = sn / (sn + Sine(0.5f * x + 0.25f));  // tan / (1 + tan)
      }
    }
    // The triangle (sine stage included) up to 2, then the saw held under
    // the copy (pw only steers the edge tracking at waveshape 0.5; 1 matches
    // the 1..2 stage's end).
    if (s >= 2.0f) shape_.Render(frequency, 1.0f, 0.5f, out, size);
    else shape_.Render(frequency, pw, 0.0f, out, size);

    stmlib::ParameterInterpolator fm(&frequency_, f, size);
    if (s < 2.0f) {
      // The copy is unused: only its phase runs, so it stays locked to the
      // saw, and it waits silent (the high-pass shut) at the stage's start.
      // (Its pending edge correction is dropped; it is next heard through
      // that shut filter, which removes it.)
      float copy_phase = copy_phase_;
      for (size_t i = 0; i < size; ++i) {
        copy_phase += fm.Next();
        if (copy_phase >= 1.0f) copy_phase -= 1.0f;
        phase_ += frequency;
        if (phase_ >= 1.0f) phase_ -= 1.0f;
        float sample = out[i];
        if (s < 1.0f) {
          // The sine is locked to the oscillator's own phase (trough at 0).
          const float sine = -Sine(phase_ + 0.25f);
          sample = sine + (sample - sine) * s;
        }
        a += step;
        out[i] = sample * a * shape_gain;
      }
      copy_phase_ = copy_phase;
      copy_offset_ = 0.5f;
      copy_next_sample_ = Wrap(copy_phase + 0.5f);
      hp_coefficient_ = 1.0f;
      hp_state_ = 0.0f;
      return;
    }
    stmlib::ParameterInterpolator offset(&copy_offset_, d, size);
    stmlib::ParameterInterpolator hp_modulation(&hp_coefficient_, hp, size);
    float copy_phase = copy_phase_;
    float next_sample = copy_next_sample_;
    float hp_state = hp_state_;
    float previous_u = Wrap(copy_phase + copy_offset_);
    float previous_offset = copy_offset_;

    for (size_t i = 0; i < size; ++i) {
      const float fi = fm.Next();
      const float o = offset.Next();
      copy_phase += fi;
      if (copy_phase >= 1.0f) copy_phase -= 1.0f;
      // The copy's own phase u, and its band-limited (polyBLEP) falling edge
      // at u = 0, one sample late as in VariableShapeOscillator. The offset
      // can move against the phase, so its edge can run backwards.
      const float u = Wrap(copy_phase + o);
      const float increment = fi + (o - previous_offset);
      previous_offset = o;
      float this_sample = next_sample;
      next_sample = 0.0f;
      if (u < previous_u - 0.5f && increment > 0.0f) {
        const float t = std::min(u / increment, 1.0f);
        this_sample -= stmlib::ThisBlepSample(t);
        next_sample -= stmlib::NextBlepSample(t);
      } else if (u > previous_u + 0.5f && increment < 0.0f) {
        const float t = std::min((1.0f - u) / -increment, 1.0f);
        this_sample += stmlib::ThisBlepSample(t);
        next_sample += stmlib::NextBlepSample(t);
      }
      next_sample += u;
      previous_u = u;
      float copy_sample = 2.0f * this_sample - 1.0f;
      // The high-pass (one pole, zero-delay). The state leaks a little: the
      // copy has no DC, and a state frozen when the cutoff reaches zero would
      // otherwise hold one.
      const float c = hp_modulation.Next();
      const float v = (copy_sample - hp_state) * c;
      const float lp = v + hp_state;
      hp_state = (lp + v) * 0.999f;
      copy_sample -= lp;

      phase_ += frequency;
      if (phase_ >= 1.0f) phase_ -= 1.0f;
      a += step;
      out[i] = (out[i] - copy_sample) * a * shape_gain;
    }
    copy_phase_ = copy_phase;
    copy_next_sample_ = next_sample;
    // (Flushed long before the leak reaches denormals, which are slow.)
    hp_state_ = fabsf(hp_state) < 1.0e-15f ? 0.0f : hp_state;
  }

 private:
  static inline float Wrap(float x) { return x >= 1.0f ? x - 1.0f : x; }

  VariableShapeOscillator shape_;
  float phase_;
  float amplitude_;
  float frequency_;
  float copy_phase_;
  float copy_offset_;
  float copy_next_sample_;
  float hp_coefficient_;
  float hp_state_;
};

}  // namespace plaits

#endif  // PLAITS_DSP_OSCILLATOR_WAVE_SCROLL_H_
