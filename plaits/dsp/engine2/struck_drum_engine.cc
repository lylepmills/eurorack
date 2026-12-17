// Copyright 2012 Emilie Gillet.
// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Braids' DRUM: six fixed partials, two of them ring-modulated by filtered
// noise, struck once per trigger.

#include "plaits/dsp/engine2/struck_drum_engine.h"

#include <algorithm>
#include <cmath>

#include "plaits/build_config.h"
#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/units.h"
#include "stmlib/utils/random.h"

#include "plaits/dsp/oscillator/sine_oscillator.h"

namespace plaits {

using namespace std;
using namespace stmlib;

namespace {

// log2(x) for x > 0, to about 1e-4: the float's exponent plus a quartic in
// its mantissa (the same approximation struck_bell_engine.cc uses). With
// stmlib's Exp2Safe it gives the fractional powers below without libm's
// powf/logf, which the firmware does not link.
inline float Log2Approx(float x) {
  union {
    float f;
    uint32_t i;
  } u;
  u.f = x;
  const float exponent = static_cast<float>(
      static_cast<int32_t>((u.i >> 23) & 0xff) - 127);
  u.i = (u.i & 0x007fffffu) | 0x3f800000u;
  const float m = u.f - 1.0f;
  return exponent + ((((-0.08001883f * m + 0.31549743f) * m - 0.67296550f) *
      m + 1.43731336f) * m + 0.00009916f);
}

// ratio^power through Log2Approx and stmlib's Exp2Safe, kept out of line so
// the six-partial loop does not carry six inlined copies.
__attribute__((noinline)) float DecayPower(float ratio, float power) {
  return Exp2Safe(power * Log2Approx(ratio));
}

// Braids' wav_sine is not a unit-amplitude, zero-mean -cos(2*pi*phase) --
// fitted programmatically against braids/resources.cc's 256-entry table,
// wav_sine[i] = 32638 * -cos(2*pi*i/256) + 127 (max residual 1 LSB, e.g.
// entry 0 = 32638*-1+127 = -32511 against the table's -32512). Two
// deviations from unity: the table runs -0.0343 dB quiet (32638/32768 =
// 0.99609, not 1.0) and carries a +127/32768 = +0.00388 DC pedestal on
// every sample. Both are reproduced here, in addition to the quarter-cycle
// offset fold_engine.cc's BraidsSine() helper already carried (also used by
// struck_bell_engine.cc, which is unit-amplitude/zero-mean and so does not
// need this pedestal -- see that engine's own header for why).
const float kBraidsSinePhaseOffset = 0.75f;
const float kBraidsSineAmplitude = 32638.0f / 32768.0f;
const float kBraidsSineDcOffset = 127.0f / 32768.0f;

inline float BraidsSine(float phase) {
  phase += kBraidsSinePhaseOffset;
  if (phase >= 1.0f) {
    phase -= 1.0f;
  }
  // phase is explicitly wrapped above, so avoid Sine()'s redundant wrap in
  // each per-sample partial read.
  return SineNoWrap(phase) * kBraidsSineAmplitude + kBraidsSineDcOffset;
}

// digital_oscillator.cc:1029, Interpolate824(lut_svf_cutoff, cutoff << 16):
// the top 8 bits of `cutoff` (0..32767) index the table, the low 8 carry the
// interpolation fraction. Braids' `cutoff` is an INTEGER and Interpolate824
// returns a truncated uint16, so both are reproduced here: the returned
// coefficient is Braids' own raw Q15 integer, NOT a continuous float. See
// the header's TABLE VERIFICATION and NOISE-CHAIN TRUNCATION notes.
inline int32_t SvfCutoffCoefficient(float cutoff) {
  CONSTRAIN(cutoff, 0.0f, 32767.0f);
  const int cutoff_integer = static_cast<int>(cutoff);
  const int integral = cutoff_integer >> 8;
  const int fraction = cutoff_integer & 0xff;
  const int32_t a = kStruckDrumSvfCutoffTable[integral];
  const int32_t b = kStruckDrumSvfCutoffTable[integral + 1];
  // `a + ((b - a) * (fraction << 8) >> 16)`, i.e. a truncating interpolation.
  return a + ((b - a) * fraction >> 8);
}

// digital_oscillator.cc:1050-1052, one stage of the noise lowpass:
// `state += (input - state) * f >> 15`. The arithmetic right shift FLOORS,
// including for negative products, so the increment is biased down by half a
// unit on average and each stage settles at a NEGATIVE offset of roughly
// 16384/f raw units rather than at zero -- see the header's NOISE-CHAIN
// TRUNCATION note. Keeping state, input, coefficient and product in Braids'
// raw integer domain is exact and avoids software-emulated double arithmetic
// in the per-sample loop on Cortex-M4.
inline int32_t NoisePoleStep(
    int32_t state,
    int32_t input,
    int32_t coefficient) {
  return state + ((input - state) * coefficient >> 15);
}

}  // namespace

void StruckDrumEngine::Init(BufferAllocator* allocator) {
  (void) allocator;
  Reset();
}

void StruckDrumEngine::Reset() {
  for (size_t i = 0; i < kNumStruckDrumPartials; ++i) {
    amplitude_[i] = 0.0f;
    phase_[i] = 0.0f;
  }
  lp0_[0] = lp0_[1] = 0.0f;
  lp1_[0] = lp1_[1] = 0.0f;
  lp2_[0] = lp2_[1] = 0.0f;
  ever_struck_ = false;
}

void StruckDrumEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  // The decay in this engine IS the note's whole loudness envelope,
  // generated internally, exactly as in Braids -- see the header's
  // alreadyEnveloped note.
  *already_enveloped = true;

