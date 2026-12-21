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
// Comb filter / KS string. "Lite" version of the implementation used in Rings.

#include "plaits/dsp/physical_modelling/string.h"

#include <cmath>

#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/parameter_interpolator.h"
#include "stmlib/dsp/units.h"
#include "stmlib/utils/random.h"

#include "plaits/dsp/dsp.h"
#include "plaits/resources.h"

namespace plaits {
  
using namespace std;
using namespace stmlib;

void String::Init(BufferAllocator* allocator) {
  string_.Init(allocator->Allocate<float>(kDelayLineSize));
  stretch_.Init(allocator->Allocate<float>(kDelayLineSize / 4));
  delay_ = 100.0f;
  Reset();
}

void String::Reset() {
  string_.Reset();
  stretch_.Reset();
  iir_damping_filter_.Init();
  // stmlib::DCBlocker::Init().
  dc_blocker_.x = dc_blocker_.y = 0.0f;
  dc_blocker_.pole = 1.0f - 20.0f / kSampleRate;
  dispersion_noise_ = 0.0f;
  curved_bridge_ = 0.0f;
  out_sample_[0] = out_sample_[1] = 0.0f;
  src_phase_ = 0.0f;
}

void String::Process(
    float f0,
    float non_linearity_amount,
    float brightness,
    float damping,
    const float* in,
    float* out,
    size_t size) {
  if (non_linearity_amount <= 0.0f) {
    ProcessInternal<STRING_NON_LINEARITY_CURVED_BRIDGE>(
        f0, -non_linearity_amount, brightness, damping, in, out, size);
  } else {
    ProcessInternal<STRING_NON_LINEARITY_DISPERSION>(
        f0, non_linearity_amount, brightness, damping, in, out, size);
  }
}

template<StringNonLinearity non_linearity>
void String::ProcessInternal(
    float f0,
    float non_linearity_amount,
    float brightness,
    float damping,
    const float* in,
    float* out,
    size_t size) {
  float delay = 1.0f / f0;
  CONSTRAIN(delay, 4.0f, kDelayLineSize - 4.0f);
  
  // If there is not enough delay time in the delay line, we play at the
  // lowest possible note and we upsample on the fly with a shitty linear
  // interpolator. We don't care because it's a corner case (f0 < 11.7Hz)
  float src_ratio = delay * f0;
  if (src_ratio >= 0.9999f) {
    // When we are above 11.7 Hz, we make sure that the linear interpolator
    // does not get in the way.
    src_phase_ = 1.0f;
    src_ratio = 1.0f;
  }

  float damping_cutoff = min(
      12.0f + damping * damping * 60.0f + brightness * 24.0f,
      84.0f);
  float damping_f = min(f0 * SemitonesToRatio(damping_cutoff), 0.499f);
  
  // Crossfade to infinite decay.
  if (damping >= 0.95f) {
    float to_infinite = 20.0f * (damping - 0.95f);
    brightness += to_infinite * (1.0f - brightness);
    damping_f += to_infinite * (0.4999f - damping_f);
    damping_cutoff += to_infinite * (128.0f - damping_cutoff);
  }
  
  iir_damping_filter_.set_f_q<FREQUENCY_FAST>(damping_f, 0.5f);
  
  float damping_compensation = Interpolate(lut_svf_shift, damping_cutoff, 1.0f);
  
  // Linearly interpolate delay time.
  ParameterInterpolator delay_modulation(
      &delay_, delay * damping_compensation, size);
  
  float stretch_point = non_linearity_amount * (2.0f - non_linearity_amount) * 0.225f;
  float stretch_correction = (160.0f / kSampleRate) * delay;
  CONSTRAIN(stretch_correction, 1.0f, 2.1f);
  
  float noise_amount_sqrt = non_linearity_amount > 0.75f
      ? 4.0f * (non_linearity_amount - 0.75f)
      : 0.0f;
  float noise_amount = noise_amount_sqrt * noise_amount_sqrt * 0.1f;
  float noise_filter = 0.06f + 0.94f * brightness * brightness;
  
  float bridge_curving_sqrt = non_linearity_amount;
  float bridge_curving = bridge_curving_sqrt * bridge_curving_sqrt * 0.01f;
  
  float ap_gain = -0.618f * non_linearity_amount / (0.15f + fabsf(non_linearity_amount));
  
  // Keep the model step written once while giving the ARM compiler two
  // separate loops below. The firmware is built in pre-C++11 language mode.
#define PROCESS_STRING_SAMPLE() { \
    float delay = delay_modulation.Next(); \
    float s = 0.0f; \
    if (non_linearity == STRING_NON_LINEARITY_DISPERSION) { \
      float noise = random.GetFloat(multiplier, increment) - 0.5f; \
      ONE_POLE(dispersion_noise, noise, noise_filter) \
      delay *= 1.0f + dispersion_noise * noise_amount; \
    } else { \
      delay *= 1.0f - curved_bridge * bridge_curving; \
    } \
    if (non_linearity == STRING_NON_LINEARITY_DISPERSION) { \
      float ap_delay = delay * stretch_point; \
      float main_delay = delay - ap_delay * \
          (0.408f - stretch_point * 0.308f) * stretch_correction; \
      if (ap_delay >= 4.0f && main_delay >= 4.0f) { \
        s = string_.Read(main_delay); \
        /* stretch_.Allpass(s, ap_delay, ap_gain), on the locals. */ \
        const size_t ap_delay_integral = ap_delay; \
        const float read = stretch_line[ \
            (stretch_ptr + ap_delay_integral) % kStretchSize]; \
        const float write = s + ap_gain * read; \
        stretch_line[stretch_ptr] = write; \
        stretch_ptr = (stretch_ptr - 1 + kStretchSize) % kStretchSize; \
        s = -write * ap_gain + read; \
      } else { \
        s = string_.ReadHermite(delay); \
      } \
    } else { \
      s = string_.ReadHermite(delay); \
    } \
    if (non_linearity == STRING_NON_LINEARITY_CURVED_BRIDGE) { \
      float value = fabsf(s) - 0.025f; \
      float sign = s > 0.0f ? 1.0f : -1.5f; \
      curved_bridge = (fabsf(value) + value) * sign; \
    } \
    s += *in; \
    CONSTRAIN(s, -20.0f, +20.0f); \
    s = dc_blocker.Process(s); \
    s = damping_filter.Process<FILTER_MODE_LOW_PASS>(s); \
    string_.Write(s); \
    out_sample_1 = out_sample_0; \
    out_sample_0 = s; \
  }

