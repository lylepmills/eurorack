// Copyright 2012 Olivier Gillet.
// Copyright 2015 Tim Churches.
// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Bees-in-the-Trees' four BYTEBEAT models merged into one slot, extended to
// sixteen expressions with a bit-wise crossfade between neighbours (MORPH).
//
//  - A NOON DETENT on Term A and Term B for the twelve classics: the middle
//    8% of the knob's travel (0.46..0.54) holds the original constant, and
//    the rest of the travel is spread over what remains, so the original is
//    easy to land on and nothing outside the detent is lost.
//  - GAIN MAKE-UP for Mask width: wider than 8 bits, most expressions' values
//    fill only the low bits of the mask and the level falls (about 20 dB at
//    12 bits for some). A slow loudness follower compares the wide reading
//    with the same value read at 8 bits and lifts the level back to the
//    8-bit loudness, never by more than the bits the widening cost
//    (2^(width-8)), so an expression that does fill the wider mask is left
//    alone. Until a mask wider than 8 bits has been heard the gain is 1.

#include "plaits/dsp/engine2/bytebeat_engine.h"

#include "plaits/build_config.h"

#include <algorithm>

#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/units.h"

namespace plaits {

using namespace std;
using namespace stmlib;

namespace {

// SIXTEEN EXPRESSIONS. 0-3 are Tim Churches'
// DigitalOscillator::RenderBytebeat0..3, verbatim. 4-15 are widely reproduced
// classics from viznut's 2011 countercomplex posts ("Algorithmic symphonies
// from one line of code"), credited as in viznut's "Collection of oneliner
// music formulas" (2011-10-18), checked 2026-11-29. In each classic, two of its constants
// become Term A and Term B, and the knobs' noon gives back the original.
// The arithmetic is unsigned 32-bit and wraps, as on the STM32F1.
const int kNumExpressions = 16;

// Out of line: inlined at its four call sites the sixteen-way switch costs
// about 3 KB of flash, against one call per evaluation.
__attribute__((noinline)) uint32_t Bytebeat(
    int e, uint32_t t, uint32_t a, uint32_t b) {
  switch (e) {
    case 0:  // royal-paw.com ("atmospheric, hopeful")
      return ((t * 3) & (t >> 10)) | ((t * a) & (t >> 10))
          | ((t * 10) & ((t >> 8) * b) & 128);
    case 1:  // stephth
      return ((t * a) & (t >> 4)) | ((t * 5) & (t >> 7)) | ((t * b) & (t >> 10));
    case 2:  // reddit r/bytebeat
      return ((t >> a) & t) * (t >> b);
    case 3:  // xifeng.weebly.com; b is 1..127 (upstream divided by zero at 0)
      return ((((((t >> a) | t) | (t >> a)) * 10) & ((5 * t) | (t >> 10)))
          | (t ^ (t % b)));
    case 4:  // viznut
      return t * (((t >> 12) | (t >> 8)) & (a & (t >> b)));
    case 5:  // tejeez
      return (t * ((t >> a) | (t >> b))) >> (t >> 16);
    case 6:  // visy
      return t * (((t >> 9) | (t >> 13)) & (a & (t >> b)));
    case 7:  // tejeez
      return t * (((t >> 11) & (t >> 8)) & (a & (t >> b)));
    case 8:  // red-
      return ((t | ((t >> a) | (t >> 7))) * t) & ((t >> b) | (t >> 9));
    case 9:  // miiro
      return ((t * a) & (t >> 7)) | ((t * b) & ((t * 4) >> 10));
    case 10:  // viznut, xpansive, varjohukka
      return (((t >> 7) | t | (t >> 6)) * a) + (b * ((t & (t >> 13)) | (t >> 6)));
    case 11:  // xpansive
      return ((t * ((t >> 8) | (t >> 9))) & a & (t >> 8))
          ^ ((t & (t >> b)) | (t >> 6));
    case 12:  // viznut
      return ((t * a) & (t >> 7)) | ((t * b) & (t >> 10));
    case 13:  // krcko
      return (t & (t >> a)) * ((t >> 4) | (t >> b));
    case 14:  // blueberry
      return t * ((((t >> a) ^ ((t >> a) - 1)) ^ 1) % b);
    default:  // droid; b >= 1, -t wraps as unsigned
      return ((t >> a) & 1) ? (t >> b) : ((0u - t) >> 4);
  }
}

// Each expression's two terms. Churches' four keep his linear knob ranges
// (truncating, as upstream); the classics map the knob through their original
// constant at noon, and every shift stays below 32.
struct TermRange { uint8_t lo, mid, hi; bool linear; };
struct ExpressionTerms { TermRange a, b; };
const ExpressionTerms kTerms[kNumExpressions] = {
  { { 0, 0, 63, true }, { 0, 0, 15, true } },
  { { 0, 0, 15, true }, { 0, 0, 15, true } },
  { { 0, 0, 15, true }, { 0, 0, 15, true } },
  { { 0, 0, 15, true }, { 1, 0, 127, true } },
  { { 1, 63, 127, false }, { 1, 4, 8, false } },
  { { 1, 5, 12, false }, { 1, 8, 14, false } },
  { { 1, 25, 63, false }, { 1, 6, 10, false } },
  { { 1, 123, 255, false }, { 1, 3, 8, false } },
  { { 1, 9, 14, false }, { 1, 11, 14, false } },
  { { 1, 5, 16, false }, { 1, 3, 16, false } },
  { { 1, 10, 31, false }, { 1, 4, 15, false } },
  { { 1, 46, 127, false }, { 1, 13, 16, false } },
  { { 1, 5, 16, false }, { 1, 3, 16, false } },
  { { 1, 12, 20, false }, { 1, 8, 16, false } },
  { { 1, 9, 16, false }, { 1, 13, 31, false } },
  { { 1, 6, 14, false }, { 1, 5, 12, false } },
};

// The noon detent: 0.46..0.54 reads as 0.5, the travel either side is
// stretched to cover the rest. Only for the classics (non-linear terms).
const float kDetent = 0.04f;
inline float Detent(float knob) {
  if (knob < 0.5f - kDetent) return knob / (0.5f - kDetent) * 0.5f;
  if (knob > 0.5f + kDetent) return 0.5f + (knob - 0.5f - kDetent) / (0.5f - kDetent) * 0.5f;
  return 0.5f;
}

inline uint32_t TermValue(const TermRange& r, float knob) {
  if (!r.linear) knob = Detent(knob);
  if (r.linear) {
    return r.lo + static_cast<uint32_t>(knob * static_cast<float>(r.hi - r.lo));
  }
  const float v = knob < 0.5f
      ? r.lo + (r.mid - r.lo) * 2.0f * knob
      : r.mid + (r.hi - r.mid) * (2.0f * knob - 1.0f);
  return static_cast<uint32_t>(v + 0.5f);
}

// Braids read the low byte as a signed 8-bit sample: `(expr & 0xFF) << 8`
// stored into an int16 wraps everything from 128 up into the negative half.
// Generalised to `width` bits, that is a two's-complement read of the low
// `width` bits, normalised by half the range. At width == 8 this is bit-exact
// with the original.
inline float MaskedSample(uint32_t value, int width) {
  const uint32_t span = 1u << width;
  const uint32_t half = span >> 1;
  const uint32_t masked = value & (span - 1u);
  const int32_t centred = masked >= half
      ? static_cast<int32_t>(masked) - static_cast<int32_t>(span)
      : static_cast<int32_t>(masked);
  return static_cast<float>(centred) / static_cast<float>(half);
}

}  // namespace

void BytebeatEngine::Init(BufferAllocator* allocator) {
  (void) allocator;
  Reset();
}

void BytebeatEngine::Reset() {
  tick_phase_ = 0.0f;
  aux_tick_phase_ = 0.0f;
  t_ = kBytebeatRestartTick;
  aux_t_ = kBytebeatRestartTick;
  dc_in_ = 0.0f;
  dc_out_ = 0.0f;
  dc_aux_in_ = 0.0f;
  dc_aux_out_ = 0.0f;
  dc_right_in_ = 0.0f;
  dc_right_out_ = 0.0f;
  ms_wide_ = 0.0f;
  ms_ref_ = 0.0f;
  makeup_gain_ = 1.0f;
}

void BytebeatEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  *already_enveloped = false;