  const bool stereo = PLAITS_STEREO_STRUCK_DRUM && parameters.stereo;

  const bool unpatched = (parameters.trigger & TRIGGER_UNPATCHED) != 0;
  const bool rising_edge = (parameters.trigger & TRIGGER_RISING_EDGE) != 0;
  // TRIGGER_UNPATCHED has no Braids equivalent; this follows the sibling
  // stock engines' "unpatched = sustain" convention -- see the header note.
  const bool self_strike = unpatched && !ever_struck_;
  const bool strike = rising_edge || self_strike;

  if (strike) {
    // digital_oscillator.cc:995, a re-strike only resets phase if the
    // loudest, longest-ringing partial has already substantially died out
    // -- NOT unconditionally, unlike bell. See PARAMETER MAPPING, Strike.
    const bool reset_phase = amplitude_[0] < kStruckDrumResetPhaseThreshold;
    for (size_t i = 0; i < kNumStruckDrumPartials; ++i) {
      // Braids' RAW (un-normalised) scale -- see THE AMPLITUDE STATE IS
      // ALSO INTEGER-TRUNCATED in the header.
      amplitude_[i] = static_cast<float>(kDrumPartialAmplitude[i]);
      if (reset_phase) {
        phase_[i] = kStruckDrumStrikePhase;
      }
    }
    ever_struck_ = true;
  } else if (!unpatched) {
    // digital_oscillator.cc:994-1015: a strike sets the target amplitude
    // and is mutually exclusive with the decay update below
    // (`if (strike_) {...} else { if (parameter_[0] < 32000) {...} }`) -- a
    // strike call does NOT also decay the amplitude it just set.
    // `unpatched` suppresses decay the same way Braids' own drone threshold
    // does (TRIGGER_UNPATCHED sustain, above), so it gates this whole
    // branch rather than only the inner test.
    //
    // TIMBRE: the decay balance, applied once per call at Braids' own block
    // rate rather than per sample -- see PARAMETER MAPPING and RATE in the
    // header.
    float timbre_clamped = parameters.timbre;
    CONSTRAIN(timbre_clamped, 0.0f, 1.0f);
    const float timbre16 = FloorNonNegative(timbre_clamped * 32767.0f);
    if (timbre16 < kStruckDrumDroneThreshold) {
      // digital_oscillator.cc:1008-1009, reproduced with Braids' exact
      // integer truncation (both operands are always >= 0, so
      // floor(x / 2^n) is bit-identical to the arithmetic right shift
      // Braids performs).
      const float balance_raw =
          FloorNonNegative((32767.0f - timbre16) / 256.0f);
      const float balance =
          FloorNonNegative((balance_raw * balance_raw) / 128.0f);

      // TWIST's Decay spread -- see THE FOURTH MACRO in the header: a power
      // on each partial's decay deficit, as struck_bell_engine.cc does.
      const float spread_power = ApplyTwist(
          kStruckDrumStockDecayPower, kStruckDrumMinDecayPower,
          kStruckDrumMaxDecayPower, parameters.twist);

      float block_decay[kNumStruckDrumPartials];
      float min_deficit = 1.0f;
      for (size_t i = 0; i < kNumStruckDrumPartials; ++i) {
        const float decay_long = kDrumPartialDecayLong[i];
        const float decay_short = kDrumPartialDecayShort[i];
        // digital_oscillator.cc:1010.
        const float decay16 = decay_long -
            FloorNonNegative(((decay_long - decay_short) * balance) /
                             128.0f);
        block_decay[i] = decay16 / 65536.0f;
        min_deficit = min(min_deficit, 1.0f - block_decay[i]);
      }
      if (min_deficit < 1.0f / 65536.0f) {
        min_deficit = 1.0f / 65536.0f;
      }

      // One Braids call is always 250 us of wall-clock time
      // (kStruckDrumBlockSamples in the header). A larger caller block takes
      // the corresponding number of whole integer-truncating decay steps;
      // collapsing them into powf() would change the intermediate floors and
      // pull in a libm routine the production firmware cannot link.
      const size_t block_samples =
          static_cast<size_t>(kStruckDrumBlockSamples);
      size_t steps = (size + block_samples / 2) / block_samples;
      if (steps < 1) {
        steps = 1;
      }

      // At the stock power of exactly 1.0f the multiplier is left untouched,
      // so every stock render is Braids' own decay bit for bit. Otherwise
      // each partial's deficit is scaled relative to the longest-lived
      // partial's, which stays fixed: no partial ever outlasts it.
      for (size_t i = 0; i < kNumStruckDrumPartials; ++i) {
        float adjusted = block_decay[i];
        if (spread_power != kStruckDrumStockDecayPower) {
          const float ratio = (1.0f - block_decay[i]) / min_deficit;
          float deficit = min_deficit * DecayPower(ratio, spread_power);
          CONSTRAIN(deficit, 0.0f, 1.0f);
          adjusted = 1.0f - deficit;
        }
        for (size_t n = 0; n < steps; ++n) {
          // digital_oscillator.cc:1011-1012, `amp[i] * decay >> 16`
          // truncates the STATE, not just the coefficient -- see THE
          // AMPLITUDE STATE IS ALSO INTEGER-TRUNCATED in the header. The
          // +5e-4f nudge guards against a float product landing a hair
          // under the true integer (e.g. 270.99997 instead of 271.0) and
          // flooring one unit low; it is three orders of magnitude below
          // the 1.0-unit boundary this floor actually needs to resolve.
          amplitude_[i] =
              FloorNonNegative(amplitude_[i] * adjusted + 5e-4f);
        }
      }
    }
  }