  // The allpass runs only on some samples, and GCC 4.8 does not keep a
  // member stored on some iterations in a register: it reloaded and stored
  // the stretch line's position every sample. Locals it keeps.
  const size_t kStretchSize = kDelayLineSize / 4;
  float* stretch_line = stretch_.line();
  size_t stretch_ptr = stretch_.write_ptr();
  float dispersion_noise = dispersion_noise_;
  float curved_bridge = curved_bridge_;
  float out_sample_0 = out_sample_[0];
  float out_sample_1 = out_sample_[1];
  float src_phase = src_phase_;
  CopyableSvf damping_filter = iir_damping_filter_;
  LocalRandom random;  // see local_random.h
  // The generator's constants pinned in registers: otherwise GCC reloads the
  // increment from flash every sample.
  uint32_t multiplier = 1664525U;
  uint32_t increment = 1013904223U;
#if defined(__arm__)
  __asm ("" : "+r" (multiplier), "+r" (increment));
#endif
  DcBlocker dc_blocker = dc_blocker_;

  if (src_ratio == 1.0f) {
    // At normal playing pitches every output sample advances the model once.
    // Keep the low-note resampler out of this overwhelmingly common path.
    while (size--) {
      PROCESS_STRING_SAMPLE();
      *out++ += Crossfade(out_sample_1, out_sample_0, src_phase);
      ++in;
    }
  } else {
    while (size--) {
      src_phase += src_ratio;
      if (src_phase > 1.0f) {
        src_phase -= 1.0f;
        PROCESS_STRING_SAMPLE();
      }
      *out++ += Crossfade(out_sample_1, out_sample_0, src_phase);
      ++in;
    }
  }
#undef PROCESS_STRING_SAMPLE
  stretch_.set_write_ptr(stretch_ptr);
  dispersion_noise_ = dispersion_noise;
  curved_bridge_ = curved_bridge;
  out_sample_[0] = out_sample_0;
  out_sample_[1] = out_sample_1;
  src_phase_ = src_phase;
  iir_damping_filter_ = damping_filter;
  dc_blocker_ = dc_blocker;
  random.Commit();
}

}  // namespace plaits