  if (parameters.trigger & TRIGGER_RISING_EDGE) {
    // Only the stream restarts; the DC blocker keeps its state so a retrigger
    // does not punch a step through it.
    tick_phase_ = 0.0f;
    aux_tick_phase_ = 0.0f;
    t_ = kBytebeatRestartTick;
    aux_t_ = kBytebeatRestartTick;
  }

  // MORPH sweeps the sixteen expressions continuously. Between neighbours it
  // is a BIT-WISE crossfade, not an audio one: the next expression takes over
  // the masked sample from its top bit down, one bit at a time, so the coarse
  // shape changes first and the result is still a pure integer bytebeat.
  const float position = parameters.morph * static_cast<float>(kNumExpressions - 1);
  int e0 = static_cast<int>(position);
  CONSTRAIN(e0, 0, kNumExpressions - 2);
  const float fraction = position - static_cast<float>(e0);
  const int e1 = e0 + 1;
  const uint32_t a0 = TermValue(kTerms[e0].a, parameters.harmonics);
  const uint32_t b0 = TermValue(kTerms[e0].b, parameters.timbre);
  const uint32_t a1 = TermValue(kTerms[e1].a, parameters.harmonics);
  const uint32_t b1 = TermValue(kTerms[e1].b, parameters.timbre);

