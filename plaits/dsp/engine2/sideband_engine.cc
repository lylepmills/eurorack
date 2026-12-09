// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Finite discrete-summation-formula sideband engine.

#include "plaits/dsp/engine2/sideband_engine.h"
#include "plaits/build_config.h"

#include <algorithm>
#include <cmath>

#include "plaits/dsp/oscillator/sine_oscillator.h"
#include "stmlib/dsp/units.h"

namespace plaits {

using namespace std;
using namespace stmlib;

namespace {

const float kSidebandSemitonesPerDb = 1.9931569f;  // 12 * log2(10) / 20

inline float WrapPhase(float phase) {
  return phase - static_cast<int>(phase);
}

struct DsfParameters {
  float rolloff;
  float rolloff_n;
  float weight_sum;
  float make_up;
  int count;
};

DsfParameters PrepareDsf(float rolloff, int count) {
  DsfParameters parameters;
  parameters.rolloff = rolloff;
  parameters.rolloff_n = 1.0f;
  parameters.count = count;
  for (int i = 0; i < count; ++i) {
    parameters.rolloff_n *= rolloff;
  }
  parameters.weight_sum = (1.0f - parameters.rolloff_n) / \
      (1.0f - rolloff);
  // The bank is normalised by its weight sum, its peak, so a bank of many
  // partials is much quieter than one partial. Make up half of that loudness
  // gap in dB: sqrt(weight_sum / rms_sum), exactly 1 for a single partial.
  // The sum of squares is the same geometric series in rolloff^2.
  const float rolloff_sq = rolloff * rolloff;
  const float sum_sq = (1.0f - parameters.rolloff_n * parameters.rolloff_n) /
      (1.0f - rolloff_sq);
  parameters.make_up = Sqrt(parameters.weight_sum / Sqrt(sum_sq));
  return parameters;
}

// Normalized finite geometric sinusoid bank:
//   sum(k=0..count-1, rolloff^k * sin(carrier + direction * k * band))
// The closed form costs a fixed amount regardless of partial count. Rolloff is
// capped away from one by the caller, and the explicit denominator guard keeps
// the cancellation case finite.
float FiniteDsf(
    float carrier_sin,
    float carrier_cos,
    float band_sin,
    float band_cos,
    float band_phase,
    const DsfParameters& parameters,
    float direction) {
  const float signed_band_sin = direction * band_sin;
  const float n_phase = WrapPhase(
      band_phase * static_cast<float>(parameters.count));
  const float n_sin = direction * SineNoWrap(n_phase);
  const float n_cos = SineNoWrap(n_phase + 0.25f);

  const float denominator = max(
      1.0e-5f,
      1.0f - 2.0f * parameters.rolloff * band_cos + \
      parameters.rolloff * parameters.rolloff);
  const float a = 1.0f - parameters.rolloff_n * n_cos;
  const float c = 1.0f - parameters.rolloff * band_cos;
  const float d = parameters.rolloff * signed_band_sin;
  const float real = (a * c + \
      parameters.rolloff_n * n_sin * d) / denominator;
  const float imaginary = (a * d - \
      parameters.rolloff_n * n_sin * c) / denominator;
  return (carrier_sin * real + carrier_cos * imaginary) / \
      parameters.weight_sum;
}

int GuardPartialCount(
    float carrier_frequency,
    float sideband_frequency,
    int requested,
    float direction) {
  while (requested > 1) {
    const float last_frequency = fabsf(
        carrier_frequency + direction * \
        static_cast<float>(requested - 1) * sideband_frequency);
    if (last_frequency <= 0.24f) {
      break;
    }
    --requested;
  }
  return requested;
}

// The per-partial ratio that puts the last of `count` partials `end_db` below
// the first: 10^(end_db / 20 / (count - 1)), through the pitch-ratio table
// (end_db / 20 decades = end_db * 12 * log2(10) / 20 semitones).
inline float CountRolloff(float end_db, int count) {
  if (count < 2) return 0.0f;
  return SemitonesToRatio(
      end_db * kSidebandSemitonesPerDb / static_cast<float>(count - 1));
}

}  // namespace

void SidebandEngine::Init(BufferAllocator* allocator) {
  Reset();
}

void SidebandEngine::Reset() {
  carrier_phase_ = 0.0f;
  sideband_phase_ = 0.0f;
}

void SidebandEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  if (parameters.trigger & TRIGGER_RISING_EDGE) {
    carrier_phase_ = 0.0f;
    sideband_phase_ = 0.0f;
  }

