// Copyright 1995-2023 Perry R. Cook and Gary P. Scavone.
// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// STK's Shakers -- Perry Cook's PhISEM -- as one Plaits engine.

#include "plaits/dsp/engine2/shakers_engine.h"

#include <algorithm>
#include <cmath>

#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/units.h"
#include "stmlib/utils/random.h"
#include "plaits/build_config.h"
#include "plaits/dsp/oscillator/sine_oscillator.h"

namespace plaits {

using namespace std;
using namespace stmlib;

namespace {

// log2(x) for x > 0, to about 1e-4: the float's exponent plus a quartic in
// its mantissa. With stmlib's Exp2Safe it gives the fractional powers below
// without libm's powf/logf, which the firmware does not link.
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

const float kLog2Of3 = 1.5849625f;

// Exp2Safe, kept out of line: MORPH's scales call it several times per block
// and inlining each copy cost flash for nothing.
__attribute__((noinline)) float Pow2(float x) {
  return Exp2Safe(x);
}


// Measured resonances, transcribed from STK's Shakers.cpp. Frequencies in Hz,
// radii and decays per sample at 44.1 kHz.
const float kMaracaF[] = { 3200.0f };
const float kMaracaR[] = { 0.96f };
const float kMaracaG[] = { 1.0f };

const float kCabasaF[] = { 3000.0f };
const float kCabasaR[] = { 0.7f };
const float kCabasaG[] = { 1.0f };

const float kSekereF[] = { 5500.0f };
const float kSekereR[] = { 0.6f };
const float kSekereG[] = { 1.0f };

const float kTambourineF[] = { 2300.0f, 5600.0f, 8100.0f };
const float kTambourineR[] = { 0.96f, 0.99f, 0.99f };
const float kTambourineG[] = { 0.1f, 0.8f, 1.0f };

const float kSleighF[] = { 2500.0f, 5300.0f, 6500.0f, 8300.0f, 9800.0f };
const float kSleighR[] = { 0.99f, 0.99f, 0.99f, 0.99f, 0.99f };
const float kSleighG[] = { 1.0f, 1.0f, 1.0f, 0.5f, 0.3f };

const float kBambooF[] = { 2800.0f, 2240.0f, 3360.0f };
const float kBambooR[] = { 0.995f, 0.995f, 0.995f };
const float kBambooG[] = { 1.0f, 1.0f, 1.0f };

const float kAngklungF[] = {
    1046.6f, 1174.8f, 1397.0f, 1568.0f, 1760.0f, 2093.3f, 2350.0f };
const float kAngklungR[] = {
    0.996f, 0.996f, 0.996f, 0.996f, 0.996f, 0.996f, 0.996f };
const float kAngklungG[] = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };

const float kCokeCanF[] = { 370.0f, 1025.0f, 1424.0f, 2149.0f, 3596.0f };
const float kCokeCanR[] = { 0.99f, 0.992f, 0.992f, 0.992f, 0.992f };
const float kCokeCanG[] = { 1.0f, 1.8f, 1.8f, 1.8f, 1.8f };

const float kStixF[] = { 5500.0f };
const float kStixR[] = { 0.6f };
const float kStixG[] = { 1.0f };

const float kCrunchF[] = { 800.0f };
const float kCrunchR[] = { 0.95f };
const float kCrunchG[] = { 1.0f };

const float kBigRocksF[] = { 6460.0f };
const float kBigRocksR[] = { 0.932f };
const float kBigRocksG[] = { 1.0f };

const float kLittleRocksF[] = { 9000.0f };
const float kLittleRocksR[] = { 0.843f };
const float kLittleRocksG[] = { 1.0f };

// Mug plus a quarter: four mug modes then three coin modes, which is how
// upstream builds every mug-and-coin variant. The other five coins differ only
// in those last three numbers, so one of them stands for the family.
const float kMugF[] = {
    2123.0f, 4518.0f, 8856.0f, 10753.0f, 1708.0f, 8863.0f, 9045.0f };
const float kMugR[] = {
    0.997f, 0.997f, 0.997f, 0.997f, 0.9995f, 0.9995f, 0.9995f };
const float kMugG[] = { 1.0f, 0.8f, 0.6f, 0.4f, 1.0f, 0.8f, 0.5f };

const float kWaterF[] = { 450.0f, 600.0f, 750.0f };
const float kWaterR[] = { 0.9985f, 0.9985f, 0.9985f };
const float kWaterG[] = { 1.0f, 1.0f, 1.0f };

const float kGuiroF[] = { 2500.0f, 4000.0f };
const float kGuiroR[] = { 0.97f, 0.97f };
const float kGuiroG[] = { 1.0f, 1.0f };

const float kWrenchF[] = { 3200.0f, 8000.0f };
const float kWrenchR[] = { 0.99f, 0.992f };
const float kWrenchG[] = { 1.0f, 1.0f };

enum ShakerMechanism {
  SHAKER_MECHANISM_SHAKE = 0,
  SHAKER_MECHANISM_RATCHET = 1,
  SHAKER_MECHANISM_WATER = 2
};

// The firmware is bare-metal, so libm's powf/logf/cosf cannot link -- they pull
// in __errno (helix_engine.cc carries the full note, and this engine reached a
// flash sweep before anyone tried to link it for the target). Only a log2 is
// missing: Exp2Safe covers exp2 and the sine LUT covers cos. Same minimax
// polynomial helix uses, and the same reason for a polynomial over a rational
// -- VDIV is multi-cycle and not pipelined on this core.
inline float FastLog2(float x) {
  union { float f; uint32_t i; } u = { x };
  const float e = static_cast<float>((u.i >> 23) & 0xFFu) - 127.0f;
  u.i = (u.i & 0x007FFFFFu) | 0x3F800000u;   // mantissa -> [1, 2)
  const float m = u.f;
  return e + (-1.7417939f + (2.8212026f + (-1.4699568f
             + (0.44717955f - 0.056570851f * m) * m) * m) * m);
}

// cos(2*pi*x) from the shared sine LUT. Sine(t) is sin(2*pi*t), so this is
// Sine(x + 0.25). Callers pass f/kSampleRate with f constrained to
// (0, 0.49*kSampleRate], so the argument stays inside (0.25, 0.74] -- Sine is
// only documented safe for a non-negative phase, and a bipolar argument indexes
// lut_sine out of bounds.
inline float CosTwoPi(float x) {
  return Sine(x + 0.25f);
}

// Rate-corrects a per-sample decay or filter radius from 44.1 kHz to 48 kHz so
// its time constant, not its per-sample value, is preserved.
//
// This needs FAR more precision than a pitch conversion does, and that is not
// obvious. The coefficients run to 0.9999, where ln(c) is -1e-4 -- so an
// approximation with 1e-4 of ABSOLUTE error, which is perfectly good for a
// pitch ratio, carries 100% error here and rewrites the decay time of the
// instrument. FastLog2 and the SemitonesToRatio LUT are both in that class;
// using them cost 20-40 dB across the selector and was caught only by
// re-measuring levels.
//
// Both series below are exact where it matters (c near 1, y near 0) and are
// evaluated at most a few times per instrument change, so the extra terms are
// free. ln via atanh: ln(c) = 2*atanh(z), z = (c-1)/(c+1), which for the
// coefficients in this table keeps |z| <= 0.25 and converges fast.
inline float RateCorrect(float coefficient) {
  if (coefficient <= 0.0f) {
    return 0.0f;
  }
  if (coefficient >= 1.0f) {
    return 1.0f;
  }
  const float z = (coefficient - 1.0f) / (coefficient + 1.0f);
  const float z2 = z * z;
  const float ln_c = 2.0f * z *
      (1.0f + z2 * (1.0f / 3.0f + z2 * (0.2f + z2 * (1.0f / 7.0f))));
  const float y = kShakersReferenceRate / kSampleRate * ln_c;
  // exp(y) for y in about [-0.5, 0]; terms to y^6 hold ~1e-6 over that range.
  return 1.0f + y * (1.0f + y * (0.5f + y * (1.0f / 6.0f + y *
      (1.0f / 24.0f + y * (1.0f / 120.0f + y * (1.0f / 720.0f))))));
}

inline float Noise() {
  return 2.0f * Random::GetFloat() - 1.0f;
}

}  // namespace

