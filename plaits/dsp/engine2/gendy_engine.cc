// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Dynamic stochastic (GENDY-inspired) synthesis engine.

#include "plaits/dsp/engine2/gendy_engine.h"

#include "plaits/build_config.h"

#include <algorithm>

#include "stmlib/utils/random.h"

namespace plaits {

using namespace std;
using namespace stmlib;

void GendyEngine::Init(BufferAllocator* allocator) {
  Reset();
}

void GendyEngine::Reset() {
  phase_ = 0.0f;
#if PLAITS_BUILD_EXTENDED_TZFM
  travel_phase_ = 0.0f;
  signed_active_ = false;
  transition_[0] = transition_[1] = 0.0f;
  previous_output_[0] = previous_output_[1] = 0.0f;
#endif
  segment_ = 0;
  num_breakpoints_ = 0;
  curve_[0].segment = curve_[1].segment = -1;
}

float GendyEngine::Walk(
    float value,
    float amount,
    float minimum,
    float maximum) {
  value += (2.0f * Random::GetFloat() - 1.0f) * amount;
  if (value > maximum) {
    value = maximum - (value - maximum);
  } else if (value < minimum) {
    value = minimum + (minimum - value);
  }
  CONSTRAIN(value, minimum, maximum);
  return value;
}

void GendyEngine::Randomize(int num_breakpoints) {
  num_breakpoints_ = num_breakpoints;
  for (int i = 0; i < num_breakpoints_; ++i) {
    amplitude_[i] = 2.0f * Random::GetFloat() - 1.0f;
    duration_[i] = 0.5f + Random::GetFloat();
  }
  UpdateBoundaries();
  phase_ = 0.0f;
#if PLAITS_BUILD_EXTENDED_TZFM
  travel_phase_ = 0.0f;
  signed_active_ = false;
  transition_[0] = transition_[1] = 0.0f;
  previous_output_[0] = previous_output_[1] = 0.0f;
#endif
  segment_ = 0;
}

// The smooth side of MACRO. Over smoothness 0 to 1 the string goes from
// straight lines, through a spline that passes every breakpoint without
// corners (0.5: Catmull-Rom, tangents weighted by the segment lengths), to a
// cubic B-spline (1) that the breakpoints only guide, drawing broad curves
// that span several of them. The tangents only change with the segment or
// the breakpoints, so they are kept in *curve between samples.
float GendyEngine::SmoothSample(
    GendySegmentCurve* curve,
    int segment,
    float t,
    float smoothness) {
  if (curve->segment != segment) {
    const int previous = segment == 0 ? num_breakpoints_ - 1 : segment - 1;
    const int next = segment + 1 == num_breakpoints_ ? 0 : segment + 1;
    const int after_next = next + 1 == num_breakpoints_ ? 0 : next + 1;
    const float p_previous = amplitude_[previous];
    const float p0 = amplitude_[segment];
    const float p1 = amplitude_[next];
    const float p2 = amplitude_[after_next];
    const float start = segment == 0 ? 0.0f : boundary_[segment - 1];
    const float w = max(1e-6f, boundary_[segment] - start);
    const float w_previous = max(1e-6f, previous == 0 ?
        boundary_[0] : boundary_[previous] - boundary_[previous - 1]);
    const float w_next = max(1e-6f, next == 0 ?
        boundary_[0] : boundary_[next] - boundary_[next - 1]);
    curve->segment = segment;
    curve->p_previous = p_previous;
    curve->p0 = p0;
    curve->p1 = p1;
    curve->p2 = p2;
    curve->w = w;
    curve->m0 = ((p0 - p_previous) / w_previous * w + \
        (p1 - p0) / w * w_previous) / (w_previous + w);
    curve->m1 = ((p1 - p0) / w * w_next + \
        (p2 - p1) / w_next * w) / (w + w_next);
  }

  const float p0 = curve->p0;
  const float p1 = curve->p1;
  const float w = curve->w;
  const float linear = p0 + (p1 - p0) * t;
  const float t2 = t * t;
  const float t3 = t2 * t;
  const float spline = (2.0f * t3 - 3.0f * t2 + 1.0f) * p0 + \
      (t3 - 2.0f * t2 + t) * w * curve->m0 + \
      (-2.0f * t3 + 3.0f * t2) * p1 + (t3 - t2) * w * curve->m1;

  float sample;
  if (smoothness < 0.5f) {
    sample = linear + (spline - linear) * 2.0f * smoothness;
  } else {
    const float u = 1.0f - t;
    const float broad = (u * u * u * curve->p_previous + \
        (3.0f * t3 - 6.0f * t2 + 4.0f) * p0 + \
        (-3.0f * t3 + 3.0f * t2 + 3.0f * t + 1.0f) * p1 + \
        t3 * curve->p2) / 6.0f;
    sample = spline + (broad - spline) * (2.0f * smoothness - 1.0f);
  }
  CONSTRAIN(sample, -1.0f, 1.0f);
  return sample;
}

void GendyEngine::Resize(int num_breakpoints) {
  // One breakpoint at a time, so the wave survives a HARMONICS sweep.
  while (num_breakpoints_ < num_breakpoints) {
    // A new breakpoint splits the longest segment at the point where the
    // string already runs, leaving the straight-line wave unchanged.
    int longest = 0;
    for (int i = 1; i < num_breakpoints_; ++i) {
      if (duration_[i] > duration_[longest]) {
        longest = i;
      }
    }
    const int next = longest + 1 == num_breakpoints_ ? 0 : longest + 1;
    const float middle = 0.5f * (amplitude_[longest] + amplitude_[next]);
    const float half = 0.5f * duration_[longest];
    for (int i = num_breakpoints_; i > longest + 1; --i) {
      amplitude_[i] = amplitude_[i - 1];
      duration_[i] = duration_[i - 1];
    }
    duration_[longest] = half;
    amplitude_[longest + 1] = middle;
    duration_[longest + 1] = half;
    ++num_breakpoints_;
    UpdateBoundaries();
    segment_ = 0;
  }
  while (num_breakpoints_ > num_breakpoints) {
    // The breakpoint that goes is the one whose loss changes the shape least:
    // the smallest distance from the line through its neighbours, weighted by
    // the time it spans. Its time goes to the segment before it.
    int best = 1;
    float best_cost = 1e9f;
    for (int j = 1; j < num_breakpoints_; ++j) {
      const int next = j + 1 == num_breakpoints_ ? 0 : j + 1;
      const float span = duration_[j - 1] + duration_[j];
      const float line = amplitude_[j - 1] + \
          (amplitude_[next] - amplitude_[j - 1]) * duration_[j - 1] / span;
      const float cost = fabsf(amplitude_[j] - line) * span;
      if (cost < best_cost) {
        best_cost = cost;
        best = j;
      }
    }
    duration_[best - 1] += duration_[best];
    for (int i = best; i < num_breakpoints_ - 1; ++i) {
      amplitude_[i] = amplitude_[i + 1];
      duration_[i] = duration_[i + 1];
    }
    --num_breakpoints_;
    UpdateBoundaries();
    segment_ = 0;
  }
}

void GendyEngine::UpdateBoundaries() {
  float total = 0.0f;
  for (int i = 0; i < num_breakpoints_; ++i) {
    total += duration_[i];
  }
  float cumulative = 0.0f;
  for (int i = 0; i < num_breakpoints_; ++i) {
    cumulative += duration_[i] / total;
    boundary_[i] = cumulative;
  }
  boundary_[num_breakpoints_ - 1] = 1.0f;
  curve_[0].segment = curve_[1].segment = -1;
}

void GendyEngine::Mutate(float amplitude_step, float duration_step) {
  float mean = 0.0f;
  for (int i = 0; i < num_breakpoints_; ++i) {
    amplitude_[i] = Walk(amplitude_[i], amplitude_step, -1.0f, 1.0f);
    duration_[i] = Walk(duration_[i], duration_step, 0.2f, 2.5f);
    mean += amplitude_[i];
  }
  mean /= static_cast<float>(num_breakpoints_);
  for (int i = 0; i < num_breakpoints_; ++i) {
    amplitude_[i] -= mean;
    CONSTRAIN(amplitude_[i], -1.0f, 1.0f);
  }
  UpdateBoundaries();
}

void GendyEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  // Nine breakpoints retain a broad range of stochastic shapes without the
  // noise-like upper extreme of the original twelve-breakpoint mapping.
  const int num_breakpoints = 3 + static_cast<int>(
      parameters.harmonics * 6.999f);
  // A trigger rerolls the whole wave; HARMONICS only adds or removes
  // breakpoints, keeping the rest of it.
  if (num_breakpoints_ < 3 || (parameters.trigger & TRIGGER_RISING_EDGE)) {
    Randomize(num_breakpoints);
  } else if (num_breakpoints != num_breakpoints_) {
    Resize(num_breakpoints);
  }

