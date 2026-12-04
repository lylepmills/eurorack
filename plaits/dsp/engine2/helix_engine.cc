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


// MORPH = wave shape for every voice: sine, triangle, saw, square and a narrow
// pulse, at nearly full bandwidth, and as quick to follow as any control (CV
// included): nothing is rebuilt when it moves.
//
// Each voice reads two fixed band-limited wavetables and weights them. The
// tables: the saw at 64/32/16/8/4/2/1 harmonics and the triangle at 16/8/4/2/1
// (its harmonics fall as 1/k^2), 256 int16 entries each, 6 KB in the shared
// RAM block. A voice reads the richest set that cannot alias at its pitch,
// chosen with its other coefficients. MORPH picks the pair and the weights
// once per block:
//   sine -> triangle: the 1-harmonic triangle (a sine) and the triangle;
//   triangle -> saw: the two tables at one phase;
//   saw -> square -> narrow pulse: the saw minus itself shifted by d, a
//     band-limited pulse of width d (d = 1/2 is the square).
// Reads are nearest-entry: one load and a multiply-add each. The residue is
// about -50 dB and harmonic of the voice. (A band-limited oscillator per
// voice cost about five times the whole engine; the earlier wavefolder on the
// summed voices was gritty past two thirds of MORPH.)
const int kTableSize = 256;
const int kSawMips = 7;           // 64, 32, 16, 8, 4, 2, 1 harmonics
const int kTriangleMips = 5;      // 16, 8, 4, 2, 1
const float kTableScale = 26214.0f;            // int16 per unit (headroom 1.25)
const float kPi = 3.14159265358979f;
const int kBuildHarmonicsPerBlock = 4;         // ~4k cycles a block, silent

// RMS correction across MORPH (33 points), so every shape plays at the sine's
// loudness. Computed offline from the same blends over 64 harmonics.
const float kHelixLevel[33] = {
  1.000000f, 1.024172f, 1.049364f, 1.075626f, 1.103008f,
  1.131562f, 1.161340f, 1.192393f, 1.224769f, 1.259805f,
  1.286994f, 1.304524f, 1.311116f, 1.306264f, 1.290341f,
  1.264523f, 1.230558f, 1.151616f, 1.073162f, 0.998397f,
  0.928972f, 0.865500f, 0.807983f, 0.756094f, 0.709356f,
  0.712938f, 0.724043f, 0.743812f, 0.774441f, 0.819965f,
  0.888219f, 0.996211f, 1.189026f
};

// The saw mip a voice at `inc` cycles/sample may read: the richest whose top
// harmonic stays below 0.49. From the float's exponent, so no compare loop.
inline int HelixMip(float inc) {
  union { float f; uint32_t i; } u = { 0.49f / std::max(fabsf(inc), 1.0e-6f) };
  int octaves = static_cast<int>((u.i >> 23) & 0xFFu) - 127;   // floor(log2)
  int mip = 6 - octaves;
  return mip < 0 ? 0 : (mip > kSawMips - 1 ? kSawMips - 1 : mip);
}

struct HelixBlend {
  int segment;          // 0 sine->tri, 1 tri->saw, 2 saw->square, 3 sq->pulse
  float weight_a, weight_b;
  uint32_t offset_b;    // phase offset of the second read (saw minus saw)
};

inline HelixBlend MorphBlend(float morph) {
  float u = morph * 4.0f;
  CONSTRAIN(u, 0.0f, 4.0f);
  int segment = static_cast<int>(u);
  if (segment > 3) segment = 3;
  const float f = u - static_cast<float>(segment);
  HelixBlend b;
  b.segment = segment;
  b.offset_b = 0;
  if (segment == 0) {
    b.weight_a = (1.0f - f) * (kPi * kPi / 8.0f);  // the 1-harmonic triangle
    b.weight_b = f;
  } else if (segment == 1) {
    b.weight_a = 1.0f - f;
    b.weight_b = f;
  } else if (segment == 2) {
    b.weight_a = 1.0f;
    b.weight_b = -f;
    b.offset_b = 0x80000000u;                       // half a cycle: square
  } else {
    b.weight_a = 1.0f;
    b.weight_b = -1.0f;
    // Pulse width 1/2 -> 1/10.
    b.offset_b = static_cast<uint32_t>((0.5f - 0.4f * f) * 4294967296.0f);
  }
  return b;
}

}  // namespace

void HelixEngine::Init(stmlib::BufferAllocator* allocator) {
  chords_.Init(allocator);
  tables_ = allocator->Allocate<int16_t>((kSawMips + kTriangleMips) * kTableSize);
  build_sine_ = allocator->Allocate<float>(kTableSize);
  build_sum_ = allocator->Allocate<float>(kTableSize);
  Reset();
}