  int width = static_cast<int>(ApplyTwist(8.0f, 2.0f, 12.0f, parameters.twist));
  CONSTRAIN(width, 2, 12);
  int handed = static_cast<int>(fraction * static_cast<float>(width) + 0.5f);
  CONSTRAIN(handed, 0, width);
  const uint32_t span_mask = (1u << width) - 1u;
  const uint32_t top_mask = handed >= width ? span_mask
      : (((1u << handed) - 1u) << (width - handed));

  // The make-up's ceiling: the level the widening can have cost.
  const float max_gain = width > 8 ? static_cast<float>(1u << (width - 8)) : 1.0f;
  // The follower's target, once a block (a square root per sample would be
  // wasted on a gain smoothed over ~50 ms). Before the followers have heard
  // anything, no lift (never a jump).
  float target = ms_wide_ > 1e-7f ? Sqrt(ms_ref_ / ms_wide_) : 1.0f;
  CONSTRAIN(target, 1.0f, max_gain);

  const float f0 = NoteToFrequency(parameters.note);
  const float tick_increment = f0 * kBytebeatTicksPerCycle;
  const float aux_tick_increment = tick_increment * kBytebeatAuxRatio;

  // Stereo: the right channel reads the same stream a quarter cycle ahead,
  // so the two channels stay locked to one pattern but sit in quadrature at
  // the note. The half-rate stream moves to mono_aux.
  const bool stereo = PLAITS_STEREO_BYTEBEAT && parameters.stereo;
  float* mono_aux = parameters.mono_aux;
  // In stereo the half-rate stream feeds only mono_aux, which a two-jack host
  // (the Plaits firmware) never passes, so it is not computed there: a third
  // of the formula work. Its DC blocker keeps its state until it is needed.
  const bool half_rate = !stereo || mono_aux;

