// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Mean-field coupled phase-oscillator synthesis engine: "a supersaw that finds
// itself".
//
// Seven band-limited voices, detuned like a supersaw, pull on each other
// through a mean-field (Kuramoto) coupling. Unlocked they are a lush detuned
// chorus; locked they are one big focused wave.
//
//   HARMONICS  Spread: the detune, 0 to +-0.7 semitones at the outer voice,
//              and with it a little random drift (life), up to an eighth of
//              the old Temperature control's noon shimmer.
//   TIMBRE     Coupling, scaled to the spread so the knob always runs from
//              none locked to all locked: the voices are captured one or two
//              at a time, nearest to the centre first, so turning it thins
//              the chorus voice by voice.
//   MORPH      Cluster order: the flock settles into 1, 2, 3 or 4 evenly
//              spaced groups. The groups' waves cancel all but every 2nd, 3rd
//              or 4th harmonic, so the register steps up an octave, a twelfth,
//              two octaves, reached by the voices reorganising themselves.
//   TWIST      Wave: the voices' shape on the shared wave scroll
//              (wave_scroll.h), from triangle through saw (noon) to square.
//              The sine end is left out: a sine flock's cluster states cancel
//              to near silence.

#include "plaits/dsp/engine2/phase_flock_engine.h"
#include "plaits/build_config.h"

#include <algorithm>
#include <cmath>

#include "plaits/dsp/oscillator/sine_oscillator.h"
#include "plaits/dsp/oscillator/wave_scroll.h"
#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/polyblep.h"
#include "stmlib/dsp/units.h"
#include "stmlib/utils/random.h"

namespace plaits {

using namespace std;
using namespace stmlib;

namespace {

// Detune shape in stereo order, slightly asymmetric so the beating never
// settles into a pattern. The distances from the centre are spaced out
// (0.1, 0.13, 0.38, 0.42, 0.93, 1) so that, as COUPLING rises, the voices are
// captured in pairs across the knob rather than all at once.
const float kFlockDetune[kNumPhaseFlockOscillators] = {
  -1.0f, -0.42f, -0.13f, 0.0f, 0.1f, 0.38f, 0.93f
};

const float kFlockInitialPhase[kNumPhaseFlockOscillators] = {
  0.031f, 0.647f, 0.287f, 0.903f, 0.491f, 0.154f, 0.778f
};

// Fixed stereo positions, spread evenly in detune order so that the voice
// with zero detuning sits exactly at the centre of the field.
const float kFlockPan[kNumPhaseFlockOscillators] = {
  0.10f, 0.2333f, 0.3667f, 0.50f, 0.6333f, 0.7667f, 0.90f
};

// The coupling is a control-rate process, refreshed every 4 samples.
const size_t kFlockUpdate = 4;

inline float Wrap(float phase) {
  phase -= static_cast<float>(static_cast<int>(phase));
  if (phase < 0.0f) {
    phase += 1.0f;
  }
  return phase;
}

inline float LimitAudio(float sample) {
  sample /= 1.0f + 0.30f * fabsf(sample);
  CONSTRAIN(sample, -1.0f, 1.0f);
  return sample;
}

// The pull of the k-th circular moment (c, s) on a voice at (ck, sk).
inline float Pull(float c, float s, float ck, float sk) {
  return s * ck - c * sk;
}

}  // namespace

void PhaseFlockEngine::Init(BufferAllocator* allocator) {
  Reset();
}

void PhaseFlockEngine::Reset() {
  reset_pending_ = true;
  gain_ = 1.0f;
  coherence_ = 0.0f;
  for (int i = 0; i < kNumPhaseFlockOscillators; ++i) {
    phase_[i] = 0.0f;
    increment_[i] = 0.0f;
    next_sample_[i] = 0.0f;
    tri_next_[i] = 0.0f;
    copy_next_[i] = 0.0f;
    copy_lp_[i] = 0.0f;
  }
}

void PhaseFlockEngine::Scatter() {
  for (int i = 0; i < kNumPhaseFlockOscillators; ++i) {
    phase_[i] = kFlockInitialPhase[i];
    next_sample_[i] = 0.0f;
  }
}

void PhaseFlockEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  if (reset_pending_ || (parameters.trigger & TRIGGER_RISING_EDGE)) {
    Scatter();
    reset_pending_ = false;
  }

