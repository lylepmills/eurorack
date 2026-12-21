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
// Phase distortion and phase modulation with an asymmetric triangle as the
// modulator.
//
// OUT: the hard-synced phase-distortion oscillator. AUX: a free-running
// oscillator with the same settings, which drifts against the synced one.
// Stereo is mid/side: the synced voice in the centre and the free-running
// voice as the side, which then moves to mono_aux.

#ifndef PLAITS_DSP_ENGINE_PHASE_DISTORTION_ENGINE_H_
#define PLAITS_DSP_ENGINE_PHASE_DISTORTION_ENGINE_H_

#include "plaits/dsp/engine/engine.h"
#include "plaits/dsp/oscillator/variable_shape_oscillator.h"

namespace plaits {

// Stereo side level, and the gain that holds each channel's power at the mono
// OUT's when the two voices are uncorrelated: 1 / sqrt(1 + side^2).
const float kPhaseDistortionStereoSide = 0.6f;
const float kPhaseDistortionStereoGain = 0.857493f;

class PhaseDistortionEngine : public Engine {
 public:
  PhaseDistortionEngine() { }
  ~PhaseDistortionEngine() { }
  
  virtual void Init(stmlib::BufferAllocator* allocator);
  virtual void Reset();
  virtual void LoadUserData(const uint8_t* user_data) { }
  virtual void Render(const EngineParameters& parameters,
      float* out,
      float* aux,
      size_t size,
      bool* already_enveloped);
  virtual bool stereo_capable() const { return true; }
#if PLAITS_BUILD_MONO_AUX
  virtual bool mono_aux_capable() const {
    return PLAITS_STEREO_PHASE_DISTORTION;
  }
#endif  // PLAITS_BUILD_MONO_AUX
  virtual bool linear_tzfm_capable() const { return true; }
#if PLAITS_BUILD_ENABLE_SYNC_INPUT
  virtual void HardSync() {
    shaper_.Init();
    modulator_.Init();
  }
#endif

 private:
  VariableShapeOscillator shaper_;
  VariableShapeOscillator modulator_;
  float* temp_buffer_;
  
  DISALLOW_COPY_AND_ASSIGN(PhaseDistortionEngine);
};

}  // namespace plaits

#endif  // PLAITS_DSP_ENGINE_PHASE_DISTORTION_ENGINE_H_
