// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Mean-field coupled phase-oscillator synthesis engine: "a supersaw that finds
// itself".
//
// Four band-limited voices, detuned like a supersaw, pull on each other
// through a mean-field (Kuramoto) coupling. Unlocked they are a lush detuned
// chorus; locked they are one big focused wave. (Seven voices, the classic
// supersaw count, cost twice the module's audio budget, and five still missed
// deadlines; by ear, four were indistinguishable from either.)
//
//   HARMONICS  Spread: the detune, 0 to +-0.7 semitones at the outer voice,
//              and with it a little random drift (life), up to an eighth of
//              the old Temperature control's noon shimmer.
//   TIMBRE     Coupling, scaled to the spread so the knob always runs from
//              none locked to all locked: the voices are captured in pairs,
//              nearest to the centre first, so turning it thins the chorus
//              voice by voice.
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
// (0.38, 0.42, 0.93, 1) so that, as COUPLING rises, the voices are captured
// in pairs across the knob rather than all at once.
const float kFlockDetune[kNumPhaseFlockOscillators] = {
  -1.0f, -0.42f, 0.38f, 0.93f
};

const float kFlockInitialPhase[kNumPhaseFlockOscillators] = {
  0.031f, 0.647f, 0.154f, 0.778f
};

// Fixed stereo positions, spread evenly in detune order, the two inner voices
// either side of the centre of the field.
const float kFlockPan[kNumPhaseFlockOscillators] = {
  0.10f, 0.3667f, 0.6333f, 0.90f
};

// The coupling is a control-rate process, refreshed once per 12-sample block
// (4 kHz; every 8 samples did not fit the module's audio budget, and by ear
// the two were indistinguishable). Between two updates each voice renders its
// stretch on its own, with its state in registers rather than reloaded for
// every sample.
const size_t kFlockUpdate = 12;