void HelixEngine::Reset() {
  chords_.Reset();
  shift_ = 0.0f;
  for (int i = 0; i < kHelixOctaves * kChordNumNotes; ++i) {
    phase_[i] = 0;
    increment_[i] = 0;
    table_a_[i] = tables_;
    table_b_[i] = tables_;
    gain_[i] = 0.0f;
    pan_l_[i] = 0.0f;
    pan_r_[i] = 0.0f;
  }
  inv_w_ = 1.0f;
  setup_phase_ = 0;
  weight_half_[0] = weight_half_[1] = 0.0f;
  // The tables share RAM with every other engine, so an engine switch
  // rebuilds them: a few harmonics a block (silent), then a fade-in.
  build_stage_ = 0;
  build_harmonic_ = 1;
  fade_ = 0.0f;
}

void HelixEngine::BuildStep() {
  if (build_stage_ == 0) {
    for (int n = 0; n < kTableSize; ++n) {
      build_sine_[n] = Sine(static_cast<float>(n) * (1.0f / kTableSize));
      build_sum_[n] = 0.0f;
    }
    build_stage_ = 1;
    build_harmonic_ = 1;
    return;
  }
  // The saw is (2/pi) sum sin(kx)/k (peak 1, Gibbs ~1.18); the triangle
  // (8/pi^2) sum over odd k of (-1)^((k-1)/2) sin(kx)/k^2 (peak 1). Each mip is
  // written when the sum reaches its harmonic count, so they nest.
  const bool saw = build_stage_ == 1;
  const int top = saw ? 64 : 16;
  for (int step = 0; step < kBuildHarmonicsPerBlock; ++step) {
    const int k = build_harmonic_;
    float a = 0.0f;
    if (saw) {
      a = (2.0f / kPi) / static_cast<float>(k);
    } else if (k & 1) {
      a = (8.0f / (kPi * kPi)) / static_cast<float>(k * k);
      if ((k >> 1) & 1) a = -a;
    }
    if (a != 0.0f) {
      for (int n = 0; n < kTableSize; ++n) {
        build_sum_[n] += a * build_sine_[(k * n) & (kTableSize - 1)];
      }
    }
    if ((k & (k - 1)) == 0) {           // 1, 2, 4, ... : a mip is complete
      int harmonics_log2 = 0;
      while ((1 << harmonics_log2) < k) ++harmonics_log2;
      const int mip = saw ? 6 - harmonics_log2 : 4 - harmonics_log2;
      int16_t* t = tables_ + ((saw ? 0 : kSawMips) + mip) * kTableSize;
      for (int n = 0; n < kTableSize; ++n) {
        t[n] = static_cast<int16_t>(build_sum_[n] * kTableScale);
      }
    }
    if (k == top) {
      if (saw) {
        std::fill(&build_sum_[0], &build_sum_[kTableSize], 0.0f);
        build_stage_ = 2;
        build_harmonic_ = 1;
      } else {
        build_stage_ = 3;
      }
      return;
    }
    ++build_harmonic_;
  }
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
  // Building the tables after a Reset: silence until they are complete.
  if (build_stage_ != 3) {
    BuildStep();
    std::fill(&out[0], &out[size], 0.0f);
    std::fill(&aux[0], &aux[size], 0.0f);
    *already_enveloped = false;
    return;
  }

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
  // MORPH, per block: the pair of tables, their weights, the level.
  const HelixBlend blend = MorphBlend(parameters.morph);
  float level_index = parameters.morph * 32.0f;
  CONSTRAIN(level_index, 0.0f, 32.0f);
  int li = static_cast<int>(level_index);
  if (li > 31) li = 31;
  const float level = (kHelixLevel[li] + (kHelixLevel[li + 1] - \
      kHelixLevel[li]) * (level_index - static_cast<float>(li))) * \
      (1.0f / kTableScale);
  const float weight_a = blend.weight_a * level;
  const float weight_b = blend.weight_b * level;
  const uint32_t offset_b = blend.offset_b;
  const int16_t* saw = tables_;
  const int16_t* triangle = tables_ + kSawMips * kTableSize;
  const int16_t* sine = triangle + (kTriangleMips - 1) * kTableSize;
  // A voice's two tables, for its mip.
  #define HELIX_TABLES(mip, a, b) { \
      const int16_t* saw_mip = saw + (mip) * kTableSize; \
      const int16_t* tri_mip = triangle + \
          ((mip) > 2 ? (mip) - 2 : 0) * kTableSize; \
      a = blend.segment == 0 ? sine : (blend.segment == 1 ? tri_mip : saw_mip); \
      b = blend.segment == 0 ? tri_mip : saw_mip; }

  // Fade in after a table build (a few ms), then this costs one multiply.
  const float fade_start = fade_;
  fade_ = std::min(1.0f, fade_ + static_cast<float>(size) * (1.0f / 240.0f));
  const float fade_step = (fade_ - fade_start) / static_cast<float>(size);
  float fade = fade_start;