  for (size_t i = 0; i < size; ++i) {
    float main_increment = tick_increment;
    float secondary_increment = aux_tick_increment;
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    if (parameters.frequency_offset) {
      float modulated_frequency = f0 + parameters.frequency_offset[i];
      CONSTRAIN(modulated_frequency, PLAITS_BUILD_EXTENDED_TZFM ? -0.25f : 0.0f, 0.25f);
      main_increment = modulated_frequency * kBytebeatTicksPerCycle;
      secondary_increment = main_increment * kBytebeatAuxRatio;
    }
#endif
    // Fractional tick advance. Below 1.0 this holds the previous value -- the
    // zero-order hold that gives a bytebeat its stair-stepped character -- and
    // above it, ticks are skipped.
#if PLAITS_BUILD_EXTENDED_TZFM
    if (parameters.frequency_offset) {
      t_ += static_cast<uint32_t>(TzfmClock(main_increment, &tick_phase_));
      aux_t_ += static_cast<uint32_t>(TzfmClock(secondary_increment, &aux_tick_phase_));
    } else
#endif
    {
    tick_phase_ += main_increment;
    while (tick_phase_ >= 1.0f) {
      tick_phase_ -= 1.0f;
      ++t_;
    }
    aux_tick_phase_ += secondary_increment;
    while (aux_tick_phase_ >= 1.0f) {
      aux_tick_phase_ -= 1.0f;
      ++aux_t_;
    }
    }

    const uint32_t v = (Bytebeat(e1, t_, a1, b1) & top_mask)
        | (Bytebeat(e0, t_, a0, b0) & ~top_mask);
    float sample = MaskedSample(v, width);
    // Loudness follower: the mean square of this sample and of the same
    // value read at 8 bits (the reference loudness), each over ~0.3 s; the
    // gain is the ratio of their roots, held between 1 and max_gain and
    // smoothed over ~50 ms so it never pumps. At 8 bits and below max_gain
    // is 1, so nothing changes there.
    if (max_gain > 1.0f) {
      const float r8 = MaskedSample(v, 8);
      ms_wide_ += (sample * sample - ms_wide_) * 0.00007f;
      ms_ref_ += (r8 * r8 - ms_ref_) * 0.00007f;
    }
    if (makeup_gain_ != 1.0f || target != 1.0f) {
      makeup_gain_ += (target - makeup_gain_) * 0.0004f;
      // Land exactly on 1 once back, so an 8-bit mask is untouched again.
      if (target == 1.0f && makeup_gain_ < 1.0001f) makeup_gain_ = 1.0f;
      sample *= makeup_gain_;
    }

    dc_out_ = sample - dc_in_ + kBytebeatDcPole * dc_out_;
    dc_in_ = sample;
    out[i] = dc_out_;

    // The second and third streams are read after the main one's make-up
    // update. Bytebeat() is a pure function of its tick, and when the make-up
    // is idle makeup_gain_ is exactly 1, so scaling by it then is exact.
    if (half_rate) {
      const uint32_t aux_v = (Bytebeat(e1, aux_t_, a1, b1) & top_mask)
          | (Bytebeat(e0, aux_t_, a0, b0) & ~top_mask);
      const float aux_sample = MaskedSample(aux_v, width) * makeup_gain_;
      dc_aux_out_ = aux_sample - dc_aux_in_ + kBytebeatDcPole * dc_aux_out_;
      dc_aux_in_ = aux_sample;
      if (stereo) {
        mono_aux[i] = dc_aux_out_;
      } else {
        aux[i] = dc_aux_out_;
      }
    }
    if (stereo) {
      const uint32_t right_t = t_ + kBytebeatStereoOffset;
      const uint32_t right_v = (Bytebeat(e1, right_t, a1, b1) & top_mask)
          | (Bytebeat(e0, right_t, a0, b0) & ~top_mask);
      const float right_sample = MaskedSample(right_v, width) * makeup_gain_;
      dc_right_out_ = right_sample - dc_right_in_ +
          kBytebeatDcPole * dc_right_out_;
      dc_right_in_ = right_sample;
      aux[i] = dc_right_out_;
    }
  }
}

}  // namespace plaits
