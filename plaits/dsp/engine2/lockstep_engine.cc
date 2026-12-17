// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Internal phase-locked-loop synthesis engine.
//
// The loop is proportional only: the follower runs at its own natural
// frequency, detuned from the lock ratio by TWIST, and the loop can pull it at
// most a fixed range (TIMBRE). Detuned within that range it locks, leaning in
// phase; beyond it the loop cannot hold and the follower slips cycles, slowly
// just past the edge (lurching), faster further out, until it buzzes. (Until
// the screen review, 2026-12, the loop had an integrator, which cancels any
// steady offset, so it nearly always ended locked.)

#include "plaits/dsp/engine2/lockstep_engine.h"

#include <algorithm>
#include <cmath>

#include "plaits/build_config.h"
#include "plaits/dsp/oscillator/sine_oscillator.h"
#include "stmlib/dsp/units.h"

namespace plaits {

using namespace std;
using namespace stmlib;

namespace {

struct LockRatio {
  int numerator;
  int denominator;
};

// The ratios deliberately mix subharmonics, simple consonances, and wide
// harmonic locks. Comparing divided phases makes every entry an actual PLL
// equilibrium rather than merely a pitch transposition.
const LockRatio kLockRatios[] = {
  { 1, 4 }, { 1, 3 }, { 1, 2 }, { 2, 3 }, { 3, 4 },
  { 1, 1 }, { 4, 3 }, { 3, 2 }, { 2, 1 }, { 5, 2 },
  { 3, 1 }, { 4, 1 }, { 5, 1 }, { 6, 1 }, { 8, 1 }
};

const int kNumLockRatios = sizeof(kLockRatios) / sizeof(kLockRatios[0]);

inline float Wrap(float phase) {
  phase -= static_cast<int>(phase);
  if (phase < 0.0f) {
    phase += 1.0f;
  }
  return phase;
}

inline float WrapBipolar(float phase) {
  phase = Wrap(phase + 0.5f);
  return phase - 0.5f;
}

inline float LimitAudio(float sample) {
  CONSTRAIN(sample, -1.0f, 1.0f);
  return sample;
}

}  // namespace

void LockstepEngine::Init(BufferAllocator* allocator) {
  Reset();
}

void LockstepEngine::Reset() {
  reference_phase_ = 0.0f;
  follower_phase_ = 0.0f;
  follower_frequency_ = 0.0f;
  detector_lp_ = 0.0f;
  loop_pull_ = 0.0f;
  reset_pending_ = true;
}

void LockstepEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  int ratio_index = static_cast<int>(
      parameters.harmonics * static_cast<float>(kNumLockRatios));
  if (ratio_index >= kNumLockRatios) {
    ratio_index = kNumLockRatios - 1;
  }
  const LockRatio& lock_ratio = kLockRatios[ratio_index];
  const float numerator = static_cast<float>(lock_ratio.numerator);
  const float denominator = static_cast<float>(lock_ratio.denominator);
  const float ratio = numerator / denominator;

  // Preserve the selected ratio at the top of the keyboard rather than
  // letting only the follower hit Nyquist and slip continuously.
  const float reference_ceiling = 0.22f / max(1.0f, ratio);
  const float base_reference_frequency = min(
      NoteToFrequency(parameters.note), reference_ceiling);
  const float base_target_frequency = base_reference_frequency * ratio;

  if (reset_pending_) {
    follower_frequency_ = base_target_frequency * 0.82f;
    reset_pending_ = false;
  }
  if (parameters.trigger & TRIGGER_RISING_EDGE) {
    // A trigger deliberately knocks the follower out of lock. The loop's
    // capture transient is part of the sound rather than a hidden reset.
    follower_phase_ = Wrap(
        follower_phase_ + 0.29f + 0.17f * parameters.accent);
    follower_frequency_ *= 0.70f + 0.16f * parameters.morph;
    detector_lp_ = 0.0f;
  }

  // TIMBRE: the most the loop can pull the follower, as a fraction of the
  // target frequency.
  const float pull_range = 0.004f + 0.12f * parameters.timbre * \
      parameters.timbre;
  // TWIST: the follower's natural detuning from the ratio, in units of the
  // pull range. Inside +-0.4 of noon the loop holds the gap (it locks,
  // leaning its phase); past that the gap grows as a fourth power, so the
  // slow, lurching slips just beyond the edge take up a wide arc of the knob,
  // at the same place whatever TIMBRE is.
  const float twist = (parameters.twist - 0.5f) * 2.0f;
  const float twist_excess = max(fabsf(twist) - 0.4f, 0.0f);
  const float twist_excess_2 = twist_excess * twist_excess;
  const float gap = fabsf(twist) < 0.4f
      ? fabsf(twist) * 2.5f
      : 1.0f + 225.0f * twist_excess_2 * twist_excess_2;
  // The most the blended detector can pull (1 for either pure shape, less
  // between), so gap 1 is exactly where the loop lets go.
  float detector_peak = 0.0f;
  for (int k = 0; k < 32; ++k) {
    const float e = (static_cast<float>(k) + 0.5f) * (1.0f / 64.0f);
    const float sine = Sine(8.0f + e);
    detector_peak = max(detector_peak,
        sine + (2.0f * e - sine) * parameters.morph);
  }
  const float detune = 1.0f + (twist < 0.0f ? -gap : gap) * pull_range * \
      detector_peak;
  const float kLoopCoefficient = 0.004f;
  const float shape = parameters.morph * (0.3f + 0.7f * parameters.morph);

