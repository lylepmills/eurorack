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
// Swarm of sawtooths and sines.
//
// OUT: swarm of sawtooths. AUX: swarm of sine waves.
// alt firmware, stereo mode: the sawtooths are spread across the stereo
// field - the least detuned voices at the center, the most detuned at the
// edges - and the sine waves are not rendered.

#include "plaits/dsp/engine/swarm_engine.h"

#include <algorithm>

#include "plaits/build_config.h"

#if PLAITS_BUILD_ENABLE_SYNC_INPUT
#define PLAITS_HARD_SYNC_EVENTS(parameters) ((parameters).hard_sync)
#else
#define PLAITS_HARD_SYNC_EVENTS(parameters) 0u
#endif

namespace plaits {

using namespace std;
using namespace stmlib;

// Init and Reset run on a model change, not per block: built for size.
#if !defined(__clang__)
__attribute__((optimize("Os")))
#endif
void SwarmEngine::Init(BufferAllocator* allocator) {
  swarm_voice_ = allocator->Allocate<SwarmVoice>(kNumSwarmVoices);
  chord_snap_.Init(allocator);
  post_processing_settings.resting_twist = 0.0f;
}

#if !defined(__clang__)
__attribute__((optimize("Os")))
#endif
void SwarmEngine::Reset() {
  const float n = (kNumSwarmVoices - 1) / 2;
  for (int i = 0; i < kNumSwarmVoices; ++i) {
    float rank = (static_cast<float>(i) - n) / n;
    swarm_voice_[i].Init(rank);
  }
  chord_snap_.Reset();
}

// Read, never written: the first pair of voices adds onto it.
static float swarm_silence[kMaxBlockSize];

// The voices' frequencies: the played note's, transposed by each voice's pitch
// and detuned. One compact loop: unrolled, its eight copies cost the module
// more than half a kilobyte of flash, for a few cycles a block.
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((noinline, optimize("no-unroll-loops")))
#else
__attribute__((noinline))
#endif
static void VoiceFrequencies(
    float f0,
    const float* semitones,
    const float* detune,
    float* voice_f0) {
  for (int i = 0; i < kNumSwarmVoices; ++i) {
    voice_f0[i] = f0 * SemitonesToRatio(semitones[i]);
    voice_f0[i] *= detune[i];
  }
}

// Voice i has rank (i - 3.5) / 3.5: detune grows from the middle indices
// outwards, so detune-symmetric pairs mirror around the center.
const float swarm_pan[kNumSwarmVoices] = {
  0.0f, 0.1f, 0.25f, 0.5f, 0.5f, 0.75f, 0.9f, 1.0f
};

void SwarmEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  const float f0 = NoteToFrequency(parameters.note);
  const float control_rate = static_cast<float>(size);
  const float density = NoteToFrequency(parameters.timbre * 120.0f) * \
      0.025f * control_rate;
  const float spread = parameters.harmonics * parameters.harmonics * \
      parameters.harmonics;
  float size_ratio = 0.25f * SemitonesToRatio(
      (1.0f - parameters.morph) * 84.0f);
  // Each voice's grains are a little longer than the one before's.
  const float size_dispersion = 0.97f;
  // TWIST: the voices' random pitches snap to a chord. Fully counter-clockwise
  // they are free, the original swarm.
  const ChordSnap* chord = chord_snap_.Select(
      parameters.twist, parameters.chord_set_option);
  
  const bool burst_mode = !(parameters.trigger & TRIGGER_UNPATCHED);
  const bool start_burst = parameters.trigger & TRIGGER_RISING_EDGE;
  const uint32_t hard_sync = PLAITS_HARD_SYNC_EVENTS(parameters);

  // Every voice's grain step first, then all their pitches snapped to the
  // chord in one call, then the oscillators. Each loop keeps its own values
  // in registers - above all the snap's constants, which the voice loop
  // reloaded from flash for every voice. The grain steps draw their random
  // numbers in the same order as before: rendering draws none.
  float voice_amplitude[kNumSwarmVoices];
  float voice_semitones[kNumSwarmVoices];
  float voice_detune[kNumSwarmVoices];
  for (int i = 0; i < kNumSwarmVoices; ++i) {
    voice_amplitude[i] = swarm_voice_[i].Step(
        density,
        burst_mode,
        start_burst,
        spread,
        size_ratio,
        &voice_semitones[i],
        &voice_detune[i]);
    size_ratio *= size_dispersion;
  }
  if (chord) {
    chord->Process(voice_semitones, voice_detune, kNumSwarmVoices);
  }
  float voice_f0[kNumSwarmVoices];
  VoiceFrequencies(f0, voice_semitones, voice_detune, voice_f0);

  const float* frequency_offset = parameters.frequency_offset;
  if (PLAITS_STEREO_SWARM && parameters.stereo) {
    fill(&out[0], &out[size], 0.0f);
    fill(&aux[0], &aux[size], 0.0f);
    if (!frequency_offset) {
      for (int i = 0; i < kNumSwarmVoices; ++i) {
        float left_gain, right_gain;
        StereoPanGains(swarm_pan[i], &left_gain, &right_gain);
        swarm_voice_[i].RenderSawStereo(
            voice_f0[i],
            voice_amplitude[i],
            left_gain,
            right_gain,
            out,
            aux,
            size,
            hard_sync);
      }
    } else {
      for (int i = 0; i < kNumSwarmVoices; ++i) {
        float saw[kMaxBlockSize];
        fill(&saw[0], &saw[size], 0.0f);
        swarm_voice_[i].RenderSawLinearFm(
            f0,
            voice_f0[i],
            voice_amplitude[i],
            frequency_offset,
            saw,
            size,
            hard_sync);
        float left_gain, right_gain;
        StereoPanGains(swarm_pan[i], &left_gain, &right_gain);
        for (size_t j = 0; j < size; ++j) {
          out[j] += saw[j] * left_gain;
          aux[j] += saw[j] * right_gain;
        }
      }
    }
  } else if (frequency_offset) {
    fill(&out[0], &out[size], 0.0f);
    fill(&aux[0], &aux[size], 0.0f);
    for (int i = 0; i < kNumSwarmVoices; ++i) {
      swarm_voice_[i].RenderOscillatorsLinearFm(
          f0,
          voice_f0[i],
          voice_amplitude[i],
          frequency_offset,
          out,
          aux,
          size,
          hard_sync);
    }
  } else if (hard_sync) {
    fill(&out[0], &out[size], 0.0f);
    fill(&aux[0], &aux[size], 0.0f);
    for (int i = 0; i < kNumSwarmVoices; ++i) {
      swarm_voice_[i].RenderOscillators(
          voice_f0[i], voice_amplitude[i], out, aux, size, hard_sync);
    }
  } else {
    // Two voices a pass: each buffer still adds the voices in order. The
    // first pass reads silence instead of a cleared buffer - the same sums,
    // without clearing the buffers first.
    const float* saw_in = swarm_silence;
    const float* sine_in = swarm_silence;
    for (int i = 0; i < kNumSwarmVoices; i += 2) {
      swarm_voice_[i].RenderOscillatorsPair(
          &swarm_voice_[i + 1],
          voice_f0[i],
          voice_amplitude[i],
          voice_f0[i + 1],
          voice_amplitude[i + 1],
          saw_in,
          sine_in,
          out,
          aux,
          size);
      saw_in = out;
      sine_in = aux;
    }
  }
}

}  // namespace plaits

#undef PLAITS_HARD_SYNC_EVENTS
