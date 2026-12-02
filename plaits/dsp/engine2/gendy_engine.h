// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Dynamic stochastic (GENDY-inspired) synthesis engine.
//
// A closed string of breakpoints random-walks in amplitude (TIMBRE) and
// duration (MORPH) once per cycle. HARMONICS sets the breakpoint count (3 to
// 9) and changes it one breakpoint at a time, keeping the wave: a new
// breakpoint splits the longest segment where the string already runs, and
// the one removed is the breakpoint whose loss changes the shape least. A
// trigger rerolls the whole wave. MACRO draws the string: stepped at 0,
// straight lines at noon, then a spline through every breakpoint, then broad
// B-spline curves that the breakpoints only guide.
//
// OUT: the breakpoint wave read by phase_/segment_. AUX: a stepped
// sample-and-hold of the breakpoint. In stereo mode, OUT/AUX become L/R: the
// breakpoint set mutates and phase_/segment_ advance once (shared), and the R
// channel reads the same breakpoints at the antipodal phase (half a cycle
// away) with an independent segment lookup, giving a decorrelated wave from
// the same breakpoint set; the stepped AUX is dropped.

#ifndef PLAITS_DSP_ENGINE2_GENDY_ENGINE_H_
#define PLAITS_DSP_ENGINE2_GENDY_ENGINE_H_

#include "plaits/dsp/engine/engine.h"

namespace plaits {

const int kMaxGendyBreakpoints = 12;

// The spline of one segment, kept while a channel stays in that segment.
struct GendySegmentCurve {
  int segment;  // -1 when stale.
  float p_previous, p0, p1, p2;
  float w, m0, m1;
};

class GendyEngine : public Engine {
 public:
  GendyEngine() { }
  ~GendyEngine() { }

  virtual void Init(stmlib::BufferAllocator* allocator);
  virtual void Reset();
  virtual void LoadUserData(const uint8_t* user_data) { }
  virtual void Render(const EngineParameters& parameters,
      float* out,
      float* aux,
      size_t size,
      bool* already_enveloped);
#if PLAITS_BUILD_EXTENDED_TZFM
  virtual bool linear_tzfm_capable() const { return true; }
#endif
  virtual bool stereo_capable() const { return PLAITS_STEREO_GENDY; }
  virtual bool fast_fm_capable() const { return true; }

 private:
  // Built for size: it runs only on a trigger or the first render, and the
  // experimental layout has no flash to spare.
#if defined(__clang__)
  void Randomize(int num_breakpoints);
#else
  __attribute__((optimize("Os")))
  void Randomize(int num_breakpoints);
#endif
  // Runs only when HARMONICS crosses a step: built for size, as above.
#if defined(__clang__)
  void Resize(int num_breakpoints);
#else
  __attribute__((optimize("Os")))
  void Resize(int num_breakpoints);
#endif
  void Mutate(float amplitude_step, float duration_step);
  // Once per cycle, not per sample: built for size too.
#if defined(__clang__)
  void UpdateBoundaries();
#else
  __attribute__((optimize("Os")))
  void UpdateBoundaries();
#endif
  float SmoothSample(
      GendySegmentCurve* curve,
      int segment,
      float t,
      float smoothness);
  float Walk(float value, float amount, float minimum, float maximum);

  float amplitude_[kMaxGendyBreakpoints];
  float duration_[kMaxGendyBreakpoints];
  float boundary_[kMaxGendyBreakpoints];
  GendySegmentCurve curve_[2];  // OUT, and R in stereo.
  float phase_;
#if PLAITS_BUILD_EXTENDED_TZFM
  float travel_phase_;
  bool signed_active_;
  float transition_[2], previous_output_[2];
#endif
  int segment_;
  int num_breakpoints_;

  DISALLOW_COPY_AND_ASSIGN(GendyEngine);
};

}  // namespace plaits

#endif  // PLAITS_DSP_ENGINE2_GENDY_ENGINE_H_