  const float carrier_frequency = min(
      0.24f, NoteToFrequency(parameters.note));
  const float spacing = 0.125f + 2.875f * \
      parameters.harmonics * parameters.harmonics;
  const float sideband_frequency = carrier_frequency * spacing;
  const int requested_count = 1 + static_cast<int>(
      23.999f * parameters.morph);
  const int upper_count = GuardPartialCount(
      carrier_frequency, sideband_frequency, requested_count, 1.0f);
  const int lower_count = GuardPartialCount(
      carrier_frequency, sideband_frequency, requested_count, -1.0f);

  const float base_rolloff = 0.08f + 0.88f * \
      parameters.timbre * parameters.timbre;
  const float asymmetry = 0.3f * (2.0f * parameters.macro - 1.0f);
  // TIMBRE also sets how far down the LAST partial sits, -60 dB at 0 up to
  // flat at 1, and each bank's ratio is the larger of that slope spread over
  // its count and the per-partial rolloff above. A few partials behave as
  // before; past them every added partial is audible and the bank brightens,
  // where MORPH used to add partials 30 dB and more down (dead from ~15%).
  const float end_db = -60.0f * (1.0f - parameters.timbre);
  const float upper_rolloff = min(
      0.96f, max(base_rolloff, CountRolloff(end_db, upper_count)) *
          (1.0f + asymmetry));
  const float lower_rolloff = min(
      0.96f, max(base_rolloff, CountRolloff(end_db, lower_count)) *
          (1.0f - asymmetry));
  const DsfParameters upper_parameters = PrepareDsf(
      upper_rolloff, upper_count);
  const DsfParameters lower_parameters = PrepareDsf(
      lower_rolloff, lower_count);

  for (size_t i = 0; i < size; ++i) {
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    if (parameters.frequency_offset) {
      float root_frequency =
          carrier_frequency + parameters.frequency_offset[i];
      CONSTRAIN(root_frequency, -0.24f, 0.24f);
      float band_frequency = root_frequency * spacing;
      CONSTRAIN(band_frequency, -0.49f, 0.49f);
      carrier_phase_ += root_frequency;
      if (carrier_phase_ >= 1.0f) {
        carrier_phase_ -= 1.0f;
      } else if (carrier_phase_ < 0.0f) {
        carrier_phase_ += 1.0f;
      }
      sideband_phase_ += band_frequency;
      if (sideband_phase_ >= 1.0f) {
        sideband_phase_ -= 1.0f;
      } else if (sideband_phase_ < 0.0f) {
        sideband_phase_ += 1.0f;
      }
    } else {
#endif
      carrier_phase_ += carrier_frequency;
      carrier_phase_ -= static_cast<int>(carrier_phase_);
      sideband_phase_ += sideband_frequency;
      sideband_phase_ -= static_cast<int>(sideband_phase_);
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    }
#endif

    const float carrier_sin = SineNoWrap(carrier_phase_);
    const float carrier_cos = SineNoWrap(carrier_phase_ + 0.25f);
    const float band_sin = SineNoWrap(sideband_phase_);
    const float band_cos = SineNoWrap(sideband_phase_ + 0.25f);
    out[i] = 0.86f * upper_parameters.make_up * FiniteDsf(
        carrier_sin,
        carrier_cos,
        band_sin,
        band_cos,
        sideband_phase_,
        upper_parameters,
        1.0f);
    aux[i] = 0.86f * lower_parameters.make_up * FiniteDsf(
        carrier_sin,
        carrier_cos,
        band_sin,
        band_cos,
        sideband_phase_,
        lower_parameters,
        -1.0f);
  }

  if ((PLAITS_STEREO_SIDEBAND_BANK && parameters.stereo)) {
    // OUT/AUX become L/R: both channels carry the full spectrum, with a
    // complementary 85/15 power split between the upper and lower banks.
    const float a = Sqrt(0.85f);
    const float b = Sqrt(0.15f);
    for (size_t i = 0; i < size; ++i) {
      const float upper = out[i];
      const float lower = aux[i];
      out[i] = a * upper + b * lower;
      aux[i] = b * upper + a * lower;
    }
  }
}

}  // namespace plaits
