// Copyright 2012 Emilie Gillet.
// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Braids' MORPH: a triangle-saw-square-pulse morph into a pitch-tracking
// low-pass and a tanh(8x) fuzz.

#include "plaits/dsp/engine2/morph_engine.h"

#include "plaits/build_config.h"

#include <algorithm>

#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/parameter_interpolator.h"
#include "stmlib/dsp/polyblep.h"
#include "stmlib/dsp/units.h"

#include "plaits/dsp/oscillator/sine_oscillator.h"

namespace plaits {

using namespace std;
using namespace stmlib;

namespace {

// Braids' ws_violent_overdrive, verbatim from braids/resources.cc.
//
// It reproduces EXACTLY -- 0 LSB of deviation across all 257 entries --
// from the closed form in braids/resources/waveshapers.py:
//
//   violent_overdrive = scale(tanh(8x))        (:38, appended at :63)
//
// with `scale` removing the mean, normalising by the peak and mapping onto
// -32766..32766. Checked rather than asserted. The data is embedded because
// the shaper is read once per 96 kHz sub-sample and a tanh there is not
// affordable; the table also carries the curve's saturation faithfully --
// 86 of the 257 entries sit within 1 LSB of full scale, every one of them at
// |x| >= 0.671875, so past that point this is a hard clip, not a soft one.

const int16_t kViolentOverdrive[257] = {
  -32766, -32766, -32766, -32766, -32766, -32766, -32766, -32766,
  -32766, -32766, -32766, -32766, -32766, -32766, -32766, -32766,
  -32766, -32766, -32766, -32766, -32766, -32766, -32766, -32766,
  -32766, -32766, -32766, -32766, -32766, -32766, -32766, -32766,
  -32766, -32766, -32765, -32765, -32765, -32765, -32765, -32765,
  -32765, -32765, -32765, -32764, -32764, -32764, -32764, -32763,
  -32763, -32763, -32762, -32762, -32761, -32760, -32760, -32759,
  -32758, -32757, -32756, -32754, -32753, -32751, -32749, -32747,
  -32744, -32741, -32738, -32734, -32730, -32725, -32720, -32713,
  -32706, -32698, -32689, -32679, -32668, -32655, -32640, -32623,
  -32604, -32582, -32558, -32531, -32499, -32464, -32424, -32379,
  -32327, -32269, -32204, -32130, -32046, -31951, -31844, -31724,
  -31587, -31434, -31260, -31065, -30845, -30598, -30320, -30008,
  -29658, -29266, -28828, -28340, -27795, -27189, -26518, -25774,
  -24954, -24053, -23064, -21985, -20811, -19541, -18172, -16705,
  -15142, -13486, -11742,  -9919,  -8025,  -6073,  -4075,  -2045,
       0,   2045,   4075,   6073,   8025,   9919,  11742,  13486,
   15142,  16705,  18172,  19541,  20811,  21985,  23064,  24053,
   24954,  25774,  26518,  27189,  27795,  28340,  28828,  29266,
   29658,  30008,  30320,  30598,  30845,  31065,  31260,  31434,
   31587,  31724,  31844,  31951,  32046,  32130,  32204,  32269,
   32327,  32379,  32424,  32464,  32499,  32531,  32558,  32582,
   32604,  32623,  32640,  32655,  32668,  32679,  32689,  32698,
   32706,  32713,  32720,  32725,  32730,  32734,  32738,  32741,
   32744,  32747,  32749,  32751,  32753,  32754,  32756,  32757,
   32758,  32759,  32760,  32760,  32761,  32762,  32762,  32763,
   32763,  32763,  32764,  32764,  32764,  32764,  32765,  32765,
   32765,  32765,  32765,  32765,  32765,  32765,  32765,  32766,
   32766,  32766,  32766,  32766,  32766,  32766,  32766,  32766,
   32766,  32766,  32766,  32766,  32766,  32766,  32766,  32766,
   32766,  32766,  32766,  32766,  32766,  32766,  32766,  32766,
   32766,  32766,  32766,  32766,  32766,  32766,  32766,  32766,
   32766,
};

// Braids reads the shaper with Interpolate88(table, lp_state + 32768): the
// int16 sample becomes a uint16 index, its top 8 bits select the entry and its
// low 8 interpolate toward the next. `x` here is that same input, normalised.
inline float ReadShaper(float x) {
  // Saturate in the integer domain, as Interpolate88's int16 argument already
  // does -- one SSAT rather than a pair of float compares that stall the core.
  // Same change as fold_engine.cc's ReadShaper, for the same reason.
  // The interpolation is exact in integers (and was in floats: the result
  // fits 24 bits), and costs one conversion to float instead of three.
  const int32_t u = Clip16(static_cast<int32_t>(x * 32768.0f)) + 32768;
  const int32_t a = kViolentOverdrive[u >> 8];
  const int32_t b = kViolentOverdrive[(u >> 8) + 1];
  return static_cast<float>((a << 8) + (b - a) * (u & 0xff)) *
      (1.0f / 8388608.0f);
}

// Braids' triangle: a phase ramp folded about its midpoint, full scale, -1 at
// phase 0 and +1 at phase 0.5. Verified against the integer original --
// (phase_16 << 1) ^ (sign ? 0xffff : 0) then += 32768, read as int16
// (analog_oscillator.cc:442-444) -- at every sixteenth of a cycle.
inline float Triangle(float phase) {
  const float t = phase < 0.5f ? phase : 1.0f - phase;
  return 4.0f * t - 1.0f;
}

// lut_svf_cutoff's generator: f = cutoff / sample_rate, clamped at 1/8, then
// 2 * sin(pi * f). `cutoff_note` is the MIDI note the table indexes by, and
// NoteToFrequency returns cycles per OUTPUT sample, so halving it gives
// cycles per 96 kHz sub-sample -- which is exactly Braids' cutoff / 96000.
inline float CutoffCoefficient(float cutoff_note) {
  float f = NoteToFrequency(cutoff_note) * 0.5f;
  if (f > kMorphCutoffLimit) {
    f = kMorphCutoffLimit;
  }
  // Sine(p) is sin(2*pi*p), so sin(pi*f) is Sine(f * 0.5).
  return 2.0f * Sine(f * 0.5f);
}

// One channel's filter and fuzz over a block of 2x sub-samples. A pass of its
// own, called once per channel: interleaved with the oscillator and both
// decimators, the states and coefficients did not fit the FPU's registers and
// were reloaded every sub-sample. `source` may be `destination`.
__attribute__((noinline)) void RenderFuzz(
    const float* source,
    float* destination,
    float lp_a,
    float* lp_state,
    float* fuzz,
    float target_fuzz,
    float step,
    size_t size) {
  ParameterInterpolator fuzz_modulation(fuzz, target_fuzz, step);
  float lp = *lp_state;
  while (size--) {
    const float amount = fuzz_modulation.Next();
    for (int j = 0; j < kMorphOversampling; ++j) {
      const float sample = *source++;
      // :117-118 -- the one-pole, with Braids' own clip on the state. The
      // coefficient is the 96 kHz one and the loop runs at 96 kHz.
      lp += (sample - lp) * lp_a;
      CONSTRAIN(lp, -1.0f, 1.0f);
      // :121-122 -- the shaper reads the filter state, and the result is
      // crossfaded against the DRY pre-filter sample, not against the filtered
      // one. (TWIST's sub-octave is already in `sample`.)
      const float fuzzed = ReadShaper(lp);
      *destination++ = sample + (fuzzed - sample) * amount;
    }
  }
  *lp_state = lp;
}

// One channel's 31-tap halfband and DC blocker. `history` holds the last
// kMorphHistorySize sub-samples of the previous block, then this block's. The
// newest sub-sample of a frame is p[-1] and the centre tap fifteen further
// back, p[-16] -- an EVEN sub-sample, which is what keeps the decimation phase
// right. Every even tap of a halfband is zero, so only the odd offsets and the
// centre are summed.
__attribute__((noinline)) void Decimate(
    float* history,
    float* dc_input,
    float* out,
    size_t size) {
  const float* p = history + kMorphHistorySize;
  float dc = *dc_input;
  for (size_t i = 0; i < size; ++i) {
    p += kMorphOversampling;
    const float raw = kMorphHalfbandCentre * p[-16]
        + kMorphHalfband1 * (p[-15] + p[-17])
        + kMorphHalfband3 * (p[-13] + p[-19])
        + kMorphHalfband5 * (p[-11] + p[-21])
        + kMorphHalfband7 * (p[-9] + p[-23])
        + kMorphHalfband9 * (p[-7] + p[-25])
        + kMorphHalfband11 * (p[-5] + p[-27])
        + kMorphHalfband13 * (p[-3] + p[-29])
        + kMorphHalfband15 * (p[-1] + p[-31]);
    // Braids has no DC blocker, and at the top of TIMBRE its pulse carries up
    // to +0.98 of DC into whatever follows. R1 then applies: an engine with a
    // blocker cannot pin its post-blocker peak, so this one registers negative
    // gains and takes the limiter path.
    ONE_POLE(dc, raw, 0.001f);
    out[i] = raw - dc;
  }
  *dc_input = dc;
  p -= kMorphHistorySize;
  for (int i = 0; i < kMorphHistorySize; ++i) {
    history[i] = p[i];
  }
}

}  // namespace

void MorphEngine::Init(BufferAllocator* allocator) {
  (void) allocator;
  Reset();
}

void MorphEngine::Reset() {
  phase_ = 0.0f;
  sub_high_ = false;
  frequency_ = 0.01f;
  saw_ = 0.0f;
  square_ = 0.0f;
  pw_ = 0.5f;
  fuzz_ = 0.0f;
  fuzz_aux_ = 0.0f;
  high_ = false;
  previous_pw_ = 0.5f;
  next_sample_ = 0.0f;
  lp_state_ = 0.0f;
  lp_state_aux_ = 0.0f;
  dc_input_ = 0.0f;
  dc_input_aux_ = 0.0f;
  hp_state_ = 0.0f;
  fill(&history_[0], &history_[kMorphHistorySize], 0.0f);
  fill(&history_aux_[0], &history_aux_[kMorphHistorySize], 0.0f);
}

void MorphEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  *already_enveloped = false;