  const float feedthrough_index = kLockstepFeedthrough * 0.25f;
  const float capture_octaves = 1.0f;
  const float capture_min_ratio = SemitonesToRatio(-12.0f * capture_octaves);
  const float capture_max_ratio = SemitonesToRatio(12.0f * capture_octaves);
  const float detector_smoothing = 0.002f + \
      0.075f * parameters.timbre * parameters.timbre;

  // In stereo the fading charge-pump AUX is dropped (it would collapse the
  // right channel at a clean lock). Instead the two channels are two locked
  // oscillators: the follower's OUT signal leans left (0.3) and a matching
  // soft-square shaping of the REFERENCE oscillator leans right (0.7). They
  // spread apart at non-integer ratios and converge as the loop locks; both
  // reach both channels (equal-power), so a mono sum stays in phase.
  float follower_left, follower_right, reference_left, reference_right;
  StereoPanGains(0.3f, &follower_left, &follower_right);
  StereoPanGains(0.7f, &reference_left, &reference_right);

  for (size_t i = 0; i < size; ++i) {
    float reference_frequency = base_reference_frequency;
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    if (parameters.frequency_offset) {
      reference_frequency += parameters.frequency_offset[i];
      CONSTRAIN(reference_frequency, parameters.extended_tzfm_active() ? -reference_ceiling : 0.0f, reference_ceiling);
    }
#endif
    const float target_frequency = reference_frequency * ratio;
    float capture_min = target_frequency * capture_min_ratio;
    float capture_max = target_frequency * capture_max_ratio;
#if PLAITS_BUILD_EXTENDED_TZFM
    if (parameters.extended_tzfm_active()) {
      // Signed centre with a finite capture width through zero. The controller
      // and its damping advance in wall time, allowing real acquisition lag.
      const float width = std::max(base_target_frequency * 0.05f,
          fabsf(target_frequency)) * (capture_max_ratio - 1.0f);
      capture_min = std::max(-0.45f, target_frequency - width);
      capture_max = std::min(0.45f, target_frequency + width);
    }
#endif
    reference_phase_ = Wrap(reference_phase_ + reference_frequency);

    // A sinusoidal detector has a soft, ambiguous capture region; a wrapped
    // phase detector has a broad but buzzy one. MORPH traverses the two.
    const float reference_compare = Wrap(reference_phase_ * numerator);
    const float follower_compare = Wrap(follower_phase_ * denominator);
    const float phase_error = WrapBipolar(
        reference_compare - follower_compare);
    const float sine_detector = Sine(8.0f + phase_error);
    const float saw_detector = phase_error * 2.0f;
    const float detector = sine_detector + \
        (saw_detector - sine_detector) * parameters.morph;

    // Proportional pull through the loop filter, at most pull_range of the
    // target either way, around the detuned natural frequency. Both follow
    // the instantaneous target, so the follower tracks FM.
    loop_pull_ += kLoopCoefficient * (detector - loop_pull_);
    follower_frequency_ = target_frequency * (detune + pull_range * loop_pull_);
    CONSTRAIN(follower_frequency_, capture_min, capture_max);

#if PLAITS_BUILD_EXTENDED_TZFM
    if (parameters.extended_tzfm_active()) {
      follower_phase_ = Wrap(follower_phase_ + TzfmLimit(
          follower_frequency_, 0.49f));
    } else
#endif
    follower_phase_ = Wrap(follower_phase_ + follower_frequency_);

    const float deadband = 0.012f + 0.055f * (1.0f - parameters.morph);
    const float charge = phase_error > deadband
        ? 1.0f
        : (phase_error < -deadband ? -1.0f : 0.0f);
    detector_lp_ += detector_smoothing * (charge - detector_lp_);

    // A little reference ripple leaks onto the follower's output phase (a
    // fixed amount), so a clean integer lock still has some movement.
    const float ripple = SineNoWrap(reference_compare);
    const float carrier = SineNoWrap(
        Wrap(follower_phase_ + feedthrough_index * ripple));
    const float soft_square = carrier / \
        (0.22f + 0.78f * fabsf(carrier));
    // MORPH sweeps the held tone from sine to soft square directly; loop error
    // still adds transient grit on top during acquisition.
    const float error_shape = shape + (1.0f - shape) * shape * min(
        1.0f, 4.0f * fabsf(phase_error));
    const float out_signal = \
        (carrier + (soft_square - carrier) * error_shape) * 0.78f;

    if ((PLAITS_STEREO_LOCKSTEP && parameters.stereo)) {
      // RIGHT carries the REFERENCE oscillator shaped through the same
      // soft-square + error_shape path as OUT, so the two channels are two
      // locked oscillators that spread on non-integer ratios and converge at
      // lock. The charge-pump AUX is dropped here (it fades to silence at a
      // clean lock and would collapse the right channel).
      const float reference_carrier = SineNoWrap(reference_phase_);
      const float reference_soft_square = reference_carrier / \
          (0.22f + 0.78f * fabsf(reference_carrier));
      const float reference_signal = (reference_carrier + \
          (reference_soft_square - reference_carrier) * error_shape) * 0.78f;
      out[i] = out_signal * follower_left + reference_signal * reference_left;
      aux[i] = out_signal * follower_right + reference_signal * reference_right;
    } else {
      out[i] = out_signal;
      // AUX exposes the charge-pump acquisition signal plus the audible
      // difference between reference and follower. It fades toward silence at
      // a clean 1:1 lock and remains active at harmonic/subharmonic ratios.
      const float reference = SineNoWrap(reference_phase_);
      aux[i] = LimitAudio(
          detector_lp_ * 0.58f + (reference - carrier) * 0.31f);
    }
  }
}

}  // namespace plaits
