// Copyright 2021 Emilie Gillet.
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
// Virtual analog with VCF.

#include "plaits/dsp/engine2/virtual_analog_vcf_engine.h"

#include <algorithm>

#include "stmlib/dsp/parameter_interpolator.h"
#include "stmlib/dsp/units.h"

#include "plaits/build_config.h"

#if PLAITS_BUILD_ENABLE_SYNC_INPUT
#define PLAITS_HARD_SYNC_EVENTS(parameters) ((parameters).hard_sync)
#else
#define PLAITS_HARD_SYNC_EVENTS(parameters) 0u
#endif

using namespace std;

namespace plaits {

// Reference level for TWIST's drive make-up (see Render).
const float kVaVcfDriveRef = 0.6f;

using namespace std;
using namespace stmlib;

// Out of line so the oscillator and its sub share one copy of the renderer;
// inlined at both calls it costs several hundred bytes more.
static void __attribute__((noinline)) RenderOscillator(
    VariableShapeOscillator* oscillator,
    float frequency,
    float pw,
    float shape,
    float* out,
    size_t size,
    uint32_t hard_sync) {
  oscillator->Render(frequency, pw, shape, out, size, hard_sync);
}

void VirtualAnalogVCFEngine::Init(BufferAllocator* allocator) {
  oscillator_.Init();
  sub_oscillator_.Init();
  
  svf_[0].Init();
  svf_[1].Init();
  
  previous_sub_gain_ = 0.0f;
  previous_cutoff_ = 0.0f;
  previous_stage2_gain_ = 0.0f;
  previous_q_ = 0.0f;
  previous_gain_ = 0.0f;
}

void VirtualAnalogVCFEngine::Reset() {
  
}

void VirtualAnalogVCFEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  // VA Oscillator (saw or PW square) + sub
  const float f0 = NoteToFrequency(parameters.note);
  // TWIST is Drive, one sweep over the whole knob (2026-12, from the Palette
  // engine-screen sound review): the stock x1 at 0 rising to x8 at the top on
  // an exponential law, and above stock it also drives the filter's output
  // stage. It used to span x0.5 to x2 around noon, and most of it was barely
  // audible; the stock sound now sits at 0 rather than noon.
  const float drive = SemitonesToRatio(parameters.twist * 36.0f);
  // Level make-up follows what the clipper actually took off, not the raw
  // drive: SoftClip(r) / SoftClip(r * drive) for a reference level r. When
  // clean that is ~1/drive (as before); when the clipper is pinned it stops
  // falling, so more drive means dirtier, not quieter. Exactly 1 at drive 1.
  const float inverse_drive = \
      SoftClip(kVaVcfDriveRef) / SoftClip(kVaVcfDriveRef * drive);

  float shape = (parameters.morph - 0.25f) * 2.0f + 0.5f;
  CONSTRAIN(shape, 0.5f, 1.0f);

  float pw = (parameters.morph - 0.5f) * 2.0f + 0.5f;
  if (parameters.morph > 0.75f) {
    pw = 2.5f - parameters.morph * 2.0f;
  }
  CONSTRAIN(pw, 0.5f, 0.98f);
  
  float sub_gain = max(fabsf(parameters.morph - 0.5f) - 0.3f, 0.0f) * 5.0f;

  const uint32_t hard_sync = PLAITS_HARD_SYNC_EVENTS(parameters);
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
  if (parameters.frequency_offset) {
    float sub_frequency_offset[kMaxBlockSize];
    for (size_t i = 0; i < size; ++i) {
      sub_frequency_offset[i] = parameters.frequency_offset[i] * 0.501f;
    }
    oscillator_.RenderLinearFm(
        f0,
        pw,
        shape,
        parameters.frequency_offset,
        out,
        size,
        hard_sync);
    sub_oscillator_.RenderLinearFm(
        f0 * 0.501f,
        0.5f,
        1.0f,
        sub_frequency_offset,
        aux,
        size,
        hard_sync);
  } else {
#endif
  RenderOscillator(&oscillator_, f0, pw, shape, out, size, hard_sync);
  RenderOscillator(
      &sub_oscillator_, f0 * 0.501f, 0.5f, 1.0f, aux, size, hard_sync);
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
  }
#endif
  
  const float cutoff = f0 * SemitonesToRatio(
      (parameters.timbre - 0.2f) * 120.0f);

  float stage2_gain = 1.0f - (parameters.harmonics - 0.4f) * 4.0f;
  CONSTRAIN(stage2_gain, 0.0f, 1.0f);
  
  const float resonance = 2.667f * \
      max(fabsf(parameters.harmonics - 0.5f) - 0.125f, 0.0f);
  const float resonance_sqr = resonance * resonance;
  const float q = resonance_sqr * resonance_sqr * 48.0f;
  float gain = (parameters.harmonics - 0.7f) + 0.85f;
  CONSTRAIN(gain, 0.7f - resonance_sqr * 0.3f, 1.0f);

  ParameterInterpolator sub_gain_modulation(
      &previous_sub_gain_, sub_gain, size);
  ParameterInterpolator cutoff_modulation(
      &previous_cutoff_, cutoff, size);
  ParameterInterpolator stage2_gain_modulation(
      &previous_stage2_gain_, stage2_gain, size);
  ParameterInterpolator q_modulation(
      &previous_q_, q, size);
  ParameterInterpolator gain_modulation(&previous_gain_, gain, size);
  
  for (size_t i = 0; i < size; ++i) {
    const float cutoff = min(cutoff_modulation.Next(), 0.25f);
    const float q = q_modulation.Next();
    const float stage2_gain = stage2_gain_modulation.Next();

    svf_[0].set_f_q<FREQUENCY_FAST>(cutoff, 0.5f + q);
    svf_[1].set_f_q<FREQUENCY_FAST>(cutoff, 0.5f + 0.025f * q);
    
    const float gain = gain_modulation.Next();
    const float input = SoftClip(
        (out[i] + aux[i] * sub_gain_modulation.Next()) * gain * drive) * \
        inverse_drive;
    
    float lp, hp;
    svf_[0].Process<FILTER_MODE_LOW_PASS, FILTER_MODE_HIGH_PASS>(
        input, &lp, &hp);

    lp = SoftClip(lp * gain * drive) * inverse_drive;
    lp += stage2_gain * \
        (SoftClip(svf_[1].Process<FILTER_MODE_LOW_PASS>(lp)) - lp);

    const float high = SoftClip(hp * gain);
    if ((PLAITS_STEREO_VIRTUAL_ANALOG_VCF && parameters.stereo)) {
      // Mid/side high-frequency widener: the low/mid body (lp) stays centred
      // and only the SoftClip'd high band is spread as an L-R difference. A
      // mono sum (L + R = 2*lp) preserves the body and merely decorrelates the
      // highs, so this stays mono-compatible.
      const float side = 0.6f * high;
      out[i] = lp + side;
      aux[i] = lp - side;
    } else {
      out[i] = lp;
      aux[i] = high;
    }
  }
}

}  // namespace plaits

#undef PLAITS_HARD_SYNC_EVENTS