const ShakerPreset kShakerPresets[kShakersNumInstruments] = {
  //                        n  freq          radii         gains       objects  sysdec  snddec  gain  dscale vary  mask  b0     b1     b2    mech                       ratchet  makeup
  { "Maraca",               1, kMaracaF,      kMaracaR,      kMaracaG,      25.0f, 0.999f,  0.95f,  4.0f, 0.97f, 0.0f,  0x00, 1.0f, -1.0f,  0.0f, SHAKER_MECHANISM_SHAKE,   0.0f, 1.788f },
  { "Cabasa",               1, kCabasaF,      kCabasaR,      kCabasaG,     512.0f, 0.997f,  0.96f,  8.0f, 0.97f, 0.0f,  0x00, 1.0f, -1.0f,  0.0f, SHAKER_MECHANISM_SHAKE,   0.0f, 0.248f },
  { "Sekere",               1, kSekereF,      kSekereR,      kSekereG,      64.0f, 0.999f,  0.96f,  4.0f, 0.94f, 0.0f,  0x00, 1.0f,  0.0f, -1.0f, SHAKER_MECHANISM_SHAKE,   0.0f, 0.237f },
  { "Tambourine",           3, kTambourineF,  kTambourineR,  kTambourineG,  32.0f, 0.9985f, 0.95f,  1.0f, 0.95f, 0.05f, 0x06, 1.0f,  0.0f, -1.0f, SHAKER_MECHANISM_SHAKE,   0.0f, 6.705f },
  { "Sleigh bells",         5, kSleighF,      kSleighR,      kSleighG,      32.0f, 0.9994f, 0.97f,  1.0f, 0.9f,  0.03f, 0x1f, 1.0f,  0.0f, -1.0f, SHAKER_MECHANISM_SHAKE,   0.0f, 2.564f },
  { "Bamboo chimes",        3, kBambooF,      kBambooR,      kBambooG,       1.2f, 0.9999f, 0.9f,   0.4f, 0.7f,  0.2f,  0x07, 1.0f,  0.0f,  0.0f, SHAKER_MECHANISM_SHAKE,   0.0f, 8.183f },
  { "Angklung",             7, kAngklungF,    kAngklungR,    kAngklungG,     1.2f, 0.9999f, 0.95f,  0.5f, 0.7f,  0.0f,  0x00, 1.0f,  0.0f, -1.0f, SHAKER_MECHANISM_SHAKE,   0.0f, 9.049f },
  { "Coke can",             5, kCokeCanF,     kCokeCanR,     kCokeCanG,     48.0f, 0.999f,  0.97f,  0.5f, 0.95f, 0.0f,  0x00, 1.0f,  0.0f, -1.0f, SHAKER_MECHANISM_SHAKE,   0.0f, 2.654f },
  { "Sticks",               1, kStixF,        kStixR,        kStixG,         2.0f, 0.998f,  0.96f,  6.0f, 0.96f, 0.0f,  0x00, 1.0f,  0.0f, -1.0f, SHAKER_MECHANISM_SHAKE,   0.0f, 0.493f },
  { "Crunch",               1, kCrunchF,      kCrunchR,      kCrunchG,       7.0f, 0.99806f,0.95f,  4.0f, 0.96f, 0.0f,  0x00, 1.0f, -1.0f,  0.0f, SHAKER_MECHANISM_SHAKE,   0.0f, 2.33f },
  { "Big rocks",            1, kBigRocksF,    kBigRocksR,    kBigRocksG,    23.0f, 0.9965f, 0.98f,  4.0f, 0.95f, 0.11f, 0x01, 1.0f,  0.0f, -1.0f, SHAKER_MECHANISM_SHAKE,   0.0f, 0.991f },
  { "Little rocks",         1, kLittleRocksF, kLittleRocksR, kLittleRocksG,1600.0f,0.99586f,0.98f,  4.0f, 0.95f, 0.18f, 0x01, 1.0f,  0.0f, -1.0f, SHAKER_MECHANISM_SHAKE,   0.0f, 0.843f },
  { "Coins in a mug",       7, kMugF,         kMugR,         kMugG,          3.0f, 0.9995f, 0.97f,  0.8f, 0.95f, 0.0f,  0x00, 1.0f,  0.0f, -1.0f, SHAKER_MECHANISM_SHAKE,   0.0f, 10.062f },
  { "Water drops",          3, kWaterF,       kWaterR,       kWaterG,       10.0f, 0.996f,  0.95f,  1.0f, 0.8f,  0.0f,  0x00,-1.0f,  0.0f,  1.0f, SHAKER_MECHANISM_WATER,   0.0f, 50.0f },
  { "Guiro",                2, kGuiroF,       kGuiroR,       kGuiroG,      128.0f, 0.999f,  0.95f,  0.4f, 0.95f, 0.0f,  0x00, 1.0f,  0.0f, -1.0f, SHAKER_MECHANISM_RATCHET, kShakersGuiroRatchetDelta, 9.51f },
  { "Wrench",               2, kWrenchF,      kWrenchR,      kWrenchG,     128.0f, 0.999f,  0.95f,  0.4f, 0.95f, 0.0f,  0x00, 1.0f,  0.0f, -1.0f, SHAKER_MECHANISM_RATCHET, kShakersWrenchRatchetDelta, 17.74f },
};

