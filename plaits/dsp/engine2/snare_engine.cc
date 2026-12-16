// Copyright 2012 Emilie Gillet.
// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Braids' SNARE: two decaying excitation pulses into two fixed-interval
// tonal resonators, and a decaying noise burst into a third, high, fixed
// resonator, all self-enveloping and summed.

#include "plaits/dsp/engine2/snare_engine.h"

#include <algorithm>
#include <cmath>

#include "plaits/build_config.h"
#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/parameter_interpolator.h"
#include "stmlib/utils/random.h"

namespace plaits {

using namespace std;
using namespace stmlib;

namespace {

// Braids' SVF coefficient formulas, re-derived from their closed forms
// (braids/resources/lookup_tables.py:98-107) -- see the header's RATE and
// TABLES notes for why this transfers at the table's own 96 kHz constant
// rather than being re-derived at Plaits' rate the way kick_engine.cc's
// KickResonanceDomain is.
inline float SvfFrequencyCoefficient(float note_semitones) {
  // NoteToFrequency(note) * kCorrectedSampleRate recovers the SAME raw Hz
  // value lookup_tables.py:98's `440 * 2^((note-69)/12)` computes (both
  // formulas share the A4=69=440 Hz reference; the multiply exactly cancels
  // NoteToFrequency's own kCorrectedSampleRate division), so this reuses
  // Plaits' own pitch LUT instead of a fresh powf/exp2f call. kCorrectedSampleRate
  // has NO effect on the result -- it cancels algebraically -- so SPEC R6 is
  // a non-issue for this specific quantity.
  const float cutoff_hz = NoteToFrequency(note_semitones) * kCorrectedSampleRate;
  float f_norm = cutoff_hz / kSnareSvfLutSampleRate;
  if (f_norm > kSnareSvfMaxNormalizedFrequency) {
    f_norm = kSnareSvfMaxNormalizedFrequency;
  }
  return 2.0f * SinPi(f_norm);
}

#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
inline float SvfFrequencyCoefficientFromPlaitsFrequency(float frequency) {
  float f_norm = frequency *
      (kCorrectedSampleRate / kSnareSvfLutSampleRate);
  if (f_norm > kSnareSvfMaxNormalizedFrequency) {
    f_norm = kSnareSvfMaxNormalizedFrequency;
  }
  return 2.0f * SinPi(f_norm);
}
#endif

inline float SvfResonanceDomain(float resonance_code) {
  // Interpolate824(lut_svf_damp, resonance << 17) indexes at
  // (resonance << 17) >> 24 = resonance >> 7 (svf.h:81); the generator's own
  // `resonance` (lookup_tables.py:102) is that index / 260.
  return resonance_code * (1.0f / 128.0f) * (1.0f / 260.0f);
}

inline float SvfDamp(float resonance_domain) {
  // lookup_tables.py:101-104's resonance term. The frequency-ceiling clamp
  // term is omitted -- it never binds for this engine's resonance codes,
  // verified against the real table; see the header's TABLES note.
  float damp = 2.0f * (1.0f - Sqrt(Sqrt(resonance_domain)));
  if (damp > 2.0f) {
    damp = 2.0f;
  }
  return damp;
}

// One Chamberlin SVF step (svf.h:78-98), bandpass output, in float.
inline float SvfStep(float in, float f, float damp, float& lp, float& bp) {
  const float notch = in - bp * damp;
  lp += f * bp;
  CONSTRAIN(lp, -kSnareClip, kSnareClip);
  const float hp = notch - lp;
  bp += f * hp;
  CONSTRAIN(bp, -kSnareClip, kSnareClip);
  return bp;
}

// braids/excitation.h, reproduced in float -- the same idiom kick_engine.
// cc's KickPulse uses, except this stores `level` from Trigger() (excitation.
// h's own level_ member) rather than taking it as a Process() argument:
// pulse 3's level varies per strike (see the header's PARAMETER MAPPING),
// where Kick's four levels never do.
struct SnarePulse {
  float state;
  int32_t counter;
  float level;

  inline void Reset() {
    state = 0.0f;
    counter = 0;
    level = 0.0f;
  }

  // Trigger does NOT reset state (excitation.h:56-59 has no such reset) --
  // a strike arriving mid-decay adds to whatever is still ringing down,
  // matching Braids exactly.
  inline void Trigger(int32_t delay_ticks, float lvl) {
    counter = delay_ticks + 1;
    level = lvl;
  }