  if (parameters.trigger & TRIGGER_RISING_EDGE) {
    // Braids does NOT reset phase here: MacroOscillator::Strike
    // (macro_oscillator.h:80-82) only raises the DIGITAL oscillator's strike_
    // flag, which no part of the MORPH path reads. This reset is the house
    // convention csaw and fold already follow, and it is listed as a deviation
    // in the header. All three shapes share one accumulator (see the header).
    phase_ = 0.0f;
    high_ = false;
    sub_high_ = false;
    next_sample_ = 0.0f;
  }

  const bool stereo = PLAITS_STEREO_MORPH && parameters.stereo;

  float note = parameters.note;
  if (note > kMorphMaxNote) {
    note = kMorphMaxNote;
  }
  const float frequency = NoteToFrequency(note) * (1.0f / kMorphOversampling);

  // TIMBRE, macro_oscillator.cc:74-92. The branch is on the raw 15-bit
  // parameter because the boundaries are integers there.
  const float p0 = parameters.timbre * 32767.0f;
  float target_saw;
  float target_square;
  float target_pw;
  if (p0 <= kMorphRegion1End) {
    // :77-79 -- triangle against saw.
    target_saw = p0 * kMorphBalanceSlope;
    target_square = 0.0f;
    target_pw = 0.5f;
  } else if (p0 <= kMorphRegion2End) {
    // :83-85 -- saw against a 50% square, running backwards.
    target_saw = 1.0f - (p0 - kMorphRegion2Start) * kMorphBalanceSlope;
    target_square = 1.0f - target_saw;
    target_pw = 0.5f;
  } else {
    // :87-91 -- the square alone, narrowing. The sine the model asks for on
    // this branch is multiplied by a zero balance and never heard.
    float square_parameter = (p0 - kMorphRegion3Start) * kMorphSquareSlope;
    if (square_parameter > kMorphSquareMax) {
      square_parameter = kMorphSquareMax;
    }
    target_saw = 0.0f;
    target_square = 1.0f;
    target_pw = (32768.0f - square_parameter) * (1.0f / 65536.0f);
  }
  // A floor only so the pulse can never reach zero width. Chaining the two
  // edge branches above already handles a sub-sample pulse, so half a
  // sub-sample is enough and it does not bite until about MIDI 97 -- where
  // Braids' own 1.2% pulse is under a sample wide and aliasing on both sides.
  float pw_floor = 0.5f * frequency;
  if (pw_floor > 0.25f) {
    pw_floor = 0.25f;
  }
  if (target_pw < pw_floor) {
    target_pw = pw_floor;
  }