void ShakersEngine::Init(BufferAllocator* allocator) {
  (void) allocator;
  instrument_ = -1;
  note_ratio_ = 1.0f;
  Reset();
}

void ShakersEngine::Reset() {
  shake_energy_ = 0.0f;
  sound_level_ = 0.0f;
  sound_level_left_ = 0.0f;
  sound_level_right_ = 0.0f;
  eq_x1_right_ = 0.0f;
  eq_x2_right_ = 0.0f;
  ratchet_count_ = 0.0f;
  ratchet_delta_ = kShakersGuiroRatchetDelta;
  eq_x1_ = 0.0f;
  eq_x2_ = 0.0f;
  for (int i = 0; i < kShakersMaxResonances; ++i) {
    y1_[i] = 0.0f;
    y2_[i] = 0.0f;
    y1_right_[i] = 0.0f;
    y2_right_[i] = 0.0f;
  }
  pan_state_ = 0x2545f491u;
  const int instrument = instrument_ < 0 ? 0 : instrument_;
  instrument_ = -1;
  SetInstrument(instrument);
}

void ShakersEngine::SetInstrument(int instrument) {
  if (instrument == instrument_) {
    return;
  }
  instrument_ = instrument;
  const ShakerPreset& p = kShakerPresets[instrument];

  for (int i = 0; i < p.num_resonances; ++i) {
    frequency_[i] = p.frequencies[i];
    radius_[i] = RateCorrect(p.radii[i]);
    // Upstream's resonators are all-pole with a numerator of 1, so their peak
    // gain is about 1/(1-r^2) -- which runs from 1.6 for a sekere's r=0.6 to
    // 125 for an angklung's r=0.996. Cook's per-instrument gains only partly
    // offset that (the product still spans 6 to 62), because STK expects a
    // master gain downstream and his own commented-out debug line in `tick`
    // is a check for output exceeding 1.0. Normalising each resonator to unit
    // peak here is what lets the sixteen instruments sit at comparable levels
    // on one engine, and it leaves each instrument's gain meaning what it
    // reads as: its intended loudness.
    normalization_[i] = 1.0f - radius_[i] * radius_[i];
    gain_[i] = p.gains[i];
    y1_[i] = 0.0f;
    y2_[i] = 0.0f;
    water_frequency_[i] = p.frequencies[i];
  }
  // A water drop starts silent and is born by the mechanism.
  if (p.mechanism == SHAKER_MECHANISM_WATER) {
    for (int i = 0; i < p.num_resonances; ++i) {
      gain_[i] = 0.0f;
    }
  }
  shake_energy_ = 0.0f;
  sound_level_ = 0.0f;
  sound_level_left_ = 0.0f;
  sound_level_right_ = 0.0f;
  eq_x1_right_ = 0.0f;
  eq_x2_right_ = 0.0f;
  ratchet_count_ = 0.0f;
  ratchet_delta_ = p.ratchet_delta;
  eq_x1_ = 0.0f;
  eq_x2_ = 0.0f;
}

void ShakersEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  // PhISEM carries its own energy envelope; a second one from the LPG would
  // swallow the decay that identifies the instrument.
  *already_enveloped = true;

  int instrument = static_cast<int>(
      parameters.harmonics * kShakersNumInstruments);
  CONSTRAIN(instrument, 0, kShakersNumInstruments - 1);
  SetInstrument(instrument);

  const ShakerPreset& p = kShakerPresets[instrument];

  // TWIST is upstream's object-count control verbatim, and its own mapping
  // already puts the measured value at the detent: at 0.5 this is baseObjects.
  num_objects_ = 2.0f * parameters.twist * p.num_objects + 1.1f;
  // ln(x) = log2(x) * ln(2)
  current_gain_ = FastLog2(num_objects_) * 0.69314718f * p.gain /
      num_objects_;
  // 48 kHz gives 8.8% more chances per second for a collision than the rate
  // these counts were tuned at, so the threshold is scaled to hold the
  // real-time density.
  const float object_threshold = num_objects_ *
      (kShakersReferenceRate / kSampleRate);

  // MORPH is upstream's decay control, likewise centred on the measured value.
  // It sweeps the shaking energy's time constant on a log scale: the CW half
  // reaches upstream's longest setting evenly (a linear sweep of the
  // coefficient moved the time constant ~2x over the whole CCW half and up
  // to ~30x in the last few percent of the CW half), the CCW half reaches
  // the square root of that span below noon (at least 3x), and noon is the
  // measured value exactly. While the instrument is being shaken, the energy
  // put in is scaled by the same factor, so the shaking itself stays as loud
  // at every setting and MORPH sets how long the rattle carries on after the
  // shaking stops (Palette screen review, 2026-11-29).
  const float base_decay = RateCorrect(p.system_decay);
  const float decay_x = 2.0f * parameters.morph - 1.0f;
  float inject_scale = 1.0f;
  float ratchet_teeth = 8.0f;
  float drop_scale = 1.0f;
  float click_scale = 1.0f;
  system_decay_ = base_decay;
  if (decay_x != 0.0f) {
    const float tau_base = 1.0f / (1.0f - base_decay);
    float decay_max = base_decay + p.decay_scale * (1.0f - base_decay);
    CONSTRAIN(decay_max, 0.0f, 0.99999f);
    const float span_hi = (1.0f - base_decay) / (1.0f - decay_max);
    float span_lo = Sqrt(span_hi);
    if (span_lo < 3.0f) {
      span_lo = 3.0f;
    }
    const float tau = tau_base * Pow2(
        decay_x * Log2Approx(decay_x > 0.0f ? span_hi : span_lo));
    inject_scale = tau_base / tau;
    system_decay_ = 1.0f - 1.0f / tau;
    // The ratchets (guiro, wrench) ignore the shaking decay: for them MORPH
    // sets how many teeth one strike scrapes, 2 to 32 around upstream's 8.
    ratchet_teeth = 8.0f * Pow2(2.0f * decay_x);
    // Water: MORPH also sets how long each drop rings, a third to three
    // times the measured ring.
    drop_scale = Pow2(-kLog2Of3 * decay_x);
  }
  CONSTRAIN(system_decay_, 0.0f, 0.99999f);
  float sound_decay = RateCorrect(p.sound_decay);
  // For the ratchets MORPH also sets how long each tooth's click rings, from
  // dry ticks to ringing clicks (an eighth to eight times the measured
  // ring), with each click's level eased to hold their loudness.
  if (p.mechanism == SHAKER_MECHANISM_RATCHET && decay_x != 0.0f) {
    const float tau_s = 1.0f / (1.0f - sound_decay) *
        Pow2(3.0f * decay_x);
    sound_decay = 1.0f - 1.0f / tau_s;
    click_scale = Pow2(-2.25f * decay_x);
  }
  // Water's drops share one effective radius between the resonators' own
  // ring and each drop's gain, with each drop's level held as it lengthens.
  const bool water_scaled = p.mechanism == SHAKER_MECHANISM_WATER &&
      drop_scale != 1.0f;
  float radius[kShakersMaxResonances];
  float normalization[kShakersMaxResonances];
  for (int k = 0; k < p.num_resonances; ++k) {
    radius[k] = radius_[k];
    normalization[k] = normalization_[k];
  }
  if (water_scaled) {
    // drop_scale is 3^-decay_x, so its power is a power of 3.
    const float level = Pow2(-kLog2Of3 * decay_x *
        (drop_scale > 1.0f ? 0.63f : 1.15f));
    for (int k = 0; k < p.num_resonances; ++k) {
      radius[k] = 1.0f - (1.0f - radius_[k]) * drop_scale;
      normalization[k] *= level;
    }
  }

  // The note transposes every resonance. Retuning per block rather than per
  // collision is what makes this affordable.
  note_ratio_ = SemitonesToRatio(parameters.note - kShakersReferenceNote);
  for (int i = 0; i < p.num_resonances; ++i) {
    float f = frequency_[i] * note_ratio_;
    CONSTRAIN(f, 1.0f, 0.49f * kSampleRate);
    a1_[i] = -2.0f * radius[i] * CosTwoPi(f / kSampleRate);
    a2_[i] = radius[i] * radius[i];
  }
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
  const float base_note_frequency = NoteToFrequency(parameters.note);
