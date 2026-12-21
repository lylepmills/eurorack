// Copyright 2012 Emilie Gillet.
// Copyright 2018 Tom Burns.
// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT

#ifndef PLAITS_DSP_ENGINE2_WAVETABLE_SCALE_STACK_ENGINE_H_
#define PLAITS_DSP_ENGINE2_WAVETABLE_SCALE_STACK_ENGINE_H_

#include "plaits/dsp/engine/engine.h"
#include "plaits/dsp/engine2/scale_voices.h"

namespace plaits {

class WavetableScaleStackEngine : public Engine {
 public:
  WavetableScaleStackEngine() { }
  ~WavetableScaleStackEngine() { }

  virtual void Init(stmlib::BufferAllocator* allocator);
  virtual void Reset();
  virtual void LoadUserData(const uint8_t* user_data) { }
  virtual void Render(const EngineParameters& parameters,
      float* out,
      float* aux,
      size_t size,
      bool* already_enveloped);
  // Stereo spreads the voicing around a centred root; AUX's root-alone signal
  // moves to mono_aux.
  virtual bool stereo_capable() const { return true; }
#if PLAITS_BUILD_MONO_AUX
  virtual bool mono_aux_capable() const { return PLAITS_STEREO_WAVETABLE_SCALE_STACK; }
#endif  // PLAITS_BUILD_MONO_AUX

#if PLAITS_BUILD_EXTENDED_TZFM
  // Qualified separately from the stock Plaits catalog's CPU policy.
  virtual bool linear_tzfm_capable() const { return true; }
#endif

 private:
  ScaleVoiceBank voices_;

  DISALLOW_COPY_AND_ASSIGN(WavetableScaleStackEngine);
};

}  // namespace plaits

#endif  // PLAITS_DSP_ENGINE2_WAVETABLE_SCALE_STACK_ENGINE_H_