  // COLOR, :99 and :107. Both jobs come off the same knob; MORPH then offsets
  // the cutoff away from where that coupling put it, which is the axis the
  // module has no control for.
  const float tone_offset = (parameters.morph - 0.5f) * 2.0f *
      kMorphMaxToneOffset;

  // :107-113 -- the fuzz mix, rolled off above MIDI 80.
  float fuzz_position = parameters.harmonics;
  float fuzz_position_aux = fuzz_position;
  // In stereo the two channels sit either side of the Fuzz knob. The knob is
  // squeezed into [d, 1-d] first so neither side can clamp -- a clamp would
  // make them identical at the ends of the knob and collapse the image there.
  if (stereo) {
    const float centre = kMorphStereoFuzz +
        fuzz_position * (1.0f - 2.0f * kMorphStereoFuzz);
    fuzz_position = centre - kMorphStereoFuzz;
    fuzz_position_aux = centre + kMorphStereoFuzz;
  }

  float target_fuzz = fuzz_position;
  float target_fuzz_aux = fuzz_position_aux;
  if (note > kMorphFuzzGuardNote) {
    const float roll_off = (note - kMorphFuzzGuardNote) * kMorphFuzzRollOff;
    target_fuzz -= roll_off;
    target_fuzz_aux -= roll_off;
  }
  CONSTRAIN(target_fuzz, 0.0f, 1.0f);
  CONSTRAIN(target_fuzz_aux, 0.0f, 1.0f);

