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
  // loops buys nothing and multiplies their flash. (Strike() was once built
  // for size, but a strike lands in an audio block of its own, on top of
  // that block's render and physics, and -Os made it the engine's worst
  // block.)
#if defined(__clang__)
  float Strike(float harmonics, float amount);
  void ComputeDriveShape(float harmonics);
  void ComputeMasses(float inharmonicity, float structure);
#else
  __attribute__((optimize("no-unroll-loops")))
  float Strike(float harmonics, float amount);
  __attribute__((optimize("no-unroll-loops")))
  void ComputeDriveShape(float harmonics);
  __attribute__((optimize("no-unroll-loops")))
  void ComputeMasses(float inharmonicity, float structure);
#endif
  // Unrolling the step's two passes over the string measured no faster,
  // and cost the better part of a kilobyte of flash.
#if defined(__clang__)
  void Step(
      float inharmonicity,
      float structure,
      float damping,
      float nonlinearity,
      bool driven);
#else
  __attribute__((optimize("no-unroll-loops")))
  void Step(
      float inharmonicity,
      float structure,
      float damping,
      float nonlinearity,
      bool driven);
#endif
  // Rarely does more than compare; kept out of line, as its two callers
  // would otherwise each carry the scaling loop.
#if defined(__clang__)
  __attribute__((noinline)) void Limit(float peak);
#else
  __attribute__((noinline, optimize("no-unroll-loops")))
  void Limit(float peak);
#endif
  // Runs once a sample per pickup, inlined into Render(): stereo reads two,
  // and out of line each call reloaded every constant it uses.
  __attribute__((always_inline)) inline float ReadPickup(
      float phase,
      float timbre,
      float fold_gain,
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
  // The mean position and velocity the last step left behind (rounding
  // only), taken off at the next step.
  float position_drift_;
  float velocity_drift_;
  float scan_phase_;
  float physics_phase_;
  bool reset_pending_;
  // When the masses and the drive's shape are both due, they take turns.
  bool drive_shape_turn_;

  DISALLOW_COPY_AND_ASSIGN(ScannedEngine);
};

}  // namespace plaits

#endif  // PLAITS_DSP_ENGINE2_SCANNED_ENGINE_H_
