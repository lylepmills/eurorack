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
// The table build's passes over a table per block: a harmonic added into the
// sum, or a finished mip written out, each about a third of a block. (Four
// harmonics a block, plus the mips they finished, missed the deadline on
// hardware.)
const int kBuildPassesPerBlock = 2;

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
// harmonic stays below 0.49, so 64 harmonics up to 0.49 / 64 and one octave
// fewer per octave above: mip = 8 + floor(log2(inc / 0.98)). From the float's
// exponent, so no divide and no compare loop.
inline int HelixMip(float inc) {
  union { float f; uint32_t i; } u = { fabsf(inc) * (1.0f / 0.98f) };
  int mip = static_cast<int>((u.i >> 23) & 0xFFu) - 127 + 8;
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

const int kHelixVoices = kHelixOctaves * kChordNumNotes;

// GCC's scheduler, left to itself, hoists all of a voice's phase steps ahead
// of its reads and spills the indices to the stack.
#if defined(__GNUC__) && !defined(__clang__)
#define HELIX_SUM_ATTRIBUTES \
    __attribute__((noinline, optimize("no-schedule-insns")))
#else
#define HELIX_SUM_ATTRIBUTES __attribute__((noinline))
#endif

// The per-block setup's loops run a few times a block: unrolling them only
// costs flash.
#if defined(__GNUC__) && !defined(__clang__)
#define HELIX_RENDER_ATTRIBUTES __attribute__((optimize("no-unroll-loops")))
#else
#define HELIX_RENDER_ATTRIBUTES
#endif

// The voices' state for one block's sums.
struct HelixVoices {
  uint32_t* phase;
  const uint32_t* increment;
  const int16_t* const* table_a;
  const int16_t* const* table_b;
  const float* gain;
  const float* pan_l;
  const float* pan_r;
  // MORPH's two weights in Q14 (see below), and the level per unit of the
  // blended sum.
  int16_t weight_a, weight_b;
  float level;
  uint32_t offset_b;
};

// Per voice per sample: a phase step, two nearest-entry reads, blended with
// two 16 x 16-bit multiply-adds, converted once and added in with the voice's
// gain. The block is summed one voice at a time, so a voice's phase, step,
// tables and gains load once and stay in registers, and so does every
// sample's running sum. (Sample by sample, every voice reloaded all of that
// for every sample: two thirds of the engine's time.) The blend cannot
// overflow: |a|, |b| <= 1.18 * kTableScale and |weight_a| + |weight_b| <= 2
// in Q14 make at most 1.02e9.
#define HELIX_READ(k) \
    ph += inc; \
    const float x##k = static_cast<float>( \
        ta[ph >> 24] * wa + tb[(ph + offset) >> 24] * wb);

#define HELIX_MONO(k) \
    HELIX_READ(k) \
    s##k += g * x##k;

#define HELIX_STEREO(k) \
    HELIX_READ(k) \
    l##k += g_l * x##k; \
    r##k += g_r * x##k;

// A block (12 samples), summed to mono, on both outputs.
HELIX_SUM_ATTRIBUTES
void SumMono(const HelixVoices& v, float* out, float* aux) {
  float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f, s4 = 0.0f, s5 = 0.0f;
  float s6 = 0.0f, s7 = 0.0f, s8 = 0.0f, s9 = 0.0f, s10 = 0.0f, s11 = 0.0f;
  const int16_t wa = v.weight_a;
  const int16_t wb = v.weight_b;
  const uint32_t offset = v.offset_b;
  for (int i = 0; i < kHelixVoices; ++i) {
    uint32_t ph = v.phase[i];
    const uint32_t inc = v.increment[i];
    const int16_t* ta = v.table_a[i];
    const int16_t* tb = v.table_b[i];
    const float g = v.gain[i] * v.level;
    HELIX_MONO(0) HELIX_MONO(1) HELIX_MONO(2) HELIX_MONO(3)
    HELIX_MONO(4) HELIX_MONO(5) HELIX_MONO(6) HELIX_MONO(7)
    HELIX_MONO(8) HELIX_MONO(9) HELIX_MONO(10) HELIX_MONO(11)
    v.phase[i] = ph;
  }
  out[0] = aux[0] = s0; out[1] = aux[1] = s1; out[2] = aux[2] = s2;
  out[3] = aux[3] = s3; out[4] = aux[4] = s4; out[5] = aux[5] = s5;
  out[6] = aux[6] = s6; out[7] = aux[7] = s7; out[8] = aux[8] = s8;
  out[9] = aux[9] = s9; out[10] = aux[10] = s10; out[11] = aux[11] = s11;
}