  // The cutoff travels with the fuzz exactly as Braids welds them, so in
  // stereo the cleaner side is also the brighter one.
  float cutoff_note = note + kMorphCutoffCeiling -
      fuzz_position * kMorphCutoffSpan + tone_offset;
  float cutoff_note_aux = note + kMorphCutoffCeiling -
      fuzz_position_aux * kMorphCutoffSpan + tone_offset;
  CONSTRAIN(cutoff_note, 0.0f, kMorphCutoffMax);
  CONSTRAIN(cutoff_note_aux, 0.0f, kMorphCutoffMax);
  const float lp_a = CutoffCoefficient(cutoff_note);
  const float lp_a_aux = stereo ? CutoffCoefficient(cutoff_note_aux) : 0.0f;

  // Above noon the filter is usually open already, so MORPH also thins the
  // tone: a high-pass climbs from four octaves under the note to an octave and
  // a half over.
  const float thin = max(0.0f, 2.0f * parameters.morph - 1.0f);
  float hp_g = thin > 0.0f
      ? 6.2832f * frequency * SemitonesToRatio(66.0f * thin - 48.0f) : 0.0f;
  CONSTRAIN(hp_g, 0.0f, 0.6f);
  const float hp_amount = min(1.0f, 8.0f * thin);

  // TWIST: the sub-octave square's level (see kMorphSubLevel).
  const float sub_level = parameters.twist * kMorphSubLevel;
  const float sub_norm = 1.0f / (1.0f + kMorphSubTrim * parameters.twist);

  // One shared 1 / size: initialised with a size, each interpolator
  // divides by it (14 cycles on the M4). The reciprocal differs from the
  // division by at most an ulp.
  const float step = 1.0f / static_cast<float>(size);
  ParameterInterpolator fm(&frequency_, frequency, step);
  ParameterInterpolator saw_modulation(&saw_, target_saw, step);
  ParameterInterpolator square_modulation(&square_, target_square, step);
  ParameterInterpolator pwm(&pw_, target_pw, step);

  float next_sample = next_sample_;
  // The oscillator's states run in locals, written back after the block: as
  // members, every store into the sub-sample buffer could alias them, so each
  // was reloaded after every write.
  float phase = phase_;
  bool high = high_;
  bool sub_high = sub_high_;
  float previous_pw = previous_pw_;

  // The band-limited oscillator goes to AUX's sub-sample buffer. In mono that
  // IS AUX: the analog waveform the model is built on, with neither the filter
  // nor the fuzz on it.
  float* const oscillator = history_aux_ + kMorphHistorySize;
  float* destination = oscillator;

