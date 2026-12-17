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
// Filtered random pulses.
//
// OUT: particles through resonant band-pass filters, low-pass colored and
// diffused. AUX: raw random pulses.
// alt firmware: at zero diffusion the diffuser is not run (its dry/wet mix
// would leave the output untouched). Its delay memory then does not advance,
// so turning diffusion back up first recirculates what it last held, faded in
// from zero with the amount.
// alt firmware, stereo mode: each particle is panned to a fixed position
// spread across the stereo field, both channels get the OUT treatment, the
// diffuser processes the mono sum and its wet signal is added equally to
// both sides, and the raw pulses are not sent to AUX.

#include "plaits/dsp/engine/particle_engine.h"

#include <algorithm>

#include "plaits/build_config.h"

namespace plaits {

using namespace std;
using namespace stmlib;

// Init and Reset run on a model change, not per block: built for size.
#if !defined(__clang__)
__attribute__((optimize("Os")))
#endif
void ParticleEngine::Init(BufferAllocator* allocator) {
  for (int i = 0; i < kNumParticles; ++i) {
    particle_[i].Init();
  }
  diffuser_.Init(allocator->Allocate<uint16_t>(8192));
  chord_snap_.Init(allocator);
  post_processing_settings.resting_twist = 0.0f;
  post_filter_.Init();
  right_post_filter_.Init();
}

#if !defined(__clang__)
__attribute__((optimize("Os")))
#endif
void ParticleEngine::Reset() {
  diffuser_.Reset();
  chord_snap_.Reset();
}

// Equal-power gains for the fixed pan positions
// { 0.05, 0.85, 0.3, 0.7, 0.15, 0.95 }. Precomputing them removes twelve
// square roots per stereo audio block without changing their float values.
const float particle_pan_left[kNumParticles] = {
  0.974679410f,
  0.387298316f,
  0.836660028f,
  0.547722578f,
  0.921954453f,
  0.223606825f,
};

const float particle_pan_right[kNumParticles] = {
  0.223606795f,
  0.921954453f,
  0.547722578f,
  0.836660028f,
  0.387298346f,
  0.974679410f,
};

// The equal-power pan gain pairs sum to 1.297 on average: compensate, so
// that the diffuser receives the particles at their mono level.
const float kStereoToMonoGain = 0.7708f;

void ParticleEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  const float f0 = NoteToFrequency(parameters.note);
  const float density_sqrt = NoteToFrequency(
      60.0f + parameters.timbre * parameters.timbre * 72.0f);
  const float density = density_sqrt * density_sqrt * (1.0f / kNumParticles);
  const float gain = 1.0f / density;
  const float q_sqrt = SemitonesToRatio(parameters.morph >= 0.5f
      ? (parameters.morph - 0.5f) * 120.0f
      : 0.0f);
  const float q = 0.5f + q_sqrt * q_sqrt;
  const float spread = 48.0f * parameters.harmonics * parameters.harmonics;
  const float raw_diffusion_sqrt = 2.0f * fabsf(parameters.morph - 0.5f);
  const float raw_diffusion = raw_diffusion_sqrt * raw_diffusion_sqrt;
  const float diffusion = parameters.morph < 0.5f
      ? raw_diffusion
      : 0.0f;
  // TWIST: each drop's random pitch snaps to a chord. Fully counter-clockwise
  // the drops are free, the original sound.
  const ChordSnap* chord = chord_snap_.Select(
      parameters.twist, parameters.chord_set_option);
  const bool sync = parameters.trigger & TRIGGER_RISING_EDGE;
  
