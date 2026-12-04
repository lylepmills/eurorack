// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT

#include "plaits/dsp/engine2/helix_engine.h"

#include "plaits/build_config.h"

#include <algorithm>
#include <cmath>
#include <stdint.h>   // not <cstdint>: the firmware is C++98, and <cstdint> needs C++11

#include "stmlib/dsp/units.h"
#include "plaits/dsp/oscillator/sine_oscillator.h"

namespace plaits {

namespace {

// The firmware is bare-metal: libm's sinf/cosf/expf/logf/powf can't link (they
// pull in __errno and bloat flash), so the shared LUTs stand in for them.
//
// The versions below avoid two things measured to be very expensive on this
// core, neither of them memory-related:
//
//   * FLOAT COMPARES. A float comparison needs VCMP followed by VMRS to move
//     the flags from the FPU into the core, which stalls the pipeline. Measured
//     on hardware at ~15.5 cycles per instruction against ~1 for straight-line
//     table code -- so a `while (x > k)` loop is far dearer than it looks.
//   * FLOAT DIVIDE. VDIV is multi-cycle and not pipelined.
//
// So log2 uses a polynomial instead of a rational (no divide), and exp2 is
// branch-free (no clamping loops), replacing stmlib::SemitonesToRatioSafe whose
// two `while` loops ran up to seven float compares per call.
inline float FastLog2(float x) {
  union { float f; uint32_t i; } u = { x };
  const float e = static_cast<float>((u.i >> 23) & 0xFFu) - 127.0f;
  u.i = (u.i & 0x007FFFFFu) | 0x3F800000u;   // mantissa -> [1, 2)
  const float m = u.f;
  // Minimax polynomial for log2(m) on [1,2); ~1e-4, and crucially no divide.
  return e + (-1.7417939f + (2.8212026f + (-1.4699568f
             + (0.44717955f - 0.056570851f * m) * m) * m) * m);
}

// 2^x, branch-free. Valid for the range this engine uses (x > -100): the window
// exponent bottoms out near -67 and the pitch exponent stays under 8.
inline float FastExp2(float x) {
  // Round to nearest without a compare: adding 1.5*2^23 forces the fraction out
  // of the mantissa, and subtracting it back leaves the rounded integer.
  const float kRoundMagic = 12582912.0f;
  const float rounded = (x + kRoundMagic) - kRoundMagic;
  const float f = x - rounded;                       // f in [-0.5, 0.5]
  const float y = 1.0f + f * (0.6931472f + f * (0.2402265f
                  + f * (0.0555041f + f * 0.0096181f)));
  union { float f; int32_t i; } p2;
  p2.i = (static_cast<int32_t>(rounded) + 127) << 23;  // 2^rounded
  return y * p2.f;
}

inline float Exp2(float x) { return FastExp2(x); }                  // 2^x
inline float Power(float x, float y) { return FastExp2(y * FastLog2(x)); }

// A voice whose frequency passes half the sample rate folds back as an
// inharmonic tone, so the top of the stack fades out as it approaches that
// limit. Frequencies are normalized (cycles per sample), so 0.5 IS Nyquist --
// everything discarded here sits at or above ~19 kHz.
const float kNyquistLimit = 0.49f;
const float kNyquistFadeStart = 0.40f;
const float kInvNyquistFade = 1.0f / (kNyquistLimit - kNyquistFadeStart);

// MORPH = wave shape, every voice the same: sine, triangle, saw, square and a
// narrow pulse across its travel, each as its first three harmonics (the
// voices' own sine and cosine give them for a few multiplies; a band-limited
// oscillator per voice cost ~5x the whole engine). Rows are harmonics 1-3, in
// sine phase, each set scaled to the sine's RMS so the level holds.
const float kHelixShapes[5][3] = {
  { 1.0f, 0.0f, 0.0f },                 // sine
  { 1.0f, 0.0f, -1.0f / 9.0f },         // triangle
  { 1.0f, 0.5f, 1.0f / 3.0f },          // saw
  { 1.0f, 0.0f, 1.0f / 3.0f },          // square
  { 1.0f, 0.9f, 0.7f },                 // narrow pulse
};

inline void HelixShape(float morph, float* a) {
  float position = morph * 4.0f;
  CONSTRAIN(position, 0.0f, 4.0f);
  int k = static_cast<int>(position);
  if (k > 3) k = 3;
  const float f = position - static_cast<float>(k);
  float power = 0.0f;
  for (int h = 0; h < 3; ++h) {
    a[h] = kHelixShapes[k][h] + (kHelixShapes[k + 1][h] - kHelixShapes[k][h]) * f;
    power += a[h] * a[h];
  }
  const float scale = 1.0f / stmlib::Sqrt(power);
  for (int h = 0; h < 3; ++h) {
    a[h] *= scale;
  }
}

// Harmonic h of a voice at `inc` cycles/sample fades out as it nears Nyquist.
inline float HelixHarmonicFade(float inc, float h) {
  return std::min(1.0f, std::max(0.0f,
      (kNyquistLimit - h * fabsf(inc)) * kInvNyquistFade));
}

}  // namespace

void HelixEngine::Init(stmlib::BufferAllocator* allocator) {
  chords_.Init(allocator);
  Reset();
}

void HelixEngine::Reset() {
  chords_.Reset();
  shift_ = 0.0f;
  for (int i = 0; i < kHelixOctaves * kChordNumNotes; ++i) {
    osc_x_[i] = 1.0f;  // unit vector at phase 0, so the sine component starts at 0
    osc_y_[i] = 0.0f;
    shape_p_[i] = 0.0f;
    shape_q_[i] = 0.0f;
    shape_r_[i] = 0.0f;
    cos_w_[i] = 1.0f;
    sin_w_[i] = 0.0f;
    pan_l_[i] = 0.0f;
    pan_r_[i] = 0.0f;
  }
  inv_w_ = 1.0f;
  setup_phase_ = 0;
  weight_half_[0] = weight_half_[1] = 0.0f;
}

void HelixEngine::Render(const EngineParameters& parameters, float* out,
    float* aux, size_t size, bool* already_enveloped) {
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM && !PLAITS_BUILD_EXTENDED_TZFM
  if (parameters.frequency_offset) {
    EngineParameters sample_parameters = parameters;
    sample_parameters.frequency_offset = NULL;
    const float base_frequency = NoteToFrequency(parameters.note);
    for (size_t i = 0; i < size; ++i) {
      sample_parameters.note = NoteWithFrequencyOffset(
          parameters.note, base_frequency, parameters.frequency_offset[i]);
      sample_parameters.trigger = i == 0
          ? parameters.trigger
          : parameters.trigger & ~TRIGGER_RISING_EDGE;
      Render(sample_parameters, out + i, aux + i, 1, already_enveloped);
    }
    return;
  }
#endif
  // HARMONICS selects the chord — its shape is what rises forever.
  chords_.set_chord(parameters.harmonics, parameters.chord_set_option);
  chords_.Sort();  // fold each chord note into one octave -> sorted_ratio()

  float pitch_class[kChordNumNotes];
  for (int n = 0; n < kChordNumNotes; ++n) {
    pitch_class[n] = FastLog2(chords_.sorted_ratio(n));  // octaves, in [0, 1)
  }
  const float f0 = NoteToFrequency(parameters.note);  // normalized cycles/sample

  // TIMBRE = bipolar glide (0.5 still). Eased; ~1.4 octaves/sec at the extremes.
  const float g = (parameters.timbre - 0.5f) * 2.0f;
  const float shift_inc = g * std::fabs(g) * 3.0e-5f;   // octaves per sample

  // MACRO = window width. Raised cosine (silent at both edges -> seamless wrap),
  // raised to a power: wide/low-power = shimmering cloud, narrow = tight chord.
  const float peak = 1.0f + (1.0f - parameters.macro) * 4.0f;
  const float inv_octaves = 1.0f / static_cast<float>(kHelixOctaves);

  const bool stereo = parameters.stereo;

#if PLAITS_BUILD_EXTENDED_TZFM
  if (parameters.frequency_offset) {
    *already_enveloped = false;
    float shape[3];
    HelixShape(parameters.morph, shape);
    for (size_t s = 0; s < size; ++s) {
      float sum = 0.0f, left = 0.0f, right = 0.0f, weight = 0.0f;
      weight_half_[0] = weight_half_[1] = 0.0f;
      for (int idx = 0; idx < kHelixOctaves * kChordNumNotes; ++idx) {
        float p = idx / kChordNumNotes + shift_ + pitch_class[idx % kChordNumNotes];
        if (p >= kHelixOctaves) p -= kHelixOctaves;
        const float increment = (f0 + parameters.frequency_offset[s]) * Exp2(p);
        float gain = 0.0f;
        const float rc = 0.5f - 0.5f * Sine(p * inv_octaves + 0.25f);
        if (rc > 1.0e-4f) gain = Power(rc, peak);
        gain *= std::min(1.0f, std::max(0.0f,
            (kNyquistLimit - fabsf(increment)) * kInvNyquistFade));
        const float inc = TzfmLimit(increment, kNyquistLimit);
        const float sn = Sine(TzfmWrap(inc)), cs = Sine(TzfmWrap(inc + 0.25f));
        const float norm = 1.0f / sqrtf(sn * sn + cs * cs);
        const float x = osc_x_[idx], y = osc_y_[idx];
        osc_x_[idx] = (x * cs - y * sn) * norm;
        osc_y_[idx] = (x * sn + y * cs) * norm;
        const float a2 = shape[1] * HelixHarmonicFade(inc, 2.0f);
        const float a3 = shape[2] * HelixHarmonicFade(inc, 3.0f);
        shape_p_[idx] = gain * (shape[0] + 3.0f * a3);
        shape_q_[idx] = -4.0f * gain * a3;
        shape_r_[idx] = 2.0f * gain * a2;
        sin_w_[idx] = sn; cos_w_[idx] = cs;
        pan_l_[idx] = Sine(p * inv_octaves * 0.25f + 0.25f);
        pan_r_[idx] = Sine(p * inv_octaves * 0.25f);
        const float vy = osc_y_[idx], vx = osc_x_[idx];
        const float value = vy * (shape_p_[idx] + shape_q_[idx] * vy * vy) + \
            shape_r_[idx] * vy * vx;
        sum += value; left += value * pan_l_[idx]; right += value * pan_r_[idx];
        weight += gain;
        weight_half_[idx / ((kHelixOctaves * kChordNumNotes) / 2)] += gain;
      }
      const float inv = 1.0f / std::max(weight, 1.0e-3f);
      inv_w_ = inv;
      const float l = (stereo ? left : sum) * inv;
      const float r = right * inv;
      out[s] = 0.6f * l;
      aux[s] = stereo ? 0.6f * r : 0.6f * l;
      shift_ += shift_inc;
      if (shift_ >= kHelixOctaves) shift_ -= kHelixOctaves;
      if (shift_ < 0.0f) shift_ += kHelixOctaves;
    }
    return;
  }
#endif

  // PER-BLOCK voice setup. A voice's window gain and frequency depend only on
  // its position p on the helix, and the glide moves p by at most ~3.5e-4
  // octaves across a 12-sample block — inaudible. Computing them per SAMPLE
  // would cost ~24 transcendentals per sample (a log2, two exp2s and a cosine
  // per voice); at 48 kHz that alone overruns the module's ~1500-cycle-per-
  // sample budget and starves the UI. Hoisting them here leaves the inner loop
  // nothing but the oscillator itself.
  //
  // STEREO (opt-in): pan each voice across the field by its position on the
  // helix, so the cloud rotates left-to-right as it climbs. Equal-power gains
  // from the sine LUT (cos t = Sine(t/2pi + 0.25)).
  // Each voice is generated by ROTATING a unit vector, not by looking up a
  // table. On this chip that is the difference between fitting and not: the
  // sine LUT lives in flash, which is wait-stated and has no data cache, and
  // 24 voices x 2 lookups per sample measured 4212 cycles/sample on hardware --
  // 281% of the audio callback's budget. A rotation is four multiplies and two
  // adds entirely in registers, touching no memory at all.
  //
  //   x' = x*cos(w) - y*sin(w)
  //   y' = x*sin(w) + y*cos(w)
  //
  // That is an exact rotation, so amplitude is preserved and w may change every
  // block without a discontinuity -- the vector simply continues around the same
  // circle at a new rate, which is what makes it safe under Helix's constant
  // glide. Only the two coefficients need a table lookup, once per block instead
  // of every sample.
  const int kVoices = kHelixOctaves * kChordNumNotes;
  float shape[3];
  HelixShape(parameters.morph, shape);
  const float shift_mid = shift_ + shift_inc * (static_cast<float>(size) * 0.5f);
  // Refresh HALF the palette's coefficients each block (staggered): every
  // voice still updates at 2 kHz, but the setup cost is flat across blocks
  // instead of spiking on alternate ones -- the deadline is per block, and a
  // flat load is what keeps the worst block under it.
  const int kHalfVoices = (kHelixOctaves * kChordNumNotes) / 2;
  {
    const int start = setup_phase_ * kHalfVoices;
    float weight = 0.0f;
    for (int j = start; j < start + kHalfVoices; ++j) {
      const int oct = j / kChordNumNotes;
      const int n = j - oct * kChordNumNotes;
      const int idx = j;
      {
        // Per-voice position wrap: the classic Shepard construction. Positions
        // span (0, N+1); folding each voice's p back by N means every voice
        // fades OUT at the window's top edge and re-enters at the bottom edge
        // at zero gain -- its frequency jump happens in silence. There is no
        // global wrap event, so there is nothing to hear: the glide is
        // genuinely endless. (The previous design let the whole palette jump
        // an octave at once, which both clicked and read as a "reset".)
        float p = static_cast<float>(oct) + shift_mid + pitch_class[n];
        if (p >= static_cast<float>(kHelixOctaves)) {
          p -= static_cast<float>(kHelixOctaves);
        }
        const float inc = f0 * Exp2(p);        // 2^p — this voice's frequency
        float w = 0.0f;
        if (p > 0.0f && p < kHelixOctaves) {
          const float rc = 0.5f - 0.5f * Sine(p * inv_octaves + 0.25f);  // raised cosine
          if (rc > 1.0e-4f) w = Power(rc, peak);
          // Six stacked octaves reach past Nyquist well inside the module's
          // pitch range — silent below ~370 Hz, but by C6 the folded-back
          // partials are louder than the intended ones. Fading the voice out
          // as it nears the limit costs nothing audible, and nothing at all in
          // CPU: like the rest of this block it happens once per buffer.
          w *= std::min(1.0f,
              std::max(0.0f, (kNyquistLimit - inc) * kInvNyquistFade));
        }
        {
          const float a2 = shape[1] * HelixHarmonicFade(inc, 2.0f);
          const float a3 = shape[2] * HelixHarmonicFade(inc, 3.0f);
          shape_p_[idx] = w * (shape[0] + 3.0f * a3);
          shape_q_[idx] = -4.0f * w * a3;
          shape_r_[idx] = 2.0f * w * a2;
        }
        weight += w;
        // Sine(t) is sin(2*pi*t), so the rotation by one sample of a voice at
        // `inc` cycles/sample is Sine(inc) / Sine(inc + 0.25).
        sin_w_[idx] = Sine(inc);
        cos_w_[idx] = Sine(inc + 0.25f);
        // Rounding makes the rotated vector drift off the unit circle over
        // millions of samples. One Newton step per block pulls it back; doing it
        // here costs nothing per sample.
        const float x = osc_x_[idx], y = osc_y_[idx];
        const float renorm = 1.5f - 0.5f * (x * x + y * y);
        osc_x_[idx] = x * renorm;
        osc_y_[idx] = y * renorm;
        if (stereo) {
          // Wrap 0..1 so the cloud rotates. Truncation plus one conditional add
          // is floor() without the library call (floorf is not inlined here),
          // and for the pos this can see it performs the same subtraction.
          float pos = p * inv_octaves;
          pos -= static_cast<float>(static_cast<int32_t>(pos));
          if (pos < 0.0f) {
            pos += 1.0f;
          }
          pan_l_[idx] = Sine(pos * 0.25f + 0.25f);  // cos(pos * pi/2)
          pan_r_[idx] = Sine(pos * 0.25f);          // sin(pos * pi/2)
        }
      }
    }
    weight_half_[setup_phase_] = weight;
    inv_w_ = 1.0f
        / std::max(weight_half_[0] + weight_half_[1], 1.0e-3f);
    setup_phase_ ^= 1;
  }
  const float inv_w = inv_w_;

  // Two separate loops rather than one with `if (stereo)` inside: that test ran
  // once per voice per sample, and a branch costs a pipeline refill on a core
  // with no branch prediction.
  //
  // The accumulators are SPLIT FOUR WAYS. A single `sum +=` chains all 24 voices
  // into one dependency: each add waits ~3 cycles on the previous one's result,
  // so the FPU sits idle despite having independent work available. Four partial
  // sums give the scheduler four independent chains to interleave. They are
  // summed pairwise at the end, in a fixed order, so the result stays
  // deterministic.
  for (size_t i = 0; i < size; ++i) {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    float l0 = 0.0f, l1 = 0.0f, r0 = 0.0f, r1 = 0.0f;
    if (!stereo) {
      for (int idx = 0; idx < kVoices; idx += 4) {
        const float xa = osc_x_[idx],     ya = osc_y_[idx];
        const float xb = osc_x_[idx + 1], yb = osc_y_[idx + 1];
        const float xc = osc_x_[idx + 2], yc = osc_y_[idx + 2];
        const float xd = osc_x_[idx + 3], yd = osc_y_[idx + 3];
        const float ca = cos_w_[idx],     sa = sin_w_[idx];
        const float cb = cos_w_[idx + 1], sb = sin_w_[idx + 1];
        const float cc = cos_w_[idx + 2], sc = sin_w_[idx + 2];
        const float cd = cos_w_[idx + 3], sd = sin_w_[idx + 3];
        const float na = xa * sa + ya * ca;
        const float nb = xb * sb + yb * cb;
        const float nc = xc * sc + yc * cc;
        const float nd = xd * sd + yd * cd;
        const float ma = xa * ca - ya * sa, mb = xb * cb - yb * sb;
        const float mc = xc * cc - yc * sc, md = xd * cd - yd * sd;
        osc_x_[idx]     = ma;  osc_y_[idx]     = na;
        osc_x_[idx + 1] = mb;  osc_y_[idx + 1] = nb;
        osc_x_[idx + 2] = mc;  osc_y_[idx + 2] = nc;
        osc_x_[idx + 3] = md;  osc_y_[idx + 3] = nd;
        // The shaped voice: harmonics 1-3 from the vector (see shape_p_).
        s0 += na * (shape_p_[idx] + shape_q_[idx] * na * na + \
            shape_r_[idx] * ma);
        s1 += nb * (shape_p_[idx + 1] + shape_q_[idx + 1] * nb * nb + \
            shape_r_[idx + 1] * mb);
        s2 += nc * (shape_p_[idx + 2] + shape_q_[idx + 2] * nc * nc + \
            shape_r_[idx + 2] * mc);
        s3 += nd * (shape_p_[idx + 3] + shape_q_[idx + 3] * nd * nd + \
            shape_r_[idx + 3] * md);
      }
    } else {
      for (int idx = 0; idx < kVoices; idx += 2) {
        const float xa = osc_x_[idx],     ya = osc_y_[idx];
        const float xb = osc_x_[idx + 1], yb = osc_y_[idx + 1];
        const float ca = cos_w_[idx],     sa = sin_w_[idx];
        const float cb = cos_w_[idx + 1], sb = sin_w_[idx + 1];
        const float na = xa * sa + ya * ca;
        const float nb = xb * sb + yb * cb;
        const float ma = xa * ca - ya * sa, mb = xb * cb - yb * sb;
        osc_x_[idx]     = ma;  osc_y_[idx]     = na;
        osc_x_[idx + 1] = mb;  osc_y_[idx + 1] = nb;
        const float va = na * (shape_p_[idx] + shape_q_[idx] * na * na + \
            shape_r_[idx] * ma);
        const float vb = nb * (shape_p_[idx + 1] + \
            shape_q_[idx + 1] * nb * nb + shape_r_[idx + 1] * mb);
        s0 += va;             s1 += vb;
        l0 += va * pan_l_[idx]; l1 += vb * pan_l_[idx + 1];
        r0 += va * pan_r_[idx]; r1 += vb * pan_r_[idx + 1];
      }
    }
    const float sum = (s0 + s1) + (s2 + s3);
    const float sum_l = l0 + l1;
    const float sum_r = r0 + r1;

    if (stereo) {
      out[i] = 0.6f * sum_l * inv_w;   // left
      aux[i] = 0.6f * sum_r * inv_w;   // right
    } else {
      const float s = sum * inv_w;
      out[i] = 0.6f * s;
      aux[i] = 0.6f * s;
    }
  }

  // Advance the glide. The shift's period is the FULL window span N, not one
  // octave: with positions taken as (oct + shift + pc) mod N, a shift wrap at
  // N maps every position to itself -- exactly continuous -- and the only
  // discontinuity anywhere is each voice's own fold at the window edge, where
  // its gain is zero by construction. A period-1 wrap (the original design)
  // snapped every position down an octave at once: an audible click and a
  // perceptible reset in what should be an endless glide.
  shift_ += shift_inc * static_cast<float>(size);
  if (shift_ >= static_cast<float>(kHelixOctaves)) {
    shift_ -= static_cast<float>(kHelixOctaves);
  } else if (shift_ < 0.0f) {
    shift_ += static_cast<float>(kHelixOctaves);
  }
  *already_enveloped = false;
}

}  // namespace plaits
