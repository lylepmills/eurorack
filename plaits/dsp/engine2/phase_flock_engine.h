// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Mean-field coupled phase-oscillator synthesis engine: seven band-limited
// voices, detuned like a supersaw, pull on each other through a Kuramoto
// coupling. Unlocked they are a detuned chorus; locked, one focused wave.
//
// OUT: the flock. AUX: the same seven phases as sines. In stereo mode,
// OUT/AUX become L/R: each voice holds a fixed equal-power pan position in
// detune order, with the near-zero-detune voice centred, so synchronization
// audibly collapses the stereo width toward mono.

#ifndef PLAITS_DSP_ENGINE2_PHASE_FLOCK_ENGINE_H_
#define PLAITS_DSP_ENGINE2_PHASE_FLOCK_ENGINE_H_

#include "plaits/dsp/engine/engine.h"

namespace plaits {

const int kNumPhaseFlockOscillators = 7;

class PhaseFlockEngine : public Engine {
 public:
  PhaseFlockEngine() { }
  ~PhaseFlockEngine() { }

  virtual void Init(stmlib::BufferAllocator* allocator);
  virtual void Reset();
  virtual void LoadUserData(const uint8_t* user_data) { }
  virtual void Render(const EngineParameters& parameters,
      float* out,
      float* aux,
      size_t size,
      bool* already_enveloped);
  virtual bool linear_tzfm_capable() const { return true; }
  virtual bool fast_fm_capable() const { return true; }
  virtual bool stereo_capable() const { return PLAITS_STEREO_PHASE_FLOCK; }

 private:
  void Scatter();

  float phase_[kNumPhaseFlockOscillators];
  float increment_[kNumPhaseFlockOscillators];
  // One-sample-delayed band-limited outputs: the saw, the triangle and the
  // saw's half-cycle-shifted copy, and the copy's high-pass state.
  float next_sample_[kNumPhaseFlockOscillators];
  float tri_next_[kNumPhaseFlockOscillators];
  float copy_next_[kNumPhaseFlockOscillators];
  float copy_lp_[kNumPhaseFlockOscillators];
  float gain_;
  float coherence_;
  bool reset_pending_;

  DISALLOW_COPY_AND_ASSIGN(PhaseFlockEngine);
};

}  // namespace plaits

#endif  // PLAITS_DSP_ENGINE2_PHASE_FLOCK_ENGINE_H_