  for (size_t i = 0; i < size; ++i) {
    float f = fm.Next();
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    if (parameters.frequency_offset) {
      f += parameters.frequency_offset[i] /
          static_cast<float>(kMorphOversampling);
      CONSTRAIN(
          f, PLAITS_BUILD_EXTENDED_TZFM ? -0.25f / static_cast<float>(kMorphOversampling) : 0.0f,
          0.25f / static_cast<float>(kMorphOversampling));
    }
#endif
    const float w_saw = saw_modulation.Next();
    const float w_square = square_modulation.Next();
    const float w_triangle = 1.0f - w_saw - w_square;
    const float pw = pwm.Next();

    for (int j = 0; j < kMorphOversampling; ++j) {
      float this_sample = next_sample;
      next_sample = 0.0f;

#if PLAITS_BUILD_EXTENDED_TZFM
    if (parameters.frequency_offset) {
      const float start = phase, end = start + f;
      TzfmEdge(start, end, previous_pw, pw, 2.0f * w_square, 0.0f, &this_sample, &next_sample);
      TzfmEdge(start, end, 0.0f, 0.0f, -2.0f * (w_saw + w_square), 0.0f, &this_sample, &next_sample);
      if (end >= 1.0f || end < 0.0f) {
        // The sub flips on every wrap, forwards or backwards; TzfmEdge
        // negates the jump on a reverse crossing, so pre-negate it there.
        const float toggle = (sub_high ? -2.0f : 2.0f) * sub_level;
        TzfmEdge(start, end, 0.0f, 0.0f, end >= 1.0f ? toggle : -toggle, 0.0f,
            &this_sample, &next_sample);
        sub_high = !sub_high;
      }
      phase = TzfmWrap(end); high = phase >= pw;
    } else
#endif
    {
      phase += f;

      if (!high && phase >= pw) {
        // The square's rising edge. Only the square has one here.
        float t = (phase - pw) / (previous_pw - pw + f);
        CONSTRAIN(t, 0.0f, 1.0f);
        const float step = 2.0f * w_square;
        this_sample += step * ThisBlepSample(t);
        next_sample += step * NextBlepSample(t);
        high = true;
      }
      // NOT an `else`: at the top of TIMBRE the pulse is 1.2% of a cycle, so
      // above roughly MIDI 85 it is shorter than one sub-sample and both its
      // edges land in the same one. Chaining them lets the two BLEPs overlap
      // and partly cancel, which is what a sub-sample pulse should do; an
      // `else if` would drop one edge per cycle and the pulse would have to be
      // floored four times as wide to stay well-posed, costing 10.9 dB of
      // level against the module at MIDI 96.
      if (phase >= 1.0f) {
        phase -= 1.0f;
        float t = phase / f;
        CONSTRAIN(t, 0.0f, 1.0f);
        // The saw drops from +1 to -1 and, in the same instant, so does the
        // square: just before the wrap the phase is past pw and just after it
        // is not. One BLEP carries both. `high` keeps the step from claiming
        // a fall for a square that never rose, which the pulse-width floor
        // makes unreachable but the chained branches above no longer prove.
        const float step = -2.0f * (w_saw + (high ? w_square : 0.0f));
        this_sample += step * ThisBlepSample(t);
        next_sample += step * NextBlepSample(t);
        high = false;
        // The sub flips here too, on the same BLEP.
        const float sub_step = (sub_high ? -2.0f : 2.0f) * sub_level;
        this_sample += sub_step * ThisBlepSample(t);
        next_sample += sub_step * NextBlepSample(t);
        sub_high = !sub_high;
      }

    }
      // Braids' triangle is itself 2x oversampled and box-averaged
      // (analog_oscillator.cc:441-451), so it is evaluated at the half-step
      // and the step and the pair averaged, exactly as written there. The
      // triangle carries no value discontinuity, so it needs no BLEP -- and
      // Braids does not band-limit its slope corners either.
      float half_phase = phase - 0.5f * f;
      if (half_phase < 0.0f) {
        half_phase += 1.0f;
      }
      if (PLAITS_BUILD_EXTENDED_TZFM && half_phase >= 1.0f) half_phase -= 1.0f;
      const float triangle =
          0.5f * (Triangle(half_phase) + Triangle(phase));

      const float naive = w_saw * (2.0f * phase - 1.0f) +
          w_square * (phase < pw ? -1.0f : 1.0f) +
          w_triangle * triangle;
      next_sample += naive + (sub_high ? sub_level : -sub_level);
      previous_pw = pw;

      // The morph oscillator, band-limited. Braids filters and fuzzes THIS.
      const float mixed = this_sample * sub_norm;
      hp_state_ += hp_g * (mixed - hp_state_);
      *destination++ = mixed - hp_amount * hp_state_;
    }
  }

  RenderFuzz(oscillator, history_ + kMorphHistorySize, lp_a, &lp_state_,
      &fuzz_, target_fuzz, step, size);
  if (stereo) {
    RenderFuzz(oscillator, oscillator, lp_a_aux, &lp_state_aux_,
        &fuzz_aux_, target_fuzz_aux, step, size);
  } else {
    fuzz_aux_ = target_fuzz_aux;
  }
  Decimate(history_, &dc_input_, out, size);
  Decimate(history_aux_, &dc_input_aux_, aux, size);

  phase_ = phase;
  high_ = high;
  sub_high_ = sub_high;
  previous_pw_ = previous_pw;
  next_sample_ = next_sample;
}

}  // namespace plaits
