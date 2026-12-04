// Copyright 2012 Emilie Gillet.
// Copyright 2018 Tom Burns.
// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Braids Renaissance's classical STACK_* models and shared stack construction.

#include "plaits/dsp/engine2/scale_stack_engine.h"

#include <algorithm>

#include "stmlib/dsp/dsp.h"

#include "plaits/build_config.h"

namespace plaits {

using namespace std;
using namespace stmlib;

void ScaleStackEngine::Init(BufferAllocator* allocator) {
  (void) allocator;
  voices_.Init();
}

void ScaleStackEngine::Reset() {
  voices_.Reset();
}

void ScaleStackEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  *already_enveloped = false;

  if (parameters.trigger & TRIGGER_RISING_EDGE) {
    voices_.Reset();
  }

  int scale = static_cast<int>(parameters.macro * kScaleVoicesNumScales);
  CONSTRAIN(scale, 0, kScaleVoicesNumScales - 1);

  int span = 1 + static_cast<int>(parameters.harmonics * kScaleStackMaxSpan);
  CONSTRAIN(span, 1, kScaleStackMaxSpan);

  float residual = 0.0f;
  const int root_degree = voices_.Quantize(parameters.note, scale, &residual);

  float notes[kScaleVoicesMaxVoices];
  notes[0] = parameters.note;
  for (int v = 1; v < kScaleStackNumVoices; ++v) {
    int degree = v * span;
    CONSTRAIN(degree, 0, kScaleVoicesMaxDegreeOffset);
    notes[v] = ScaleDegreeToNote(root_degree + degree, scale) + residual;
  }
  const float waveform = parameters.morph;
  const bool stereo = PLAITS_STEREO_SCALE_STACK && parameters.stereo;
  const float detune = parameters.timbre * kScaleVoicesMaxDetuneCents;
  const float fold = parameters.timbre;
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
  if (parameters.frequency_offset) {
    voices_.RenderFrequencyOffset(
        notes, kScaleStackNumVoices, waveform, detune, fold,
        parameters.frequency_offset, out, aux, size,
        stereo, parameters.mono_aux);
    return;
  }
#endif
  voices_.Render(
      notes, kScaleStackNumVoices, waveform, detune, fold, out, aux, size,
        stereo, parameters.mono_aux);
}

}  // namespace plaits