  // excitation.h:61-63, checked AFTER Process() has run for this same
  // sample (contrast kick_engine.cc's KickPulse::DoneBefore, checked
  // BEFORE -- RenderSnare calls Process() before testing .done() at both
  // its call sites, digital_oscillator.cc:2429-2431 and :2434-2435, the
  // opposite order from RenderKick's :2348-2350).
  inline bool Done() const { return counter == 0; }

  // excitation.h:65-74. Braids' `state_` is an int32 in raw units, so
  // `state_ = state_ * decay_ >> 12` FLOORS every sample -- and that floor is
  // not a rounding detail here: pulse 3's coefficient is near unity (header
  // PARAMETER MAPPING), so the ~0.5-per-sample truncation loss overtakes the
  // exponential loss while the noise envelope is still ~29 dB above zero and
  // terminates it hard, where a pure float `state *= decay` rings on
  // asymptotically. Reproduced by truncating in Braids' own raw units --
  // `state` is never negative (Trigger adds fabsf(level)), so the int32 cast
  // IS floor, and costs two VCVT instructions rather than a libm floorf.
  inline float Process(float decay) {
    state = float(int32_t(state * 32768.0f * decay)) * (1.0f / 32768.0f);
    if (counter > 0) {
      --counter;
      if (counter == 0) {
        state += fabsf(level);
      }
    }
    return level < 0.0f ? -state : state;
  }
};

}  // namespace

void SnareEngine::Init(BufferAllocator* allocator) {
  (void) allocator;
  Reset();
}

void SnareEngine::Reset() {
  ever_struck_ = false;

  pulse0_state_ = 0.0f;
  pulse0_counter_ = 0;
  pulse0_level_ = 0.0f;
  pulse1_state_ = 0.0f;
  pulse1_counter_ = 0;
  pulse1_level_ = 0.0f;
  pulse2_state_ = 0.0f;
  pulse2_counter_ = 0;
  pulse2_level_ = 0.0f;
  pulse3_state_ = 0.0f;
  pulse3_counter_ = 0;
  pulse3_level_ = 0.0f;
  pulse3_decay_ = kSnarePulse3DecayBase * kSnarePulse3DecayNormalize;

  svf0_lp_ = 0.0f;
  svf0_bp_ = 0.0f;
  svf1_lp_ = 0.0f;
  svf1_bp_ = 0.0f;
  svf2_lp_ = 0.0f;
  svf2_bp_ = 0.0f;

  tone0_resonance_domain_ = SvfResonanceDomain(kSnareTone0ResonanceBase);
  tone1_resonance_domain_ = SvfResonanceDomain(kSnareTone1ResonanceBase);

  gain0_ = kSnareBalanceBase;
  gain1_ = kSnareBalanceBase;
  tone_mix_gain_ = 1.0f;
  noise_mix_gain_ = 1.0f;
  partial_spread_ = 1.0f;
}

void SnareEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  // The decay in this engine IS the note's whole loudness envelope --
  // Braids has no separate VCA stage, see the header's LINEAGE note.
  *already_enveloped = true;

  const bool stereo = PLAITS_STEREO_SNARE && parameters.stereo;

  const bool unpatched = (parameters.trigger & TRIGGER_UNPATCHED) != 0;
  const bool rising_edge = (parameters.trigger & TRIGGER_RISING_EDGE) != 0;
  // TRIGGER_UNPATCHED has no Braids equivalent; this follows struck_drum_
  // engine.cc's "unpatched fires once" convention -- see the header's
  // SELF-STRIKE note.
  const bool self_strike = unpatched && !ever_struck_;
  const bool strike = rising_edge || self_strike;

  float note = parameters.note;
  CONSTRAIN(note, kSnareMinNote, kSnareMaxNote);   // digital_oscillator.cc:120-124

  SnarePulse pulse0;
  pulse0.state = pulse0_state_;
  pulse0.counter = pulse0_counter_;
  pulse0.level = pulse0_level_;
  SnarePulse pulse1;
  pulse1.state = pulse1_state_;
  pulse1.counter = pulse1_counter_;
  pulse1.level = pulse1_level_;
  SnarePulse pulse2;
  pulse2.state = pulse2_state_;
  pulse2.counter = pulse2_counter_;
  pulse2.level = pulse2_level_;
  SnarePulse pulse3;
  pulse3.state = pulse3_state_;
  pulse3.counter = pulse3_counter_;
  pulse3.level = pulse3_level_;
  float pulse3_decay = pulse3_decay_;
  float tone0_resonance_domain = tone0_resonance_domain_;
  float tone1_resonance_domain = tone1_resonance_domain_;