// Wraps a kicked phase back into [0, 1). The kicks stay well under a cycle,
// so the phase is never more than one cycle out.
inline float Wrap(float phase) {
  if (phase >= 1.0f) {
    phase -= 1.0f;
  } else if (phase < 0.0f) {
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

// The attraction toward k groups: the pull of the k-th moment, and for k > 1
// a push away from the first (and, for four groups, the second), so the
// groups come out balanced and the lower harmonics cancel.
inline float Attraction(
    int k,
    const float* c,
    const float* s,
    const float* ck,
    const float* sk) {
  float a = Pull(c[k], s[k], ck[k], sk[k]);
  if (k > 1) a -= Pull(c[1], s[1], ck[1], sk[1]);
  if (k == 4) a -= 0.5f * Pull(c[2], s[2], ck[2], sk[2]);
  return a;
}

// TWIST's place on the wave scroll, fixed for the block.
struct FlockWave {
  float gain;
  float pw;  // the triangle's peak
  float su;  // its rising slope, 1 / pw
  float sd;  // its falling slope, 1 / (1 - pw)
  bool triangle;
  bool copy;    // toward the square: less the half-cycle-on copy...
  bool filter;  // ...through the pitch-tracking high-pass
};

// One voice's phase, its one-sample-delayed band-limited outputs (the saw,
// the triangle, the saw's half-cycle-on copy) and the copy's high-pass state.
struct FlockVoice {
  float phase;
  float saw;
  float tri;
  float copy;
  float copy_lp;
};

// A voice's stretch between two coupling updates, on the wave scroll: a
// triangle whose peak slides from mid-cycle to the end (BLAMP-corrected
// corners), the saw (BLEP), and, toward the square, the saw minus its
// half-cycle-shifted copy through a pitch-tracking high-pass, as
// WaveScrollOscillator does. Mixes the voice into a and b: in mono a is the
// flock (pan_a 1) and b its sines (the voice's phase as a sine); in stereo
// they are the left and right sums, at the voice's pan gains.
//
// Unmodulated, the increment is the coupling's: constant over the stretch
// and never negative. Everything that depends only on it is worked out once,
// and most samples hold no edge or corner at all: they skip straight to the
// plain wave, which knows which side of its corner (pw for the triangle, the
// copy's edge at 0.5 for the saw) the phase is on, since unmodulated the
// phase only crosses it at an event. Modulated (kModulated, audio-rate FM)
// the increment moves every sample, and a negative increment (linear
// through-zero FM) runs the phase backwards: the steps then rise instead of
// fall, while the triangle's corners bend the same way.
template<bool kModulated, int kStage>
inline void RenderFlockVoice(
    const FlockWave& wave,
    float increment,
    const float* offset,
    float offset_ratio,
    float hp_coefficient,
    FlockVoice* voice,
    bool mono,
    float pan_a,
    float pan_b,
    float* a,
    float* b,
    size_t size) {
  const float pw = wave.pw;
  const float su = wave.su;
  const float sd = wave.sd;
  const float gain = wave.gain;
  // kStage < 0: the stage comes from wave at run time; 0 triangle, 1 saw,
  // 2 square (the copy, unfiltered), 3 between saw and square (filtered).
  const bool triangle = kStage < 0 ? wave.triangle : kStage == 0;
  const bool copy_on = kStage < 0 ? wave.copy : kStage >= 2;
  const bool filter = kStage < 0 ? wave.filter : kStage == 3;
  float p = voice->phase;
  float saw_next = voice->saw;
  float tri_next = voice->tri;
  float c_next = voice->copy;
  float copy_lp = voice->copy_lp;

  // Unmodulated: the triangle's corner size, and how far it has been taken
  // over by the saw near the saw end (its falling side under two samples).
  float step = (su + sd) * increment;
  float steep = 0.0f;
  bool blend = false;
  if (!kModulated && triangle) {
    const float excess = 2.5f * increment - (1.0f - pw);
    if (excess > 0.0f) {
      steep = excess / (1.5f * increment + 1.0e-9f);
      if (steep > 1.0f) steep = 1.0f;
      blend = true;
    }
  }
  // The corner (or the copy's edge) still ahead of the phase this cycle.
  const float corner = triangle ? pw : 0.5f;
  bool before = p < corner;

  for (size_t j = 0; j < size; ++j) {
    float out;
    if (!kModulated) {
      const float u = p + increment;
      if (!(u >= 1.0f) && !(before && u >= corner)) {
        // No edge or corner this sample: the plain wave.
        p = u;
        const float saw_this = saw_next;
        saw_next = u;
        if (triangle) {
          const float tri_this = tri_next;
          tri_next = before ? u * su : 1.0f - (u - pw) * sd;
          const float tri = 2.0f * tri_this - 1.0f;
          out = tri;
          if (blend) {
            out += ((2.0f * saw_this - 1.0f) - tri) * steep;
          }
        } else {
          out = 2.0f * saw_this - 1.0f;
          const float c_this = c_next;
          float cu = u + 0.5f;
          if (cu >= 1.0f) cu -= 1.0f;
          c_next = cu;
          if (copy_on) {
            const float copy = 2.0f * c_this - 1.0f;
            float hp_out = copy;
            if (filter) {
              copy_lp += hp_coefficient * (copy - copy_lp);
              hp_out = copy - copy_lp;
            }
            out -= hp_out;
          }
        }
        const float v = out * gain;
        a[j] += pan_a * v;
        b[j] += mono ? SineNoWrap(p) : pan_b * v;
        continue;
      }
    }

    float inc = increment;
    if (kModulated) {
      inc += offset[j] * offset_ratio;
      CONSTRAIN(inc, -0.24f, 0.24f);
    }
    const float magnitude = kModulated ? fabsf(inc) : inc;
    const float p0 = p;
    const float u = p0 + inc;  // unwrapped
    p = u;
    bool wrapped = false;
    float wrap = 0.0f;  // +1 wrapping forward, -1 backward
    float tw = 0.0f;
    if (u >= 1.0f) {
      p -= 1.0f;
      wrapped = true;
      wrap = 1.0f;
      tw = p / magnitude;
    } else if (kModulated && u < 0.0f) {
      p += 1.0f;
      wrapped = true;
      wrap = -1.0f;
      tw = -u / magnitude;
    }

    // The saw.
    float saw_this = saw_next;
    saw_next = 0.0f;
    if (wrapped) {
      saw_this -= wrap * stmlib::ThisBlepSample(tw);
      saw_next -= wrap * stmlib::NextBlepSample(tw);
    }
    saw_next += p;

    if (triangle) {
      float tri_this = tri_next;
      tri_next = 0.0f;
      if (kModulated) step = (su + sd) * magnitude;
      // The top corner, at pw.
      bool top = false;
      float t_top = 0.0f;
      if ((kModulated ? inc > 0.0f && p0 < pw : before) && u >= pw) {
        t_top = (u - pw) / magnitude;
        top = true;
      } else if (kModulated && inc < 0.0f && p0 >= pw && u < pw) {
        t_top = (pw - u) / magnitude;
        top = true;
      }
      if (top) {
        tri_this -= step * stmlib::ThisIntegratedBlepSample(t_top);
        tri_next -= step * stmlib::NextIntegratedBlepSample(t_top);
      }
      // The bottom corner, at the wrap.
      if (wrapped) {
        tri_this += step * stmlib::ThisIntegratedBlepSample(tw);
        tri_next += step * stmlib::NextIntegratedBlepSample(tw);
      }
      before = p < pw;
      tri_next += before ? p * su : 1.0f - (p - pw) * sd;
      const float tri = 2.0f * tri_this - 1.0f;
      // Near the saw the falling side is under two samples long: the
      // corrected saw takes over.
      if (kModulated) {
        const float excess = 2.5f * magnitude - (1.0f - pw);
        blend = excess > 0.0f;
        if (blend) {
          steep = excess / (1.5f * magnitude + 1.0e-9f);
          if (steep > 1.0f) steep = 1.0f;
        }
      }
      out = tri;
      if (blend) {
        out += ((2.0f * saw_this - 1.0f) - tri) * steep;
      }
    } else {
      out = 2.0f * saw_this - 1.0f;
      // The copy, half a cycle on: its edge comes as the phase crosses 0.5.
      float c_this = c_next;
      c_next = 0.0f;
      if ((kModulated ? inc > 0.0f && p0 < 0.5f : before) && u >= 0.5f) {
        const float te = (u - 0.5f) / magnitude;
        c_this -= stmlib::ThisBlepSample(te);
        c_next -= stmlib::NextBlepSample(te);
      } else if (kModulated && inc < 0.0f && p0 >= 0.5f && u < 0.5f) {
        const float te = (0.5f - u) / magnitude;
        c_this += stmlib::ThisBlepSample(te);
        c_next += stmlib::NextBlepSample(te);
      }
      before = p < 0.5f;
      float cu = p + 0.5f;
      if (cu >= 1.0f) cu -= 1.0f;
      c_next += cu;
      const float copy = 2.0f * c_this - 1.0f;
      if (copy_on) {
        float hp_out = copy;
        if (filter) {
          copy_lp += hp_coefficient * (copy - copy_lp);
          hp_out = copy - copy_lp;
        }
        out -= hp_out;
      }
    }
    const float v = out * gain;
    a[j] += pan_a * v;
    b[j] += mono ? SineNoWrap(p) : pan_b * v;
  }

  voice->phase = p;
  voice->saw = saw_next;
  voice->tri = tri_next;
  voice->copy = c_next;
  voice->copy_lp = copy_lp;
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
  const float kick_scale = temperature * 2.68f * Sqrt(f0) * \
      3.4641016f * 1.2247449f;  // sqrt(12): a unit-variance uniform; and
                                // sqrt(12 / 8), as tuned at 8-sample updates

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

  // Which stage of the scroll, for the whole block: the triangle with its
  // peak sliding toward the saw, or the saw less its half-cycle-on copy,
  // high-passed between saw and square.
  FlockWave flock_wave;
  flock_wave.gain = wave_gain;
  flock_wave.pw = pw;
  flock_wave.su = su;
  flock_wave.sd = sd;
  flock_wave.triangle = q < 0.0f;
  flock_wave.copy = q > 0.0f;
  flock_wave.filter = q > 0.0f && q < 1.0f;
  const float cutoff = WaveScrollCutoff(q);

  // Level: a locked flock adds up coherently, a dispersed one by power, so
  // divide by the expected amplitude. Higher cluster orders keep only every
  // k-th harmonic, whose level falls as 1/k: give it back. Smoothed.
  const float order = static_cast<float>(ka) + \
      static_cast<float>(kb - ka) * w;

#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
  const float* frequency_offset = parameters.frequency_offset;
#endif

  float hp_coefficient[kNumPhaseFlockOscillators] = { 0.0f };
  for (size_t start = 0; start < size; start += kFlockUpdate) {
    const size_t span = min(kFlockUpdate, size - start);

    // The moments of the flock: the mean of e^{i k theta} for k = 1..4,
    // summed in registers. (All four, without branches: the pulls below
    // need only up to the highest order heard, but the branches cost more
    // than the products.)
    float ck[kNumPhaseFlockOscillators][5];
    float sk[kNumPhaseFlockOscillators][5];
    float c1_sum = 0.0f, c2_sum = 0.0f, c3_sum = 0.0f, c4_sum = 0.0f;
    float s1_sum = 0.0f, s2_sum = 0.0f, s3_sum = 0.0f, s4_sum = 0.0f;
    for (int i = 0; i < kNumPhaseFlockOscillators; ++i) {
      // One lookup pair; the higher harmonics by angle products.
      const float s1 = SineNoWrap(phase_[i]);
      const float c1 = SineNoWrap(phase_[i] + 0.25f);
      const float s2 = 2.0f * s1 * c1;
      const float c2 = c1 * c1 - s1 * s1;
      const float s3 = s2 * c1 + c2 * s1;
      const float c3 = c2 * c1 - s2 * s1;
      const float s4 = 2.0f * s2 * c2;
      const float c4 = c2 * c2 - s2 * s2;
      sk[i][1] = s1; ck[i][1] = c1;
      sk[i][2] = s2; ck[i][2] = c2;
      sk[i][3] = s3; ck[i][3] = c3;
      sk[i][4] = s4; ck[i][4] = c4;
      c1_sum += c1; c2_sum += c2; c3_sum += c3; c4_sum += c4;
      s1_sum += s1; s2_sum += s2; s3_sum += s3; s4_sum += s4;
    }
    const float n = 1.0f / kNumPhaseFlockOscillators;
    const float c[5] = { 0.0f, c1_sum * n, c2_sum * n, c3_sum * n, c4_sum * n };
    const float sn[5] = { 0.0f, s1_sum * n, s2_sum * n, s3_sum * n, s4_sum * n };
    // How coherent the dominant harmonic is, for the level compensation.
    const float ra = Sqrt(c[ka] * c[ka] + sn[ka] * sn[ka]);
    coherence_ = ra;
    if (w > 0.0f) {
      const float rb = Sqrt(c[kb] * c[kb] + sn[kb] * sn[kb]);
      coherence_ = ra + (rb - ra) * w;
    }
    for (int i = 0; i < kNumPhaseFlockOscillators; ++i) {
      // Pull toward k groups, crossfading into k + 1 (whose pull is only
      // worked out while it is heard).
      float attraction = Attraction(ka, c, sn, ck[i], sk[i]);
      if (w > 0.0f) {
        attraction += (Attraction(kb, c, sn, ck[i], sk[i]) - attraction) * w;
      }
      float increment = natural[i] + coupling * attraction;
      CONSTRAIN(increment, 0.0f, 0.24f);
      increment_[i] = increment;
      if (flock_wave.filter && start == 0) {
        // The copy's high-pass tracks the voice's pitch, once a block.
        float fc = cutoff * increment;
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

    // The voices, each across the whole stretch, summed in voice order.
    float sum[kFlockUpdate] = { 0.0f };
    float sines[kFlockUpdate] = { 0.0f };
    float left[kFlockUpdate] = { 0.0f };
    float right[kFlockUpdate] = { 0.0f };
    for (int i = 0; i < kNumPhaseFlockOscillators; ++i) {
      FlockVoice voice;
      voice.phase = phase_[i];
      voice.saw = next_sample_[i];
      voice.tri = tri_next_[i];
      voice.copy = copy_next_[i];
      voice.copy_lp = copy_lp_[i];
      float* a = sum;
      float* b = sines;
      float pan_a = 1.0f;
      float pan_b = 0.0f;
      if (stereo) {
        a = left;
        b = right;
        pan_a = pan_left[i];
        pan_b = pan_right[i];
      }
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
      if (frequency_offset) {
        RenderFlockVoice<true, -1>(
            flock_wave, increment_[i], frequency_offset + start,
            natural_ratio[i], hp_coefficient[i], &voice, !stereo, pan_a, pan_b,
            a, b, span);
      } else
#endif
      {
        const float hp = hp_coefficient[i];
        const float inc = increment_[i];
        if (flock_wave.triangle) {
          RenderFlockVoice<false, 0>(flock_wave, inc, NULL, 0.0f, hp, &voice,
              !stereo, pan_a, pan_b, a, b, span);
        } else if (!flock_wave.copy) {
          RenderFlockVoice<false, 1>(flock_wave, inc, NULL, 0.0f, hp, &voice,
              !stereo, pan_a, pan_b, a, b, span);
        } else if (!flock_wave.filter) {
          RenderFlockVoice<false, 2>(flock_wave, inc, NULL, 0.0f, hp, &voice,
              !stereo, pan_a, pan_b, a, b, span);
        } else {
          RenderFlockVoice<false, 3>(flock_wave, inc, NULL, 0.0f, hp, &voice,
              !stereo, pan_a, pan_b, a, b, span);
        }
      }
      phase_[i] = voice.phase;
      next_sample_[i] = voice.saw;
      tri_next_[i] = voice.tri;
      copy_next_[i] = voice.copy;
      copy_lp_[i] = voice.copy_lp;
    }

    const float expected = Sqrt(
        1.0f / kNumPhaseFlockOscillators + \
        (1.0f - 1.0f / kNumPhaseFlockOscillators) * coherence_ * coherence_);
    const float target = order / (expected * kNumPhaseFlockOscillators);
    for (size_t j = 0; j < span; ++j) {
      gain_ += (target - gain_) * 0.002f;
      if (stereo) {
        out[start + j] = LimitAudio(left[j] * gain_ * 0.75f);
        aux[start + j] = LimitAudio(right[j] * gain_ * 0.75f);
      } else {
        out[start + j] = LimitAudio(sum[j] * gain_ * 0.75f);
        aux[start + j] = LimitAudio(sines[j] * gain_ * 0.9f);
      }
    }
  }
}

}  // namespace plaits
