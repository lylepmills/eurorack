// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Complex frequency-shift feedback synthesis engine.
//
// OUT: in-phase (I) output of the complex frequency-shift feedback loop.
// AUX: quadrature (Q) projection of a counter-rotated return — exactly the
// loop's Q output at the stationary macro midpoint, and emphasizing the
// complementary sideband direction once the shifter moves. The two outputs
// are drawn from the same loop state at matched level and stay roughly 90
// degrees decorrelated, so stereo mode just relabels OUT/AUX as a left/right
// pair; the audio path is unchanged and Render() may ignore
// EngineParameters::stereo.

#ifndef PLAITS_DSP_ENGINE2_SPECTRAL_SPIRAL_ENGINE_H_
#define PLAITS_DSP_ENGINE2_SPECTRAL_SPIRAL_ENGINE_H_

#include "plaits/dsp/engine/engine.h"

namespace plaits {

// The loop's buffer, from the shared allocator: room for a loop of one period
// down to about 47 Hz (MIDI 30); lower notes clamp at the longest loop.
const int kSpectralSpiralDelay = 1024;

class SpectralSpiralEngine : public Engine {
 public:
  SpectralSpiralEngine() { }
  ~SpectralSpiralEngine() { }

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
  // The I/Q pair is inherently decorrelated (see header comment): stereo
  // mode just relabels the existing OUT/AUX pair as left/right.
  virtual bool stereo_capable() const { return true; }

 private:
  void ClearLoop();

  float* delay_i_;
  float* delay_q_;
  int write_index_;
  float loop_length_;
  float source_phase_;
  float shift_phase_;
  bool reset_pending_;

  DISALLOW_COPY_AND_ASSIGN(SpectralSpiralEngine);
};

}  // namespace plaits

#endif  // PLAITS_DSP_ENGINE2_SPECTRAL_SPIRAL_ENGINE_H_