  fill(&out[0], &out[size], 0.0f);
  fill(&aux[0], &aux[size], 0.0f);

#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
  if (parameters.frequency_offset) {
    const bool stereo = PLAITS_STEREO_PARTICLE_NOISE && parameters.stereo;
    const float diffuser_amount = 0.8f * diffusion * diffusion;
    const float diffuser_time = 0.5f * diffusion + 0.25f;
    for (size_t sample = 0; sample < size; ++sample) {
      float instantaneous_f0 = max(
          1e-7f, f0 + parameters.frequency_offset[sample]);
      instantaneous_f0 = min(instantaneous_f0, 0.49f);
      if (stereo) {
        for (int particle = 0; particle < kNumParticles; ++particle) {
          particle_[particle].RenderStereo(
              sync && sample == 0,
              density,
              gain,
              instantaneous_f0,
              spread,
              q,
              chord,
              particle_pan_left[particle],
              particle_pan_right[particle],
              out + sample,
              aux + sample,
              1);
        }
        post_filter_.set_f_q<FREQUENCY_DIRTY>(instantaneous_f0, 0.5f);
        right_post_filter_.set_f_q<FREQUENCY_DIRTY>(
            instantaneous_f0, 0.5f);
        out[sample] = post_filter_.Process<FILTER_MODE_LOW_PASS>(out[sample]);
        aux[sample] = right_post_filter_.Process<FILTER_MODE_LOW_PASS>(
            aux[sample]);
        if (diffuser_amount != 0.0f) {
          float mono = (out[sample] + aux[sample]) * kStereoToMonoGain;
          diffuser_.Process(1.0f, diffuser_time, &mono, 1);
          out[sample] += diffuser_amount * (mono - out[sample]);
          aux[sample] += diffuser_amount * (mono - aux[sample]);
        }
      } else {
        for (int particle = 0; particle < kNumParticles; ++particle) {
          particle_[particle].Render(
              sync && sample == 0,
              density,
              gain,
              instantaneous_f0,
              spread,
              q,
              chord,
              out + sample,
              aux + sample,
              1);
        }
        post_filter_.set_f_q<FREQUENCY_DIRTY>(instantaneous_f0, 0.5f);
        out[sample] = post_filter_.Process<FILTER_MODE_LOW_PASS>(out[sample]);
        if (diffuser_amount != 0.0f) {
          diffuser_.Process(diffuser_amount, diffuser_time, out + sample, 1);
        }
      }
    }
    return;
  }
#endif

  if ((PLAITS_STEREO_PARTICLE_NOISE && parameters.stereo)) {
    for (int i = 0; i < kNumParticles; ++i) {
      particle_[i].RenderStereo(
          sync,
          density,
          gain,
          f0,
          spread,
          q,
          chord,
          particle_pan_left[i],
          particle_pan_right[i],
          out,
          aux,
          size);
    }

    post_filter_.set_f_q<FREQUENCY_DIRTY>(min(f0, 0.49f), 0.5f);
    post_filter_.Process<FILTER_MODE_LOW_PASS>(out, out, size);
    right_post_filter_.set_f_q<FREQUENCY_DIRTY>(min(f0, 0.49f), 0.5f);
    right_post_filter_.Process<FILTER_MODE_LOW_PASS>(aux, aux, size);

    // The diffuser is fed with the mono sum, and processed with a wet-only
    // mix so that its output can then be crossfaded - at the mono dry/wet
    // law - into both channels. At zero diffusion (MORPH past noon) it would
    // change nothing: skip it.
    const float amount = 0.8f * diffusion * diffusion;
    if (amount != 0.0f) {
      float mono[kMaxBlockSize];
      for (size_t i = 0; i < size; ++i) {
        mono[i] = (out[i] + aux[i]) * kStereoToMonoGain;
      }
      diffuser_.Process(1.0f, 0.5f * diffusion + 0.25f, mono, size);
      for (size_t i = 0; i < size; ++i) {
        out[i] += amount * (mono[i] - out[i]);
        aux[i] += amount * (mono[i] - aux[i]);
      }
    }
    return;
  }

  for (int i = 0; i < kNumParticles; ++i) {
    particle_[i].Render(
        sync,
        density,
        gain,
        f0,
        spread,
        q,
        chord,
        out,
        aux,
        size);
  }

  post_filter_.set_f_q<FREQUENCY_DIRTY>(min(f0, 0.49f), 0.5f);
  post_filter_.Process<FILTER_MODE_LOW_PASS>(out, out, size);

  // At zero diffusion the diffuser's dry/wet mix leaves `out` untouched, so
  // it is skipped (see the header comment for the one side effect).
  const float amount = 0.8f * diffusion * diffusion;
  if (amount != 0.0f) {
    diffuser_.Process(amount, 0.5f * diffusion + 0.25f, out, size);
  }
}

}  // namespace plaits