  if (strike) {
    // digital_oscillator.cc:2400-2407, kept in Braids' own Q7-pitch-scaled
    // integer domain (pitch_ = note * 128) so every constant below
    // transfers at its literal source value -- see the header's PARAMETER
    // MAPPING.
    const float pitch_q7 = note * 128.0f;
    float decay = kSnareDecayPitchBase - pitch_q7;   // :2400
    // parameter_[1] is a true int16 in Braids -- floor it here so every
    // downstream comparison/arithmetic below matches Braids' integer
    // domain exactly, not just approximately.
    // HARMONICS is Decay alone: its whole travel is COLOR's old top half
    // (:2401), the decay stretch; COLOR's bottom half, the snap level, is
    // MORPH's (below). See THE FOURTH MACRO in the header.
    const float color_q15 = kSnareColorDecayThreshold + FloorNonNegative(
        parameters.harmonics * (32767.0f - kSnareColorDecayThreshold));
    decay += color_q15 - kSnareColorDecayThreshold;   // :2401
    if (decay > kSnareDecayMax) {
      decay = kSnareDecayMax;   // :2402-2404
    }

    // `decay >> 5` and `decay >> 14` are Braids' own integer right shifts,
    // i.e. FLOOR (decay is always > 0 in this engine's domain, so
    // FloorNonNegative's truncation is that floor). This is NOT a
    // sub-LSB rounding detail to smooth over: pulse_[3]'s decay coefficient
    // (below) sits within a few parts in 4096 of 1.0 (near-unity, i.e. a
    // very slowly decaying one-pole), so a fraction of one unit of
    // truncation error in `decay >> 14` compounds, over the thousands of
    // samples the noise envelope actually rings for, into a decay TIME
    // error of tens of percent -- reproducing the float closed form
    // continuously here, instead of the truncated integer, measured
    // +3 to +6 dB of excess mid/high-band energy on a real strike (the
    // "I used the mathematically correct value where Braids uses a
    // quantised one" trap, same class as particle-burst's resonator pole).
    tone0_resonance_domain = SvfResonanceDomain(
        kSnareTone0ResonanceBase +
        FloorNonNegative(decay * kSnareResonanceDecayScale));   // :2405
    tone1_resonance_domain = SvfResonanceDomain(
        kSnareTone1ResonanceBase +
        FloorNonNegative(decay * kSnareResonanceDecayScale));   // :2406
    // Braids' `decay >> 14` only ever reaches a couple of integers, so on its
    // own HARMONICS would switch between two noise lengths. HARMONICS 0 and 1
    // keep Braids' own coefficients; between them the coefficient's distance
    // from 1 (the decay rate) moves in a straight line instead of one step.
    const float rate_low = kSnarePulse3Unity - kSnarePulse3DecayBase -
        FloorNonNegative((kSnareDecayPitchBase - pitch_q7) * kSnarePulse3DecayScale);
    const float decay_high = kSnareDecayPitchBase - pitch_q7 +
        (32767.0f - kSnareColorDecayThreshold);
    const float rate_high = kSnarePulse3Unity - kSnarePulse3DecayBase -
        FloorNonNegative(min(decay_high, kSnareDecayMax) * kSnarePulse3DecayScale);
    const float rate = rate_low + (rate_high - rate_low) *
        parameters.harmonics;
    pulse3_decay = (kSnarePulse3Unity - rate) *
        kSnarePulse3DecayNormalize;   // :2407

    pulse0.Trigger(kSnarePulse0DelayTicks, kSnarePulse0Level);   // :2409
    pulse1.Trigger(kSnarePulse1DelayTicks, kSnarePulse1Level);   // :2410
    pulse2.Trigger(kSnarePulse2DelayTicks, kSnarePulse2Level);   // :2411

    // MORPH is Snap: up to noon the burst level (:2413-2416) rises from
    // Braids' quietest to its loudest, after the output fade-in below; past
    // noon it stays at the loudest while the tone fades out.
    float snappy = kSnareSnappyCeiling;   // :2413-2415
    {
      const float u = parameters.morph >= 0.5f ? 1.0f : parameters.morph * 2.0f;
      float v = (u - kSnareSnapFadeIn) / (1.0f - kSnareSnapFadeIn);
      CONSTRAIN(v, 0.0f, 1.0f);
      snappy = kSnareSnappyCeiling * v * v;
    }
    pulse3.Trigger(kSnarePulse3DelayTicks,
        kSnarePulse3LevelBase + snappy * kSnarePulse3LevelSlope);   // :2416

    ever_struck_ = true;
  }

