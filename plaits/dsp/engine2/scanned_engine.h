// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Scanned synthesis engine.
//
// A 64-mass circular spring string, read out at the note's pitch. A strike
// (each trigger) sets the string to a hammer shape chosen by HARMONICS: a
// narrow bump that widens into a sine, then the wave scroll's triangle, saw,
// square and narrow pulse, then noise. With TRIG unpatched the string is
// instead driven continuously, by smoothed noise pushing in that same shape.
// TIMBRE sets the mass profile, warps the scan path and blends the readout
// toward its spatial derivative. MORPH's left half sets how long the string
// rings; its right half adds stiffening nonlinearity and sine wavefolding.
//
// OUT: the folded scan. AUX: the raw spatial derivative. In stereo mode,
// OUT/AUX become L/R: two pickups a quarter of the scan span apart read the
// same string through the identical readout and wavefolder, and the
// derivative output is skipped.

#ifndef PLAITS_DSP_ENGINE2_SCANNED_ENGINE_H_
#define PLAITS_DSP_ENGINE2_SCANNED_ENGINE_H_

#include "plaits/dsp/engine/engine.h"

namespace plaits {

const int kScannedMasses = 64;
// ReadPickup wraps mass indices with a mask. (The firmware is C++98, hence
// stmlib's macro rather than static_assert.)
STATIC_ASSERT((kScannedMasses & (kScannedMasses - 1)) == 0,
              scanned_masses_must_be_a_power_of_two);

class ScannedEngine : public Engine {
 public:
  ScannedEngine() { }
  ~ScannedEngine() { }

  virtual void Init(stmlib::BufferAllocator* allocator);
  // Unrolling the string's clearing loops would only cost flash.
#if defined(__clang__)
  virtual void Reset();
#else
  __attribute__((optimize("no-unroll-loops")))
  virtual void Reset();
#endif
  virtual void LoadUserData(const uint8_t* user_data) { }
  virtual void Render(const EngineParameters& parameters,
      float* out,
      float* aux,
      size_t size,
      bool* already_enveloped);
  virtual bool stereo_capable() const { return PLAITS_STEREO_SCANNED; }

#if PLAITS_BUILD_EXTENDED_TZFM
  // Qualified separately from the stock Plaits catalog's CPU policy.
  virtual bool linear_tzfm_capable() const { return true; }
#endif

 private:
  // These run once per strike or per change of a knob, so unrolling their
  // loops buys nothing and multiplies their flash. Strike() is also built
  // for size, which -- unlike for the others -- saves a few hundred bytes.
#if defined(__clang__)
  void Strike(float harmonics, float amount);
  void ComputeDriveShape(float harmonics);
  void ComputeMasses(float inharmonicity, float structure);
#else
  __attribute__((optimize("Os")))
  void Strike(float harmonics, float amount);
  __attribute__((optimize("no-unroll-loops")))
  void ComputeDriveShape(float harmonics);
  __attribute__((optimize("no-unroll-loops")))
  void ComputeMasses(float inharmonicity, float structure);
#endif
  // Runs every step while TRIG is unpatched, but unrolling it would cost
  // more flash than the few cycles it saves.
#if defined(__clang__)
  void Drive(float nonlinearity, float* acceleration, float* acceleration_sum);
#else
  __attribute__((optimize("no-unroll-loops")))
  void Drive(float nonlinearity, float* acceleration, float* acceleration_sum);
#endif
  void Step(
      float inharmonicity,
      float structure,
      float damping,
      float nonlinearity,
      bool driven);
  float ReadPickup(
      float phase,
      float timbre,
      float fold_amount,
      float* derivative) const;

  float position_[kScannedMasses];
  float velocity_[kScannedMasses];
  // 1 / mass for each mass, for the (inharmonicity, structure) it was computed
  // for: Step() runs every few blocks at high TWIST, and dividing by every
  // mass there made its blocks the engine's worst.
  float inverse_mass_[kScannedMasses];
  float mass_inharmonicity_;
  float mass_structure_;
  // The unpatched drive's spatial shape for drive_shape_harmonics_: the
  // hammer shape, less its mean and normalised. Recomputing it every step
  // would cost a wave-scroll evaluation per mass. At the noise end,
  // drive_noise_ is how much fresh noise per mass is added on top.
  float drive_shape_[kScannedMasses];
  float drive_shape_harmonics_;
  float drive_noise_;
  // The drive's noise, low-passed so it pushes rather than hisses.
  float drive_lp_;
  float scan_phase_;
  float physics_phase_;
  bool reset_pending_;

  DISALLOW_COPY_AND_ASSIGN(ScannedEngine);
};

}  // namespace plaits

#endif  // PLAITS_DSP_ENGINE2_SCANNED_ENGINE_H_