  // COLOR: noise cutoff, harmonics gain and the noise-mode crossfade, all
  // three driven from the SAME parameter_[1] Braids couples together -- see
  // PARAMETER MAPPING and MIX WEIGHTS in the header.
  float harmonics_clamped = parameters.harmonics;
  CONSTRAIN(harmonics_clamped, 0.0f, 1.0f);
  const float color16 = FloorNonNegative(harmonics_clamped * 32767.0f);

  // digital_oscillator.cc:1023, `(pitch_ - 12*128) + (parameter_[1] >> 2)`.
  // R6's correction is added by hand here because this path is a Braids
  // pitch-space table lookup, not `NoteToFrequency` (which the oscillator
  // partials below use instead, picking the correction up for free).
  const float pitch128 =
      (parameters.note + kStruckDrumPitchCorrection) * 128.0f;
  const float color_shifted = FloorNonNegative(color16 / 4.0f);  // >> 2
  const float cutoff = pitch128 - 12.0f * 128.0f + color_shifted;
  const int32_t noise_coefficient = SvfCutoffCoefficient(cutoff);

  // digital_oscillator.cc:1033.
  const float harmonics_gain = (color16 < kStruckDrumHarmonicsGainThreshold
      ? (color16 + kStruckDrumHarmonicsGainFloor)
      : 16384.0f) / 16384.0f;

