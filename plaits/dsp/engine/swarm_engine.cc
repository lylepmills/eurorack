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

  fill(&out[0], &out[size], 0.0f);
  fill(&aux[0], &aux[size], 0.0f);

  if ((PLAITS_STEREO_SWARM && parameters.stereo)) {
    for (int i = 0; i < kNumSwarmVoices; ++i) {
      float saw[kMaxBlockSize];
      fill(&saw[0], &saw[size], 0.0f);
      swarm_voice_[i].RenderSaw(
          f0,
          density,
          burst_mode,
          start_burst,
          spread,
          size_ratio,
          saw,
          size,
          hard_sync,
          parameters.frequency_offset,
          chord);
      float left_gain, right_gain;
      StereoPanGains(swarm_pan[i], &left_gain, &right_gain);
      for (size_t j = 0; j < size; ++j) {
        out[j] += saw[j] * left_gain;
        aux[j] += saw[j] * right_gain;
      }
      size_ratio *= size_dispersion;
    }
  } else {
    for (int i = 0; i < kNumSwarmVoices; ++i) {
      swarm_voice_[i].Render(
          f0,
          density,
          burst_mode,
          start_burst,
          spread,
          size_ratio,
          out,
          aux,
          size,
          hard_sync,
          parameters.frequency_offset,
          chord);
      size_ratio *= size_dispersion;
    }
  }
}

}  // namespace plaits

#undef PLAITS_HARD_SYNC_EVENTS