// A block (12 samples), panned.
HELIX_SUM_ATTRIBUTES
void SumStereo(const HelixVoices& v, float* left, float* right) {
  float l0 = 0.0f, l1 = 0.0f, l2 = 0.0f, l3 = 0.0f, l4 = 0.0f, l5 = 0.0f;
  float l6 = 0.0f, l7 = 0.0f, l8 = 0.0f, l9 = 0.0f, l10 = 0.0f, l11 = 0.0f;
  float r0 = 0.0f, r1 = 0.0f, r2 = 0.0f, r3 = 0.0f, r4 = 0.0f, r5 = 0.0f;
  float r6 = 0.0f, r7 = 0.0f, r8 = 0.0f, r9 = 0.0f, r10 = 0.0f, r11 = 0.0f;
  const int16_t wa = v.weight_a;
  const int16_t wb = v.weight_b;
  const uint32_t offset = v.offset_b;
  for (int i = 0; i < kHelixVoices; ++i) {
    uint32_t ph = v.phase[i];
    const uint32_t inc = v.increment[i];
    const int16_t* ta = v.table_a[i];
    const int16_t* tb = v.table_b[i];
    const float g = v.gain[i] * v.level;
    const float g_l = g * v.pan_l[i];
    const float g_r = g * v.pan_r[i];
    HELIX_STEREO(0) HELIX_STEREO(1) HELIX_STEREO(2) HELIX_STEREO(3)
    HELIX_STEREO(4) HELIX_STEREO(5) HELIX_STEREO(6) HELIX_STEREO(7)
    HELIX_STEREO(8) HELIX_STEREO(9) HELIX_STEREO(10) HELIX_STEREO(11)
    v.phase[i] = ph;
  }
  left[0] = l0; left[1] = l1; left[2] = l2; left[3] = l3;
  left[4] = l4; left[5] = l5; left[6] = l6; left[7] = l7;
  left[8] = l8; left[9] = l9; left[10] = l10; left[11] = l11;
  right[0] = r0; right[1] = r1; right[2] = r2; right[3] = r3;
  right[4] = r4; right[5] = r5; right[6] = r6; right[7] = r7;
  right[8] = r8; right[9] = r9; right[10] = r10; right[11] = r11;
}

#undef HELIX_STEREO
#undef HELIX_MONO
#undef HELIX_READ

// Any other length (a block split by a sync edge): sample by sample.
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((noinline, optimize("no-unroll-loops")))
#endif
void SumAny(const HelixVoices& v, bool stereo, float* out, float* aux,
    size_t size) {
  for (size_t s = 0; s < size; ++s) {
    float sum = 0.0f, left = 0.0f, right = 0.0f;
    for (int i = 0; i < kHelixVoices; ++i) {
      const uint32_t ph = v.phase[i] + v.increment[i];
      v.phase[i] = ph;
      const float value = v.gain[i] * v.level * static_cast<float>(
          v.table_a[i][ph >> 24] * v.weight_a + \
          v.table_b[i][(ph + v.offset_b) >> 24] * v.weight_b);
      sum += value;
      left += value * v.pan_l[i];
      right += value * v.pan_r[i];
    }
    out[s] = stereo ? left : sum;
    aux[s] = stereo ? right : sum;
  }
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
  pitch_class_chord_ = -1;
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
  // rebuilds them: 46 blocks (11.5 ms) of silence, then a fade-in.
  build_stage_ = 0;
  build_harmonic_ = 1;
  fade_ = 0.0f;
}