  const float f0 = min(0.2f, NoteToFrequency(parameters.note));
  const float h = parameters.harmonics;
  const float hh = 0.5f * h;
  const float spread = 2.0f * hh * Sqrt(hh);  // semitones, at the outer voice
  float natural[kNumPhaseFlockOscillators];
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
  float natural_ratio[kNumPhaseFlockOscillators];
#endif
  for (int i = 0; i < kNumPhaseFlockOscillators; ++i) {
    natural[i] = min(0.24f, f0 * SemitonesToRatio(spread * kFlockDetune[i]));
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    natural_ratio[i] = natural[i] / (f0 > 1.0e-9f ? f0 : 1.0e-9f);
#endif
  }

  // TIMBRE: a coupling that captures the outermost voice at the top of the
  // knob, whatever the spread (with a floor so it still aligns phases at zero
  // spread). Capture runs across the knob; the last stretch squeezes the
  // locked flock tight, its phases aligned into one focused wave.
  const float reach = max(SemitonesToRatio(spread) - 1.0f, 0.004f) * f0;
  const float t = parameters.timbre;
  const float t3 = t * t * t;
  const float coupling = reach * (0.55f * t * t + 6.0f * t3 * t3);

  // MORPH: 1 to 4 groups, each held for most of a third of the knob and
  // crossfaded into the next over the last 30% of it.
  const float x = parameters.morph * 3.0f;
  int k0 = static_cast<int>(x);
  if (k0 > 2) k0 = 2;
  float w = (x - static_cast<float>(k0) - 0.7f) / 0.3f;
  if (parameters.morph >= 1.0f) w = 1.0f;
  CONSTRAIN(w, 0.0f, 1.0f);
  const int ka = k0 + 1;
  const int kb = k0 + 2;

  // Life rides on HARMONICS: a random kick to every phase at each coupling
  // update, which competes with the coupling as noise does in the stochastic
  // Kuramoto model. Off at zero spread; at full spread an eighth of the old
  // Temperature control's noon amount. Scaling with the square root of the
  // frequency keeps the diffusion per note cycle the same at every pitch.
  const float temperature = h <= 0.0f
      ? 0.0f
      : 0.125f * SemitonesToRatio(48.0f * (0.5f * h - 1.0f));
  const float kick_scale = temperature * 2.68f * Sqrt(f0) * 3.4641016f * \
      0.70710678f;  // sqrt(12) for a unit-variance uniform; 4-sample updates

  // TWIST: triangle (1) through saw (2) to square (3).
  const float wave = 1.0f + 2.0f * parameters.macro;
  const float wave_gain = WaveScrollGain(wave);
  const float pw = WaveScrollPulseWidth(min(wave, 2.0f));
  const float su = 1.0f / pw;
  const float sd = 1.0f / max(1.0f - pw, 1.0e-4f);
  const float q = wave - 2.0f;

  const bool stereo = (PLAITS_STEREO_PHASE_FLOCK && parameters.stereo);
  float pan_left[kNumPhaseFlockOscillators];
  float pan_right[kNumPhaseFlockOscillators];
  if (stereo) {
    for (int i = 0; i < kNumPhaseFlockOscillators; ++i) {
      StereoPanGains(kFlockPan[i], &pan_left[i], &pan_right[i]);
    }
  }