  // Braids' harmonics gain stops rising 39% up the knob. From there the extra
  // helping of the fundamental gives way, so the drum keeps getting brighter.
#ifdef PLAITS_LAB_BRAIDS_REFERENCE
  const float tilt = 0.0f;
#else
  const float tilt = max(0.0f, (color16 - kStruckDrumHarmonicsGainThreshold) /
      (32767.0f - kStruckDrumHarmonicsGainThreshold));
#endif  // PLAITS_LAB_BRAIDS_REFERENCE

  // digital_oscillator.cc:1034-1035. Computed in int32, as Braids does: the
  // intermediate product (up to ~2.1e8) exceeds float's exact-integer range,
  // and this feeds a truncation -- see the header's TABLE VERIFICATION note
  // on why that level of care matters for a truncating computation even when
  // (as here) the quantity being truncated is a smooth timbral control, not a
  // table index. Both operands are whole numbers and the product is never
  // negative, so `>> 14` is the floor. (Double would be exact too, but on the
  // Cortex-M4 it links 2.7 KB of soft-float and libm floor.)
  const int32_t noise_mode_excess = max(
      static_cast<int32_t>(color16) - 16384, static_cast<int32_t>(0));
  const float noise_mode_gain = static_cast<float>(
      (noise_mode_excess *
       static_cast<int32_t>(kStruckDrumNoiseModeGainScale)) >> 14);
  const float noise_mode_gain_norm = noise_mode_gain / 16384.0f;

  // Per-channel mix weights (see the header's MIX WEIGHTS and OUT/AUX
  // stereo notes). [0] = mono/left, [1] = right (stereo only).
  float mix1[2] = { 0.0f, 0.0f };
  float mix2[2] = { 0.0f, 0.0f };
  {
    float gain_norm = noise_mode_gain_norm -
        (stereo ? kStruckDrumStereoBlend : 0.0f);
    CONSTRAIN(gain_norm, 0.0f, 1.0f);
    mix1[0] = kStruckDrumNoiseModeMixConstant / 16384.0f - gain_norm;
    mix2[0] = gain_norm;
  }
  if (stereo) {
    float gain_norm = noise_mode_gain_norm + kStruckDrumStereoBlend;
    CONSTRAIN(gain_norm, 0.0f, 1.0f);
    mix1[1] = kStruckDrumNoiseModeMixConstant / 16384.0f - gain_norm;
    mix2[1] = gain_norm;
  }

  // MORPH: Spread, scaling all six fixed partial ratios together -- see THE
  // FOURTH MACRO in the header.
  //
  // Linear, the module's own voicing at noon holds its widest partial (24
  // semitones) to +/-5 cents only within +/-0.10% of the knob's travel, and a
  // 2% error measured 1.94x the engine's own strike-to-strike variation. The
  // cubic keeps both ends -- every partial collapsed to the root at 0, double
  // spread at 1 -- and widens that window to +/-6.4%.
  const float morph_u = 2.0f * parameters.morph - 1.0f;
  const float spread_scale = morph_cubic_
      ? 1.0f + morph_u * morph_u * morph_u
      : parameters.morph * 2.0f;
  float increment[kNumStruckDrumPartials];
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
  float increment_ratio[kNumStruckDrumPartials];
  const float root_frequency = max(
      1e-7f, NoteToFrequency(parameters.note));
#endif
  for (size_t i = 0; i < kNumStruckDrumPartials; ++i) {
    const float ratio_semitones =
        (kDrumPartials[i] / 128.0f) * spread_scale;
    increment[i] = NoteToFrequency(parameters.note + ratio_semitones);
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    increment_ratio[i] = increment[i] / root_frequency;
#endif
  }

  const int num_channels = stereo ? 2 : 1;