#endif

  // TIMBRE is how hard it is being shaken. Upstream injects energy from a MIDI
  // controller; here the knob injects continuously so the engine drones with
  // TRIG unpatched, and a rising edge is a single hard shake.
  //
  // The continuous injection is gated the way every other sustaining engine
  // here gates its excitation (see ReedPipeEngine's `blowing`): a hand is on
  // the instrument when nothing is patched to TRIG, or when a patched gate is
  // high. Without this the drone runs underneath a patched trigger and buries
  // the one-shot -- a struck shaker is exactly what TRIG should give, and for
  // sparse instruments like sleigh bells or a coke can it is the useful voice.
  const bool shaking = parameters.trigger & \
      (TRIGGER_HIGH | TRIGGER_UNPATCHED);
  // Instruments that hold their energy long reach the ceiling well before the
  // top of the knob; for them full scale is the rate that just reaches it.
  const float full_rate = min(0.02f, 10.0f * (1.0f - system_decay_) /
      max(inject_scale * system_decay_, 1.0e-6f));
  const float shake_rate = shaking
      ? parameters.timbre * parameters.timbre * full_rate
      : 0.0f;
  if (parameters.trigger & TRIGGER_RISING_EDGE) {
    if (p.mechanism == SHAKER_MECHANISM_RATCHET) {
      ratchet_count_ += ratchet_teeth;
      ratchet_delta_ = p.ratchet_delta * (1.0f + 8.0f * parameters.timbre);
    } else {
      shake_energy_ = kShakersMaxShake;
    }
  }

  // Stereo: every collision lands somewhere of its own across the image, as
  // if each bead struck a different part of the shell. The mono collision
  // train is accumulated exactly as before (it is what mono_aux carries); two
  // more sound levels take each collision's share for left and right and
  // excite a second, identically tuned resonator bank. Positions come from a
  // private generator so the shared Random stream -- and with it the mono
  // render -- is untouched.
  const bool stereo = PLAITS_STEREO_SHAKERS && parameters.stereo;

  for (size_t i = 0; i < size; ++i) {
    float input = 0.0f;
    float input_left = 0.0f;
    float input_right = 0.0f;
    float sample_note_ratio = note_ratio_;
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    if (parameters.frequency_offset) {
      float modulated_frequency =
          base_note_frequency + parameters.frequency_offset[i];
      if (modulated_frequency < 1.0e-7f) {
        modulated_frequency = 1.0e-7f;
      }
      sample_note_ratio *= modulated_frequency / base_note_frequency;
      for (int k = 0; k < p.num_resonances; ++k) {
        const float centre = p.mechanism == SHAKER_MECHANISM_WATER &&
            gain_[k] > 0.0f ? water_frequency_[k] : frequency_[k];
        float f = centre * sample_note_ratio;
        CONSTRAIN(f, 1.0f, 0.49f * kSampleRate);
        a1_[k] = -2.0f * radius[k] * CosTwoPi(f / kSampleRate);
      }
    }
#endif

    if (p.mechanism == SHAKER_MECHANISM_RATCHET) {
      // A ratchet ramps its energy down per tooth and resets, which is the
      // rasp; it does not decay away like a shaken instrument.
      if (shake_rate > 0.0f && ratchet_count_ < 1.0f) {
        ratchet_count_ = 1.0f;
        ratchet_delta_ = p.ratchet_delta * (1.0f + 8.0f * parameters.timbre);
      }
      if (ratchet_count_ > 0.0f) {
        shake_energy_ -= ratchet_delta_ + 0.002f * shake_energy_;
        if (shake_energy_ < 0.0f) {
          shake_energy_ = 1.0f;
          ratchet_count_ -= 1.0f;
        }
        if (Random::GetFloat() * 1024.0f < object_threshold) {
          const float click = shake_energy_ * shake_energy_ * click_scale;
          sound_level_ += click;
          if (stereo) {
            Collide(click);
          }
        }
        const float noise = Noise();
        input = sound_level_ * noise * shake_energy_;
        input_left = sound_level_left_ * noise * shake_energy_;
        input_right = sound_level_right_ * noise * shake_energy_;
      }
    } else {
      shake_energy_ += shake_rate * kShakersMaxShake * 0.1f * inject_scale;
      if (shake_energy_ > kShakersMaxShake) {
        shake_energy_ = kShakersMaxShake;
      }
      if (shake_energy_ < kShakersMinEnergy) {
        shake_energy_ = 0.0f;
      }
      shake_energy_ *= system_decay_;

      if (p.mechanism == SHAKER_MECHANISM_WATER) {
        // Each drop is born into whichever resonator has fully decayed, tuned
        // around the middle resonance and then swept upward as it rings.
        if (Random::GetFloat() * 32767.0f < object_threshold) {
          sound_level_ = shake_energy_;
          if (stereo) {
            sound_level_left_ = 0.0f;
            sound_level_right_ = 0.0f;
            Collide(shake_energy_);
          }
          const int j = static_cast<int>(Random::GetFloat() * 3.0f) % 3;
          for (int k = 0; k < 3; ++k) {
            const int slot = (j + k) % 3;
            if (gain_[slot] == 0.0f) {
              const float centre = p.frequencies[1] *
                  (0.75f + 0.25f * float(slot) + 0.25f * Noise());
              water_frequency_[slot] = centre;
              gain_[slot] = fabsf(Noise());
              break;
            }
          }
        }
        for (int k = 0; k < p.num_resonances; ++k) {
          gain_[k] *= radius[k];
          if (gain_[k] > 0.001f) {
            water_frequency_[k] *= kShakersWaterFreqSweep;
            float f = water_frequency_[k] * sample_note_ratio;
            CONSTRAIN(f, 1.0f, 0.49f * kSampleRate);
            a1_[k] = -2.0f * radius[k] *
                CosTwoPi(f / kSampleRate);
          } else {
            gain_[k] = 0.0f;
          }
        }
        input = sound_level_;
        input_left = sound_level_left_;
        input_right = sound_level_right_;
      } else if (Random::GetFloat() * 1024.0f < object_threshold) {
        sound_level_ += shake_energy_;
        input = sound_level_;
        if (stereo) {
          Collide(shake_energy_);
        }
        input_left = sound_level_left_;
        input_right = sound_level_right_;
        // Instruments whose colliding objects are themselves resonant --
        // timbrels, bells, bamboo, gravel -- jitter their resonances on each
        // collision, which is what stops them sounding like one struck object.
        if (p.vary_factor > 0.0f) {
          for (int k = 0; k < p.num_resonances; ++k) {
            if (p.vary_mask & (1 << k)) {
              float f = frequency_[k] * sample_note_ratio *
                  (1.0f + p.vary_factor * Noise());
              CONSTRAIN(f, 1.0f, 0.49f * kSampleRate);
              a1_[k] = -2.0f * radius[k] *
                  CosTwoPi(f / kSampleRate);
            }
          }
        }
      }
    }

    sound_level_ *= sound_decay;

    // AUX carries the bare collision train before any resonance -- the impact
    // layer, useful under a different body or as a trigger source. Scaled by
    // the same object gain that feeds the resonators, because a dense
    // instrument's sound level accumulates well past 1.0 on its own.
    const float collisions = SoftClip(input * current_gain_ * p.makeup);
    if (stereo) {
      sound_level_left_ *= sound_decay;
      sound_level_right_ *= sound_decay;
      if (parameters.mono_aux) {
        parameters.mono_aux[i] = collisions;
      }
      float summed_right = 0.0f;
      for (int k = 0; k < p.num_resonances; ++k) {
        const float y = input_right * gain_[k] * current_gain_ *
            normalization[k] - a1_[k] * y1_right_[k] - a2_[k] * y2_right_[k];
        y2_right_[k] = y1_right_[k];
        y1_right_[k] = y;
        summed_right += y;
      }
      const float equalized_right = (p.eq_b0 * summed_right +
          p.eq_b1 * eq_x1_right_ + p.eq_b2 * eq_x2_right_) * p.makeup;
      eq_x2_right_ = eq_x1_right_;
      eq_x1_right_ = summed_right;
      aux[i] = SoftClip(equalized_right);
      // The left channel takes the main bank below, driven by its own share.
      input = input_left;
    } else {
      aux[i] = collisions;
    }

    float summed = 0.0f;
    for (int k = 0; k < p.num_resonances; ++k) {
      const float y = input * gain_[k] * current_gain_ * normalization[k]
          - a1_[k] * y1_[k] - a2_[k] * y2_[k];
      y2_[k] = y1_[k];
      y1_[k] = y;
      summed += y;
    }

    // The equalizer is where the zeros live. Upstream's three numerator sets
    // are (1, -1, 0), (1, 0, -1) and (-1, 0, 1) -- a one-sample difference, a
    // two-sample difference, and its inversion -- and they are a large part of
    // why a cabasa is dry and a coke can is not.
    const float equalized = (p.eq_b0 * summed + p.eq_b1 * eq_x1_ +
        p.eq_b2 * eq_x2_) * p.makeup;
    eq_x2_ = eq_x1_;
    eq_x1_ = summed;

    // The equalizer's two-sample difference can add 6 dB on its own, and a
    // hard-shaken dense instrument stacks several resonators in phase.
    out[i] = SoftClip(equalized);
  }
}

}  // namespace plaits