  float hp_coefficient[kNumPhaseFlockOscillators];
  for (size_t sample = 0; sample < size; ++sample) {
    if ((sample % kFlockUpdate) == 0) {
      // The moments of the flock: the mean of e^{i k theta} for k = 1..4.
      float c[5] = { 0.0f };
      float sn[5] = { 0.0f };
      float ck[kNumPhaseFlockOscillators][5];
      float sk[kNumPhaseFlockOscillators][5];
      for (int i = 0; i < kNumPhaseFlockOscillators; ++i) {
        // One lookup pair; the higher harmonics by angle products.
        const float s1 = SineNoWrap(phase_[i]);
        const float c1 = SineNoWrap(phase_[i] + 0.25f);
        const float s2 = 2.0f * s1 * c1;
        const float c2 = c1 * c1 - s1 * s1;
        sk[i][1] = s1;
        ck[i][1] = c1;
        sk[i][2] = s2;
        ck[i][2] = c2;
        sk[i][3] = s2 * c1 + c2 * s1;
        ck[i][3] = c2 * c1 - s2 * s1;
        sk[i][4] = 2.0f * s2 * c2;
        ck[i][4] = c2 * c2 - s2 * s2;
        for (int k = 1; k <= 4; ++k) {
          c[k] += ck[i][k];
          sn[k] += sk[i][k];
        }
      }
      for (int k = 1; k <= 4; ++k) {
        c[k] *= 1.0f / kNumPhaseFlockOscillators;
        sn[k] *= 1.0f / kNumPhaseFlockOscillators;
      }
      // How coherent the dominant harmonic is, for the level compensation.
      const float ra = Sqrt(c[ka] * c[ka] + sn[ka] * sn[ka]);
      const float rb = Sqrt(c[kb] * c[kb] + sn[kb] * sn[kb]);
      coherence_ = ra + (rb - ra) * w;
      for (int i = 0; i < kNumPhaseFlockOscillators; ++i) {
        // Pull toward the k-th moment (k groups), and for k > 1 push away
        // from the first (and, for four groups, the second), so the groups
        // come out balanced and the lower harmonics cancel.
        float pull[2];
        const int kk[2] = { ka, kb };
        for (int j = 0; j < 2; ++j) {
          const int k = kk[j];
          float a = Pull(c[k], sn[k], ck[i][k], sk[i][k]);
          if (k > 1) a -= Pull(c[1], sn[1], ck[i][1], sk[i][1]);
          if (k == 4) a -= 0.5f * Pull(c[2], sn[2], ck[i][2], sk[i][2]);
          pull[j] = a;
        }
        const float attraction = pull[0] + (pull[1] - pull[0]) * w;
        float increment = natural[i] + coupling * attraction;
        CONSTRAIN(increment, 0.0f, 0.24f);
        increment_[i] = increment;
        if (q > 0.0f && q < 1.0f) {
          // The copy's high-pass tracks the voice's pitch at control rate.
          float fc = WaveScrollCutoff(q) * increment;
          if (fc > 0.45f) fc = 0.45f;
          const float sine = Sine(0.5f * fc);  // sin(pi fc)
          // tan / (1 + tan): the one-pole's coefficient.
          hp_coefficient[i] = sine / (sine + Sine(0.5f * fc + 0.25f));
        }
        if (kick_scale > 0.0f) {
          phase_[i] = Wrap(
              phase_[i] + kick_scale * (Random::GetFloat() - 0.5f));
        }
      }
    }

#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    const float offset = parameters.frequency_offset
        ? parameters.frequency_offset[sample]
        : 0.0f;
#endif

    // Seven band-limited voices on the wave scroll, each from its own coupled
    // phase: a triangle whose peak slides from mid-cycle to the end
    // (BLAMP-corrected corners), the saw (BLEP), and, toward the square, the
    // saw minus its half-cycle-shifted copy through a pitch-tracking
    // high-pass, as WaveScrollOscillator does. A negative increment (linear
    // through-zero FM) runs the phase backwards: the steps then rise instead
    // of fall, while the triangle's corners bend the same way.
    float sum = 0.0f;
    float sines = 0.0f;
    float left = 0.0f;
    float right = 0.0f;
    for (int i = 0; i < kNumPhaseFlockOscillators; ++i) {
      float inc = increment_[i];
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
      if (parameters.frequency_offset) {
        inc += offset * natural_ratio[i];
        CONSTRAIN(inc, -0.24f, 0.24f);
      }
#endif
      const float magnitude = fabsf(inc);
      const float p0 = phase_[i];
      const float u = p0 + inc;  // unwrapped
      float p = u;
      float wrap = 0.0f;  // +1 wrapping forward, -1 backward
      float tw = 0.0f;
      if (u >= 1.0f) {
        p -= 1.0f;
        wrap = 1.0f;
        tw = p / magnitude;
      } else if (u < 0.0f) {
        p += 1.0f;
        wrap = -1.0f;
        tw = -u / magnitude;
      }

      // The saw.
      float saw_this = next_sample_[i];
      float saw_next = 0.0f;
      if (wrap != 0.0f) {
        saw_this -= wrap * ThisBlepSample(tw);
        saw_next -= wrap * NextBlepSample(tw);
      }
      saw_next += p;
      next_sample_[i] = saw_next;

      float v;
      if (q < 0.0f) {
        float tri_this = tri_next_[i];
        float tri_next = 0.0f;
        const float step = (su + sd) * magnitude;
        // The top corner, at pw.
        float t_top = -1.0f;
        if (inc > 0.0f && p0 < pw && u >= pw) {
          t_top = (u - pw) / magnitude;
        } else if (inc < 0.0f && p0 >= pw && u < pw) {
          t_top = (pw - u) / magnitude;
        }
        if (t_top >= 0.0f) {
          tri_this -= step * ThisIntegratedBlepSample(t_top);
          tri_next -= step * NextIntegratedBlepSample(t_top);
        }
        // The bottom corner, at the wrap.
        if (wrap != 0.0f) {
          tri_this += step * ThisIntegratedBlepSample(tw);
          tri_next += step * NextIntegratedBlepSample(tw);
        }
        tri_next += p < pw ? p * su : 1.0f - (p - pw) * sd;
        tri_next_[i] = tri_next;
        const float tri = 2.0f * tri_this - 1.0f;
        // Near the saw the falling side is under two samples long: the
        // corrected saw takes over.
        const float excess = 2.5f * magnitude - (1.0f - pw);
        v = tri;
        if (excess > 0.0f) {
          float steep = excess / (1.5f * magnitude + 1.0e-9f);
          if (steep > 1.0f) steep = 1.0f;
          v += ((2.0f * saw_this - 1.0f) - tri) * steep;
        }
      } else {
        v = 2.0f * saw_this - 1.0f;
        // The copy, half a cycle on: its edge comes as the phase crosses 0.5.
        float c_this = copy_next_[i];
        float c_next = 0.0f;
        if (inc > 0.0f && p0 < 0.5f && u >= 0.5f) {
          const float te = (u - 0.5f) / magnitude;
          c_this -= ThisBlepSample(te);
          c_next -= NextBlepSample(te);
        } else if (inc < 0.0f && p0 >= 0.5f && u < 0.5f) {
          const float te = (0.5f - u) / magnitude;
          c_this += ThisBlepSample(te);
          c_next += NextBlepSample(te);
        }
        float cu = p + 0.5f;
        if (cu >= 1.0f) cu -= 1.0f;
        c_next += cu;
        copy_next_[i] = c_next;
        const float copy = 2.0f * c_this - 1.0f;
        if (q > 0.0f) {
          float hp_out = copy;
          if (q < 1.0f) {
            copy_lp_[i] += hp_coefficient[i] * (copy - copy_lp_[i]);
            hp_out = copy - copy_lp_[i];
          }
          v -= hp_out;
        }
      }
      v *= wave_gain;
      phase_[i] = p;
      sum += v;
      sines += SineNoWrap(p);
      if (stereo) {
        left += pan_left[i] * v;
        right += pan_right[i] * v;
      }
    }

    // Level: a locked flock adds up coherently, a dispersed one by power, so
    // divide by the expected amplitude. Higher cluster orders keep only every
    // k-th harmonic, whose level falls as 1/k: give it back. Smoothed.
    const float expected = Sqrt(
        1.0f / kNumPhaseFlockOscillators + \
        (1.0f - 1.0f / kNumPhaseFlockOscillators) * coherence_ * coherence_);
    const float order = static_cast<float>(ka) + \
        static_cast<float>(kb - ka) * w;
    gain_ += (order / (expected * kNumPhaseFlockOscillators) - gain_) * \
        0.002f;
    if (stereo) {
      out[sample] = LimitAudio(left * gain_ * 0.75f);
      aux[sample] = LimitAudio(right * gain_ * 0.75f);
    } else {
      out[sample] = LimitAudio(sum * gain_ * 0.75f);
      aux[sample] = LimitAudio(sines * gain_ * 0.9f);
    }
  }
}

}  // namespace plaits