  // TIMBRE: the live tonal balance (digital_oscillator.cc:2424-2425).
  const float target_gain0 = kSnareBalanceBase -
      parameters.timbre * kSnareBalanceSpan;
  const float target_gain1 = kSnareBalanceBase +
      parameters.timbre * kSnareBalanceSpan;

  // MORPH: Snap (header THE FOURTH MACRO). Past noon the tone fades out
  // under the snap, kick_engine.cc's own crossfade shape.
  float target_tone_mix_gain = 2.0f * (1.0f - parameters.morph);
  if (target_tone_mix_gain > 1.0f) {
    target_tone_mix_gain = 1.0f;
  }
  // The snap fades in over the first kSnareSnapFadeIn of the way to noon,
  // then the burst level (strike-time, above) carries it the rest.
  float target_noise_mix_gain =
      parameters.morph * 2.0f / kSnareSnapFadeIn;
  if (target_noise_mix_gain > 1.0f) {
    target_noise_mix_gain = 1.0f;
  }

  // TWIST: Spread (header THE FOURTH MACRO). Read block-rate, not
  // ParameterInterpolator-smoothed per sample: SvfFrequencyCoefficient's
  // sine, while it was libm sinf, was by far the most expensive thing in
  // this engine's inner loop (measured with qemu/estimate.py --sweep -- three
  // per-sample sinf calls put the whole engine at the edge of the module's
  // CPU budget; SinPi is a fraction of that), and
  // Braids itself already retunes svf_[0]/svf_[1] only once per
  // RenderSnare() call, i.e. at the SAME block rate this now matches
  // (digital_oscillator.cc:2420-2422 sit outside the per-sample while
  // loop). A hand-turned macro stepping at Plaits' own block rate
  // (12-24 samples, well under 1 ms) is inaudible; this is not the same
  // tradeoff as smoothing an audio-rate-modulated Braids parameter like
  // TIMBRE or COLOR, so it costs nothing this port is trying to preserve.
  partial_spread_ = ApplyTwist(
      1.0f, 0.0f, kSnareMaxPartialSpread, parameters.twist);

  const float f0 = SvfFrequencyCoefficient(
      note + kSnareTone0SemitoneOffset * partial_spread_);
  const float f1 = SvfFrequencyCoefficient(
      note + kSnareTone1SemitoneOffset * partial_spread_);
  const float f2 = SvfFrequencyCoefficient(note + kSnareNoiseSemitoneOffset);

#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
  const float root_frequency = std::max(
      1e-7f, NoteToFrequency(note));
  const float ratio0 = NoteToFrequency(
      note + kSnareTone0SemitoneOffset * partial_spread_) / root_frequency;
  const float ratio1 = NoteToFrequency(
      note + kSnareTone1SemitoneOffset * partial_spread_) / root_frequency;
  const float ratio2 = NoteToFrequency(
      note + kSnareNoiseSemitoneOffset) / root_frequency;
  size_t frequency_sample = 0;
#endif

  ParameterInterpolator gain0_modulation(&gain0_, target_gain0, size);
  ParameterInterpolator gain1_modulation(&gain1_, target_gain1, size);
  ParameterInterpolator tone_mix_modulation(
      &tone_mix_gain_, target_tone_mix_gain, size);
  ParameterInterpolator noise_mix_modulation(
      &noise_mix_gain_, target_noise_mix_gain, size);

  float svf0_lp = svf0_lp_;
  float svf0_bp = svf0_bp_;
  float svf1_lp = svf1_lp_;
  float svf1_bp = svf1_bp_;
  float svf2_lp = svf2_lp_;
  float svf2_bp = svf2_bp_;

  // The two tonal resonators' resonance is a per-strike snapshot (above);
  // the noise resonator's is fixed for the engine's whole life
  // (digital_oscillator.cc:2393) -- see the header's PARAMETER MAPPING.
  const float damp0 = SvfDamp(tone0_resonance_domain);
  const float damp1 = SvfDamp(tone1_resonance_domain);
  const float damp2 = SvfDamp(SvfResonanceDomain(kSnareNoiseResonanceCode));