#if PLAITS_BUILD_EXTENDED_TZFM
  if (parameters.frequency_offset) {
    // Through-zero FM: every voice's frequency, gain and tables per sample.
    // The phase step is signed, so the voices run backwards through zero.
    *already_enveloped = false;
    for (size_t s = 0; s < size; ++s) {
      float sum = 0.0f, left = 0.0f, right = 0.0f, weight = 0.0f;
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
        const int mip = HelixMip(inc);
        const int16_t* ta;
        const int16_t* tb;
        HELIX_TABLES(mip, ta, tb);
        table_a_[idx] = ta;
        table_b_[idx] = tb;
        gain_[idx] = gain;
        increment_[idx] = static_cast<uint32_t>(
            static_cast<int32_t>(inc * 4294967296.0f));
        const uint32_t ph = phase_[idx] + increment_[idx];
        phase_[idx] = ph;
        pan_l_[idx] = Sine(p * inv_octaves * 0.25f + 0.25f);
        pan_r_[idx] = Sine(p * inv_octaves * 0.25f);
        const float value = gain * (weight_a * ta[ph >> 24] + \
            weight_b * tb[(ph + offset_b) >> 24]);
        sum += value; left += value * pan_l_[idx]; right += value * pan_r_[idx];
        weight += gain;
      }
      weight_half_[0] = weight_half_[1] = 0.5f * weight;
      const float inv = 1.0f / std::max(weight, 1.0e-3f);
      inv_w_ = inv;
      const float l = (stereo ? left : sum) * inv * fade;
      const float r = right * inv * fade;
      fade += fade_step;
      out[s] = 0.6f * l;
      aux[s] = stereo ? 0.6f * r : 0.6f * l;
      shift_ += shift_inc;
      if (shift_ >= kHelixOctaves) shift_ -= kHelixOctaves;
      if (shift_ < 0.0f) shift_ += kHelixOctaves;
    }
    return;
  }