  for (size_t s = 0; s < size; ++s) {
    // The noise-lowpass chain: independent per channel in stereo (R14, see
    // particle_burst_engine.h), shared (channel 0 only) in mono.
    for (int channel = 0; channel < num_channels; ++channel) {
      // Braids' raw integer scale throughout (digital_oscillator.cc:1043-1052),
      // truncated every stage exactly as its `>> 15` does.
      int32_t noise = Random::GetSample();
      CONSTRAIN(noise, -16384, 16384);
      lp0_[channel] = NoisePoleStep(lp0_[channel], noise, noise_coefficient);
      lp1_[channel] = NoisePoleStep(lp1_[channel], lp0_[channel],
                                    noise_coefficient);
      lp2_[channel] = NoisePoleStep(lp2_[channel], lp1_[channel],
                                    noise_coefficient);
    }

    // The six tonal partials -- shared between channels, only the noise
    // chain above differs L/R.
    float partial[kNumStruckDrumPartials];
    float harmonics_sum = 0.0f;
    for (size_t i = 0; i < kNumStruckDrumPartials; ++i) {
      float sample_increment = increment[i];
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
      if (parameters.frequency_offset) {
        const float instantaneous_root = max(
            PLAITS_BUILD_EXTENDED_TZFM ? -0.49f : 1e-7f,
            root_frequency + parameters.frequency_offset[s]);
        sample_increment = PLAITS_BUILD_EXTENDED_TZFM
            ? TzfmLimit(instantaneous_root * increment_ratio[i], 0.49f)
            : instantaneous_root * increment_ratio[i];
      }
#endif
      phase_[i] += sample_increment;
      if (PLAITS_BUILD_EXTENDED_TZFM && phase_[i] < 0.0f) phase_[i] += 1.0f;
      if (phase_[i] >= 1.0f) {
        phase_[i] -= 1.0f;
      }
      // /65536.0f: amplitude_ is carried in Braids' raw integer-truncated
      // scale (see THE AMPLITUDE STATE IS ALSO INTEGER-TRUNCATED, header).
      partial[i] = BraidsSine(phase_[i]) * (amplitude_[i] / 65536.0f);
      harmonics_sum += partial[i];
    }

    // digital_oscillator.cc:1065-1070: partials[0] direct, the two
    // noise-ring-modulated partials crossfaded by COLOR, the six-partial
    // sum at harmonics_gain.
    // lp2_ is Braids' raw integer scale, so /32768 at the point of use --
    // `partials[1] * lp_state_2 >> 8` is 128x the normalised product, and
    // `>> 9` is 64x.
    const float lp2_left = lp2_[0] / 32768.0f;
    const float noise_mode_1 = partial[1] * lp2_left * 128.0f;
    const float noise_mode_2 = partial[3] * lp2_left * 64.0f;
    const float noise_term_l = noise_mode_1 * mix1[0] + noise_mode_2 * mix2[0];

    const float body = partial[0] * (1.0f - tilt) +
        harmonics_sum * harmonics_gain +
        (partial[3] + partial[4] + partial[5]) * 1.5f * tilt;
    float out_sample = body + noise_term_l;
    // digital_oscillator.cc:1071, Braids' CLIP to +-32767 -- CONSTRAIN to
    // +-1.0f is the same bound to within 1/32768 (SPEC R2: a hard clip, not
    // a soft one, matches what Braids actually does here).
    CONSTRAIN(out_sample, -1.0f, 1.0f);
    *out++ = out_sample;

    if (stereo) {
      const float lp2_right = lp2_[1] / 32768.0f;
      const float noise_mode_1_r = partial[1] * lp2_right * 128.0f;
      const float noise_mode_2_r = partial[3] * lp2_right * 64.0f;
      const float noise_term_r =
          noise_mode_1_r * mix1[1] + noise_mode_2_r * mix2[1];
      float aux_sample = body + noise_term_r;
      CONSTRAIN(aux_sample, -1.0f, 1.0f);
      *aux++ = aux_sample;
    } else {
      // Mono AUX: the noise-ring-modulated component alone -- see the
      // header's OUT/AUX note.
      float aux_sample = noise_term_l;
      CONSTRAIN(aux_sample, -1.0f, 1.0f);
      *aux++ = aux_sample;
    }
  }
}

}  // namespace plaits