  while (size--) {
    const float gain0 = gain0_modulation.Next();
    const float gain1 = gain1_modulation.Next();
    const float tone_mix_gain = tone_mix_modulation.Next();
    const float noise_mix_gain = noise_mix_modulation.Next();

    // digital_oscillator.cc:2428-2431.
    const float pulse0_out = pulse0.Process(kSnarePulse0Decay);
    const float pulse1_out = pulse1.Process(kSnarePulse1Decay);
    const bool pulse1_active = !pulse1.Done();
    const float excitation0 = pulse0_out + pulse1_out +
        (pulse1_active ? kSnarePulse1Hold : 0.0f);

    // digital_oscillator.cc:2433-2435.
    const float pulse2_out = pulse2.Process(kSnarePulse2Decay);
    const bool pulse2_active = !pulse2.Done();
    const float excitation1 = pulse2_out +
        (pulse2_active ? kSnarePulse2Hold : 0.0f);

    // digital_oscillator.cc:2437.
    const float random_sample = Random::GetSample() * (1.0f / 32768.0f);
    const float pulse3_out = pulse3.Process(pulse3_decay);
    const float noise_sample = random_sample * pulse3_out;

    // digital_oscillator.cc:2440-2442.
    float sample_f0 = f0;
    float sample_f1 = f1;
    float sample_f2 = f2;
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    if (parameters.frequency_offset) {
      const float instantaneous_root = std::max(
          1e-7f, root_frequency +
              parameters.frequency_offset[frequency_sample]);
      sample_f0 = SvfFrequencyCoefficientFromPlaitsFrequency(
          instantaneous_root * ratio0);
      sample_f1 = SvfFrequencyCoefficientFromPlaitsFrequency(
          instantaneous_root * ratio1);
      sample_f2 = SvfFrequencyCoefficientFromPlaitsFrequency(
          instantaneous_root * ratio2);
    }
#endif
    const float tone0 = SvfStep(
        excitation0, sample_f0, damp0, svf0_lp, svf0_bp) +
        excitation0 * kSnareDryMix;
    const float tone1 = SvfStep(
        excitation1, sample_f1, damp1, svf1_lp, svf1_bp) +
        excitation1 * kSnareDryMix;
    const float noise = SvfStep(
        noise_sample, sample_f2, damp2, svf2_lp, svf2_bp);

    // MORPH crossfades the tonal sum against the snap resonator around
    // Braids' native unweighted sum (digital_oscillator.cc:2439-2442).
    const float tone_sum = tone0 * gain0 + tone1 * gain1;
    float sample = tone_sum * tone_mix_gain + noise * noise_mix_gain;
    CONSTRAIN(sample, -kSnareClip, kSnareClip);   // :2443

    if (stereo) {
      // Mid/side: AUX is a component already summed into OUT, the same
      // relationship kick_engine.cc's raw-excitation AUX has to its own
      // OUT -- see the header's stereo note.
      const float side = kSnareStereoSpread * SoftClip(noise);
      *out++ = sample + side;
      *aux++ = sample - side;
    } else {
      *out++ = sample;
      *aux++ = SoftClip(noise);
    }
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    ++frequency_sample;
#endif
  }

  pulse0_state_ = pulse0.state;
  pulse0_counter_ = pulse0.counter;
  pulse0_level_ = pulse0.level;
  pulse1_state_ = pulse1.state;
  pulse1_counter_ = pulse1.counter;
  pulse1_level_ = pulse1.level;
  pulse2_state_ = pulse2.state;
  pulse2_counter_ = pulse2.counter;
  pulse2_level_ = pulse2.level;
  pulse3_state_ = pulse3.state;
  pulse3_counter_ = pulse3.counter;
  pulse3_level_ = pulse3.level;
  pulse3_decay_ = pulse3_decay;
  tone0_resonance_domain_ = tone0_resonance_domain;
  tone1_resonance_domain_ = tone1_resonance_domain;

  svf0_lp_ = svf0_lp;
  svf0_bp_ = svf0_bp;
  svf1_lp_ = svf1_lp;
  svf1_bp_ = svf1_bp;
  svf2_lp_ = svf2_lp;
  svf2_bp_ = svf2_bp;
}

}  // namespace plaits