#endif

  // PER-BLOCK voice setup. A voice's window gain, frequency and tables depend
  // only on its position p on the helix, and the glide moves p by at most
  // ~3.5e-4 octaves across a 12-sample block -- inaudible. Computing them per
  // SAMPLE would cost ~16 transcendentals per sample (a log2, two exp2s and a
  // cosine per voice); hoisting them here leaves the inner loop nothing but
  // the table reads.
  //
  // STEREO (opt-in): pan each voice across the field by its position on the
  // helix, so the cloud rotates left-to-right as it climbs. Equal-power gains
  // from the sine LUT (cos t = Sine(t/2pi + 0.25)).
  const int kVoices = kHelixOctaves * kChordNumNotes;
  const float shift_mid = shift_ + shift_inc * (static_cast<float>(size) * 0.5f);
  // Refresh HALF the palette's coefficients each block (staggered): every
  // voice still updates at 2 kHz, but the setup cost is flat across blocks
  // instead of spiking on alternate ones -- the deadline is per block, and a
  // flat load is what keeps the worst block under it.
  const int kHalfVoices = kVoices / 2;
  {
    const int start = setup_phase_ * kHalfVoices;
    float weight = 0.0f;
    for (int j = start; j < start + kHalfVoices; ++j) {
      const int oct = j / kChordNumNotes;
      const int n = j - oct * kChordNumNotes;
      const int idx = j;
      // Per-voice position wrap: the classic Shepard construction. Positions
      // span (0, N+1); folding each voice's p back by N means every voice
      // fades OUT at the window's top edge and re-enters at the bottom edge
      // at zero gain -- its frequency jump happens in silence. There is no
      // global wrap event, so the glide is genuinely endless.
      float p = static_cast<float>(oct) + shift_mid + pitch_class[n];
      if (p >= static_cast<float>(kHelixOctaves)) {
        p -= static_cast<float>(kHelixOctaves);
      }
      const float inc = f0 * Exp2(p);        // 2^p -- this voice's frequency
      float w = 0.0f;
      if (p > 0.0f && p < kHelixOctaves) {
        const float rc = 0.5f - 0.5f * Sine(p * inv_octaves + 0.25f);  // raised cosine
        if (rc > 1.0e-4f) w = Power(rc, peak);
        // Six stacked octaves reach past Nyquist well inside the module's
        // pitch range, so a voice fades out as it nears the limit. Like the
        // rest of this block it happens once per buffer.
        w *= std::min(1.0f,
            std::max(0.0f, (kNyquistLimit - inc) * kInvNyquistFade));
      }
      weight += w;
      increment_[idx] = static_cast<uint32_t>(
          std::min(inc, kNyquistLimit) * 4294967296.0f);
      const int mip = HelixMip(inc);
      HELIX_TABLES(mip, table_a_[idx], table_b_[idx]);
      gain_[idx] = w;
      if (stereo) {
        // Wrap 0..1 so the cloud rotates. Truncation plus one conditional add
        // is floor() without the library call (floorf is not inlined here).
        float pos = p * inv_octaves;
        pos -= static_cast<float>(static_cast<int32_t>(pos));
        if (pos < 0.0f) {
          pos += 1.0f;
        }
        pan_l_[idx] = Sine(pos * 0.25f + 0.25f);  // cos(pos * pi/2)
        pan_r_[idx] = Sine(pos * 0.25f);          // sin(pos * pi/2)
      }
    }
    weight_half_[setup_phase_] = weight;
    inv_w_ = 1.0f
        / std::max(weight_half_[0] + weight_half_[1], 1.0e-3f);
    setup_phase_ ^= 1;
  }
  #undef HELIX_TABLES
  const float inv_w = inv_w_;

  // Per voice per sample: a phase step, two nearest-entry reads, two
  // multiply-adds. Two separate loops rather than one with `if (stereo)`
  // inside (a branch costs a pipeline refill on a core with no branch
  // prediction), and the accumulators SPLIT FOUR WAYS so the FPU can
  // interleave independent chains; summed pairwise in a fixed order, so the
  // result stays deterministic.
  for (size_t i = 0; i < size; ++i) {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    float l0 = 0.0f, l1 = 0.0f, r0 = 0.0f, r1 = 0.0f;
    if (!stereo) {
      for (int idx = 0; idx < kVoices; idx += 4) {
        const uint32_t pa = phase_[idx] + increment_[idx];
        const uint32_t pb = phase_[idx + 1] + increment_[idx + 1];
        const uint32_t pc = phase_[idx + 2] + increment_[idx + 2];
        const uint32_t pd = phase_[idx + 3] + increment_[idx + 3];
        phase_[idx] = pa; phase_[idx + 1] = pb;
        phase_[idx + 2] = pc; phase_[idx + 3] = pd;
        s0 += gain_[idx] * (weight_a * table_a_[idx][pa >> 24] + \
            weight_b * table_b_[idx][(pa + offset_b) >> 24]);
        s1 += gain_[idx + 1] * (weight_a * table_a_[idx + 1][pb >> 24] + \
            weight_b * table_b_[idx + 1][(pb + offset_b) >> 24]);
        s2 += gain_[idx + 2] * (weight_a * table_a_[idx + 2][pc >> 24] + \
            weight_b * table_b_[idx + 2][(pc + offset_b) >> 24]);
        s3 += gain_[idx + 3] * (weight_a * table_a_[idx + 3][pd >> 24] + \
            weight_b * table_b_[idx + 3][(pd + offset_b) >> 24]);
      }
    } else {
      for (int idx = 0; idx < kVoices; idx += 2) {
        const uint32_t pa = phase_[idx] + increment_[idx];
        const uint32_t pb = phase_[idx + 1] + increment_[idx + 1];
        phase_[idx] = pa; phase_[idx + 1] = pb;
        const float va = gain_[idx] * (weight_a * table_a_[idx][pa >> 24] + \
            weight_b * table_b_[idx][(pa + offset_b) >> 24]);
        const float vb = gain_[idx + 1] * (weight_a * \
            table_a_[idx + 1][pb >> 24] + \
            weight_b * table_b_[idx + 1][(pb + offset_b) >> 24]);
        s0 += va; s1 += vb;
        l0 += va * pan_l_[idx]; l1 += vb * pan_l_[idx + 1];
        r0 += va * pan_r_[idx]; r1 += vb * pan_r_[idx + 1];
      }
    }
    const float scale = 0.6f * inv_w * fade;
    fade += fade_step;
    if (stereo) {
      out[i] = (l0 + l1) * scale;   // left
      aux[i] = (r0 + r1) * scale;   // right
    } else {
      const float s = ((s0 + s1) + (s2 + s3)) * scale;
      out[i] = s;
      aux[i] = s;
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
