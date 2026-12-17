// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Modal membrane percussion with a position-dependent strike.

#include "plaits/dsp/engine2/skins_engine.h"

#include <algorithm>

#include "plaits/build_config.h"
#include "plaits/dsp/oscillator/sine_oscillator.h"
#include "stmlib/dsp/dsp.h"
#include "stmlib/utils/random.h"

namespace plaits {

using namespace std;
using namespace stmlib;

namespace {

// Modes of a circular membrane, partly loaded toward a tensioned head. They
// stay fixed: the low modes set the pitch the ear hears, so moving them would
// make HARMONICS fight FREQUENCY.
const float kModeRatios[kSkinsNumModes] = {
  1.0000f, 1.5070f, 2.0005f, 2.2655f, 2.6115f, 2.9015f, 3.2125f, 3.5655f
};

inline float Noise() {
  return 2.0f * Random::GetFloat() - 1.0f;
}

inline float DecayCoefficient(float seconds) {
  const float samples = max(2.0f, seconds * kSampleRate);
  return 1.0f - 1.0f / samples;
}

}  // namespace

void SkinsEngine::Init(BufferAllocator* allocator) {
  (void) allocator;
  Reset();
}

void SkinsEngine::Reset() {
  for (int i = 0; i < kSkinsNumModes; ++i) {
    phase_[i] = 0.0f;
    amplitude_[i] = 0.0f;
  }
  bend_ratio_ = 1.0f;
  strike_envelope_ = 0.0f;
  strike_lowpass_ = 0.0f;
}

void SkinsEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  *already_enveloped = true;

  const bool stereo = parameters.stereo;
  const float accent = 0.35f + 0.65f * parameters.accent;
  const float position = parameters.timbre;
  if (parameters.trigger & TRIGGER_RISING_EDGE) {
    for (int i = 0; i < kSkinsNumModes; ++i) {
      const float mode = static_cast<float>(i) /
          static_cast<float>(kSkinsNumModes - 1);
      // A centre strike strongly favours the fundamental. Moving toward the
      // rim trades body for upper modes and alternates their initial polarity,
      // approximating the nodal sign changes seen by an edge pickup.
      const float centre_weight = 1.0f / (1.0f + 0.55f * i);
      const float edge_weight = 0.16f + 0.84f * mode;
      amplitude_[i] = accent *
          (centre_weight + (edge_weight - centre_weight) * position);
      phase_[i] = ((i & 1) && position > 0.55f) ? 0.5f : 0.0f;
    }
    const float pressure = parameters.twist * parameters.twist;
    bend_ratio_ = SemitonesToRatio(1.0f + 11.0f * pressure);
    strike_envelope_ = accent;
  }

  // HARMONICS sets how long the overtones ring against the fundamental, from
  // an eighth as long (a round thud) to eight times (a ringing head).
  const float ring = 72.0f * parameters.harmonics - 36.0f;
  const float base_frequency = min(0.075f, NoteToFrequency(parameters.note));
  const float open_time = 0.09f + 1.75f * parameters.morph *
      parameters.morph;
  const float pressure = parameters.twist * parameters.twist;
  const float strike_decay = DecayCoefficient(0.0015f + 0.006f * position);

  float mode_frequency[kSkinsNumModes];
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM && !PLAITS_BUILD_EXTENDED_TZFM
  float mode_ratio[kSkinsNumModes];
#endif
  float mode_decay[kSkinsNumModes];
  for (int i = 0; i < kSkinsNumModes; ++i) {
    const float ratio = kModeRatios[i];
    mode_frequency[i] = min(0.235f, base_frequency * ratio);
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM && !PLAITS_BUILD_EXTENDED_TZFM
    mode_ratio[i] = ratio;
#endif
    const float mode = static_cast<float>(i) /
        static_cast<float>(kSkinsNumModes - 1);
    const float pressure_loss = 1.0f + pressure * (2.0f + 12.0f * mode);
    const float ring_ratio = SemitonesToRatio(ring * min(1.0f, 2.5f * mode));
    mode_decay[i] = DecayCoefficient(
        open_time * ring_ratio / ((1.0f + 1.8f * mode) * pressure_loss));
  }

  for (size_t i = 0; i < size; ++i) {
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM && !PLAITS_BUILD_EXTENDED_TZFM
    float sample_base_frequency = base_frequency;
    if (parameters.frequency_offset) {
      sample_base_frequency += parameters.frequency_offset[i];
      CONSTRAIN(sample_base_frequency, 1.0e-7f, 0.075f);
    }
#endif
    float body = 0.0f;
    float edge = 0.0f;
    for (int j = 0; j < kSkinsNumModes; ++j) {
      float increment = min(0.245f, mode_frequency[j] * bend_ratio_);
#if PLAITS_BUILD_EXTENDED_TZFM
      if (parameters.frequency_offset) {
        increment = TzfmLimit((base_frequency + parameters.frequency_offset[i]) *
            (mode_frequency[j] / base_frequency) * bend_ratio_, 0.245f);
      }
#elif PLAITS_BUILD_FREQUENCY_OFFSET_FM
      if (parameters.frequency_offset) {
        increment = min(0.245f, min(0.235f, sample_base_frequency * mode_ratio[j]) * bend_ratio_);
      }
#endif
      phase_[j] += increment;
      phase_[j] = TzfmWrap(phase_[j]);
      const float mode_sample = amplitude_[j] * SineNoWrap(phase_[j]);
      body += mode_sample;
      if (j >= 2) {
        edge += (j & 1) ? -mode_sample : mode_sample;
      }
      amplitude_[j] *= mode_decay[j];
    }

    const float noise = Noise();
    strike_lowpass_ += 0.08f * (noise - strike_lowpass_);
    const float strike = (noise - strike_lowpass_) * strike_envelope_;
    strike_envelope_ *= strike_decay;
    bend_ratio_ += 0.0035f * (1.0f - bend_ratio_);

    if (stereo) {
      // Keep the fundamental/body and dry strike centred, then oppose the
      // already-computed upper-mode pickup for inexpensive acoustic width.
      out[i] = 0.17f * body + 0.10f * edge + 0.12f * strike;
      aux[i] = 0.17f * body - 0.10f * edge + 0.12f * strike;
    } else {
      out[i] = 0.18f * body + 0.12f * strike;
      aux[i] = 0.22f * edge + 0.32f * strike;
    }
  }
}

}  // namespace plaits