void HelixEngine::BuildStep() {
  if (build_stage_ == 0) {
    // The table's entries fall exactly on lut_sine's, so these are the
    // values Sine() would interpolate, without the interpolation.
    const int stride = static_cast<int>(kSineLUTSize) / kTableSize;
    for (int n = 0; n < kTableSize; ++n) {
      build_sine_[n] = lut_sine[n * stride];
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
  int passes = 0;
  while (true) {
    const int k = build_harmonic_;
    float a = 0.0f;
    if (saw) {
      a = (2.0f / kPi) / static_cast<float>(k);
    } else if (k & 1) {
      a = (8.0f / (kPi * kPi)) / static_cast<float>(k * k);
      if ((k >> 1) & 1) a = -a;
    }
    const bool mip_complete = (k & (k - 1)) == 0;   // 1, 2, 4, ...
    // A harmonic and the mip it completes share a block, as the mip is
    // written from the sum as it stands; that is never more than a block's
    // passes, so the build always moves on.
    const int cost = (a != 0.0f ? 1 : 0) + (mip_complete ? 1 : 0);
    if (passes + cost > kBuildPassesPerBlock) {
      return;
    }
    passes += cost;
    if (a != 0.0f) {
      for (int n = 0; n < kTableSize; ++n) {
        build_sum_[n] += a * build_sine_[(k * n) & (kTableSize - 1)];
      }
    }
    if (mip_complete) {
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

HELIX_RENDER_ATTRIBUTES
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
  if (chords_.chord_index() != pitch_class_chord_) {
    pitch_class_chord_ = chords_.chord_index();
    chords_.Sort();  // fold each chord note into one octave -> sorted_ratio()
    for (int n = 0; n < kChordNumNotes; ++n) {
      pitch_class_[n] = FastLog2(chords_.sorted_ratio(n));  // octaves, [0, 1)
    }
  }
  const float* pitch_class = pitch_class_;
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
    const float weight_a = blend.weight_a * level;
    const float weight_b = blend.weight_b * level;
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
  // from the sine LUT (cos t = Sine(t/2pi + 0.25)), and the window's raised
  // cosine from the same two: 1/2 - cos(2 pi x)/2 = (2 sin(pi x/2) cos(pi x/2))^2.
  const int kVoices = kHelixOctaves * kChordNumNotes;
  const float shift_mid = shift_ + shift_inc * (static_cast<float>(size) * 0.5f);
  // Refresh HALF the palette's coefficients each block (staggered): every
  // voice still updates at 2 kHz, but the setup cost is flat across blocks
  // instead of spiking on alternate ones -- the deadline is per block, and a
  // flat load is what keeps the worst block under it.
  const int kHalfVoices = kVoices / 2;
  {
    const int start = setup_phase_ * kHalfVoices;
    const int first_octave = start / kChordNumNotes;
    // A voice's frequency is f0 * 2^p. Its octave and the wrap below are
    // exact powers of two, so each note's exponential serves all of this
    // half's octaves.
    float note_inc[kChordNumNotes];
    for (int n = 0; n < kChordNumNotes; ++n) {
      note_inc[n] = f0 * static_cast<float>(1 << first_octave) * \
          Exp2(shift_mid + pitch_class[n]);
    }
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
      float inc = note_inc[n] * static_cast<float>(1 << (oct - first_octave));
      if (p >= static_cast<float>(kHelixOctaves)) {
        p -= static_cast<float>(kHelixOctaves);
        inc *= 1.0f / static_cast<float>(1 << kHelixOctaves);
      }
      // p is in [0, N), and the window is silent at 0.
      const float x = p * inv_octaves;
      float rc;
      if (stereo) {
        const float l = Sine(x * 0.25f + 0.25f);  // cos(x * pi/2)
        const float r = Sine(x * 0.25f);          // sin(x * pi/2)
        pan_l_[idx] = l;
        pan_r_[idx] = r;
        const float lr = 2.0f * l * r;
        rc = lr * lr;
      } else {
        rc = 0.5f - 0.5f * Sine(x + 0.25f);  // raised cosine
      }
      float w = 0.0f;
      if (rc > 1.0e-4f) w = Power(rc, peak);
      // Six stacked octaves reach past Nyquist well inside the module's
      // pitch range, so a voice fades out as it nears the limit. Like the
      // rest of this block it happens once per buffer.
      w *= std::min(1.0f,
          std::max(0.0f, (kNyquistLimit - inc) * kInvNyquistFade));
      weight += w;
      increment_[idx] = static_cast<uint32_t>(
          std::min(inc, kNyquistLimit) * 4294967296.0f);
      const int mip = HelixMip(inc);
      HELIX_TABLES(mip, table_a_[idx], table_b_[idx]);
      gain_[idx] = w;
    }
    weight_half_[setup_phase_] = weight;
    inv_w_ = 1.0f
        / std::max(weight_half_[0] + weight_half_[1], 1.0e-3f);
    setup_phase_ ^= 1;
  }
  #undef HELIX_TABLES
  const float inv_w = inv_w_;

  HelixVoices voices;
  voices.phase = phase_;
  voices.increment = increment_;
  voices.table_a = table_a_;
  voices.table_b = table_b_;
  voices.gain = gain_;
  voices.pan_l = pan_l_;
  voices.pan_r = pan_r_;
  voices.weight_a = static_cast<int16_t>(blend.weight_a * 16384.0f + \
      (blend.weight_a < 0.0f ? -0.5f : 0.5f));
  voices.weight_b = static_cast<int16_t>(blend.weight_b * 16384.0f + \
      (blend.weight_b < 0.0f ? -0.5f : 0.5f));
  // Once the fade-in is over, the output scale folds into the level.
  const bool fading = fade_start < 1.0f;
  voices.level = level * (1.0f / 16384.0f) * (fading ? 1.0f : 0.6f * inv_w);
  voices.offset_b = offset_b;
  if (size != kBlockSize) {
    SumAny(voices, stereo, out, aux, size);
  } else if (stereo) {
    SumStereo(voices, out, aux);
  } else {
    SumMono(voices, out, aux);
  }
  if (fading) {
    for (size_t i = 0; i < size; ++i) {
      const float scale = 0.6f * inv_w * fade;
      fade += fade_step;
      out[i] *= scale;  // mono, or left
      aux[i] *= scale;  // mono, or right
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