  const float frequency = min(0.24f, NoteToFrequency(parameters.note));
  const float complexity_compensation = 1.0f - 0.035f * \
      static_cast<float>(num_breakpoints - 3);
  const float amplitude_step = (0.005f + \
      0.3f * parameters.timbre * parameters.timbre) * \
      complexity_compensation;
  const float duration_step = (0.005f + \
      0.75f * parameters.morph * parameters.morph) * \
      complexity_compensation;

  const float smoothness = parameters.macro * 2.0f - 1.0f;

  for (size_t i = 0; i < size; ++i) {
    float f = frequency;
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    if (parameters.frequency_offset) {
      f += parameters.frequency_offset[i];
      CONSTRAIN(f, parameters.extended_tzfm_active() ? -0.24f : 0.0f, 0.24f);
    }
#endif
    bool cycle;
#if PLAITS_BUILD_EXTENDED_TZFM
    if (parameters.extended_tzfm_active()) {
      if (!signed_active_) travel_phase_ = phase_;
      signed_active_ = true;
      cycle = TzfmClock(fabsf(f), &travel_phase_) != 0;
      phase_ = TzfmWrap(phase_ + f);
    } else {
      signed_active_ = false;
#else
    {
#endif
      phase_ += f;
      cycle = phase_ >= 1.0f;
      if (cycle) phase_ -= 1.0f;
    }
    if (cycle) {
      Mutate(amplitude_step, duration_step);
      segment_ = 0;
    }
#if PLAITS_BUILD_EXTENDED_TZFM
    if (parameters.extended_tzfm_active()) segment_ = 0;
#endif
    while (segment_ < num_breakpoints_ - 1 &&
        phase_ >= boundary_[segment_]) {
      ++segment_;
    }

    const int next = segment_ + 1 == num_breakpoints_ ? 0 : segment_ + 1;
    const float start = segment_ == 0 ? 0.0f : boundary_[segment_ - 1];
    const float width = boundary_[segment_] - start;
    float t = (phase_ - start) / width;
    CONSTRAIN(t, 0.0f, 1.0f);

    const float stepped = amplitude_[segment_];
    const float linear = stepped + (amplitude_[next] - stepped) * t;
    float sample;
    if (parameters.macro < 0.5f) {
      sample = stepped + (linear - stepped) * parameters.macro * 2.0f;
    } else if (smoothness == 0.0f) {
      sample = linear;
    } else {
      sample = SmoothSample(&curve_[0], segment_, t, smoothness);
    }
    out[i] = sample * 0.8f;
    if ((PLAITS_STEREO_GENDY && parameters.stereo)) {
      // OUT/AUX become L/R: the breakpoints mutate and phase_/segment_ advance
      // once (shared), and the R channel reads the same breakpoint set at the
      // antipodal phase with an independent segment lookup (not disturbing the
      // real segment_ state). The stepped AUX is dropped.
      float antipodal_phase = phase_ + 0.5f;
      if (antipodal_phase >= 1.0f) {
        antipodal_phase -= 1.0f;
      }
      int segment_r = 0;
      while (segment_r < num_breakpoints_ - 1 &&
          antipodal_phase >= boundary_[segment_r]) {
        ++segment_r;
      }
      const int next_r = segment_r + 1 == num_breakpoints_ ? 0 : segment_r + 1;
      const float start_r = segment_r == 0 ? 0.0f : boundary_[segment_r - 1];
      const float width_r = boundary_[segment_r] - start_r;
      float t_r = (antipodal_phase - start_r) / width_r;
      CONSTRAIN(t_r, 0.0f, 1.0f);

      const float stepped_r = amplitude_[segment_r];
      const float linear_r = stepped_r + (amplitude_[next_r] - stepped_r) * t_r;
      float sample_r;
      if (parameters.macro < 0.5f) {
        sample_r = stepped_r + (linear_r - stepped_r) * parameters.macro * 2.0f;
      } else if (smoothness == 0.0f) {
        sample_r = linear_r;
      } else {
        sample_r = SmoothSample(&curve_[1], segment_r, t_r, smoothness);
      }
      aux[i] = sample_r * 0.8f;
    } else {
      aux[i] = stepped * 0.65f;
    }
#if PLAITS_BUILD_EXTENDED_TZFM
    if (parameters.extended_tzfm_active()) {
      if (cycle && phase_ > fabsf(f)) {
        transition_[0] = previous_output_[0] - out[i];
        transition_[1] = previous_output_[1] - aux[i];
      }
      out[i] += transition_[0];
      aux[i] += transition_[1];
      transition_[0] *= 0.75f;
      transition_[1] *= 0.75f;
    } else {
      transition_[0] = transition_[1] = 0.0f;
    }
    previous_output_[0] = out[i];
    previous_output_[1] = aux[i];
#endif
  }
}

}  // namespace plaits
