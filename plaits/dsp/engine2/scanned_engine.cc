// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Scanned synthesis engine.

#include "plaits/dsp/engine2/scanned_engine.h"

#include <algorithm>
#include <cmath>

#include "plaits/build_config.h"
#include "plaits/dsp/oscillator/sine_oscillator.h"
#include "plaits/dsp/oscillator/wave_scroll.h"
#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/units.h"
#include "stmlib/utils/random.h"

namespace plaits {

using namespace std;
using namespace stmlib;

namespace {

// A raised-cosine bump at x, the fraction of the ring from its centre (the
// bump wraps around the ring), half-width width_fraction.
inline float Bump(float x, float width_fraction) {
  const float d = min(x, 1.0f - x);
  return d < width_fraction
      ? 0.5f + 0.5f * Sine(0.25f + 0.5f * d / width_fraction)
      : 0.0f;
}

// The hammer's gain at HARMONICS position s: 1 up to the square, then rising
// as the pulse narrows, so a narrow pulse still puts some energy into the
// string.
float HammerPulseGain(float s) {
  const float scroll = min(s - 1.0f, kWaveScrollMax);
  if (scroll <= 3.0f) {
    return 1.0f;
  }
  const float d = 1.0f - WaveScrollPulseWidth(scroll);
  // (0.25 / (d (1 - d)))^(1/4)
  return Sqrt(Sqrt(0.25f / (d * (1.0f - d))));
}

// The hammer shapes over s in [0, 6), at x, the fraction of the ring from
// the strike point, with gain = HammerPulseGain(s):
//   0..1  a narrow bump widens (downward, onto the wave scroll's trough at
//         the strike point) until it is one full cosine cycle
//   1..5  the wave scroll: sine, triangle, saw, square, 2% pulse, each step a
//         change of shape on the scroll's shared phase
//   5..6  the 2% pulse crossfades into `noise`
// Out of line: Strike() and ComputeDriveShape() both call it once per mass,
// and an inlined copy of the wave scroll in each costs flash for no speed
// that matters. (Clang has no optimize attribute.)
#if defined(__clang__)
__attribute__((noinline))
#else
__attribute__((noinline, optimize("Os")))
#endif
float HammerShape(float s, float x, float noise, float gain) {
  if (s < 1.0f) {
    return 1.0f - 2.0f * Bump(x, 0.09f + 0.41f * s);
  } else if (s < 5.0f) {
    return WaveScrollShape(s - 1.0f, x) * gain;
  }
  const float pulse = WaveScrollShape(kWaveScrollMax, x) * gain;
  return pulse + (noise - pulse) * (s - 5.0f);
}

}  // namespace

void ScannedEngine::Init(BufferAllocator* allocator) {
  Reset();
}

void ScannedEngine::Reset() {
  fill(&position_[0], &position_[kScannedMasses], 0.0f);
  fill(&velocity_[0], &velocity_[kScannedMasses], 0.0f);
  scan_phase_ = 0.0f;
  physics_phase_ = 0.0f;
  reset_pending_ = true;
  // No knob is ever negative, so the first Step() computes the masses and
  // the first unpatched block the drive's shape.
  mass_inharmonicity_ = mass_structure_ = -1.0f;
  drive_shape_harmonics_ = -1.0f;
  drive_noise_ = 0.0f;
  drive_lp_ = 0.0f;
}

// The hammer sets the string's shape, as in the original scanned synthesis:
// the first cycles read as the chosen waveform, then the string carries it
// off. It lands at the start of the scan, so the shape reads in phase with
// the note. At HARMONICS' far left it is a push (velocity) in a narrow bump
// instead, handing over to the shape as the bump widens.
void ScannedEngine::Strike(float harmonics, float amount) {
  const float s = harmonics * 5.999f;
  const float shape_amount = min(s, 1.0f);
  const float gain = HammerPulseGain(s);
  float shape[kScannedMasses];
  float mean = 0.0f;
  for (int i = 0; i < kScannedMasses; ++i) {
    const float x = static_cast<float>(i) / static_cast<float>(kScannedMasses);
    // Only the noise end draws random numbers.
    const float noise = s > 5.0f ? 2.0f * (Random::GetFloat() - 0.5f) : 0.0f;
    shape[i] = (s < 1.0f ? shape_amount : 1.0f) * HammerShape(s, x, noise, gain);
    mean += shape[i];
    if (s < 1.0f) {
      velocity_[i] += (1.0f - shape_amount) * Bump(x, 0.09f) * amount;
    }
  }
  mean /= static_cast<float>(kScannedMasses);
  float velocity_mean = 0.0f;
  for (int i = 0; i < kScannedMasses; ++i) {
    velocity_mean += velocity_[i];
  }
  velocity_mean /= static_cast<float>(kScannedMasses);
  for (int i = 0; i < kScannedMasses; ++i) {
    position_[i] += (shape[i] - mean) * amount * 1.2f;
    velocity_[i] -= velocity_mean;
  }
}

// The unpatched drive pushes the whole string in the hammer's shape, so
// HARMONICS means the same with or without a trigger. Mean-free, and scaled
// to the norm (1.22) of a push spread over three neighbouring masses as
// 0.5, 1, 0.5, the level the drive was voiced at.
void ScannedEngine::ComputeDriveShape(float harmonics) {
  const float s = harmonics * 5.999f;
  const float gain = HammerPulseGain(s);
  float mean = 0.0f;
  for (int i = 0; i < kScannedMasses; ++i) {
    const float x = static_cast<float>(i) / static_cast<float>(kScannedMasses);
    // At the noise end this is the pulse's share of the crossfade; Step()
    // adds the noise's share fresh each time.
    drive_shape_[i] = HammerShape(s, x, 0.0f, gain);
    mean += drive_shape_[i];
  }
  mean /= static_cast<float>(kScannedMasses);
  float norm = 0.0f;
  for (int i = 0; i < kScannedMasses; ++i) {
    drive_shape_[i] -= mean;
    norm += drive_shape_[i] * drive_shape_[i];
  }
  const float scale = norm > 1e-6f ? 1.22f / Sqrt(norm) : 0.0f;
  for (int i = 0; i < kScannedMasses; ++i) {
    drive_shape_[i] *= scale;
  }
  // Uniform noise in [-1, 1] on every mass has an expected squared norm of
  // kScannedMasses / 3; this scale gives it the shape's norm at full noise.
  drive_noise_ = s > 5.0f
      ? (s - 5.0f) * 1.22f / Sqrt(static_cast<float>(kScannedMasses) / 3.0f)
      : 0.0f;
  drive_shape_harmonics_ = harmonics;
}

void ScannedEngine::ComputeMasses(float inharmonicity, float structure) {
  for (int i = 0; i < kScannedMasses; ++i) {
    // A uniform circular network is translationally symmetric, so moving
    // the excitation point only changes phase. This fixed irregular mass
    // profile breaks that symmetry and gives TIMBRE a meaningful spectral
    // effect.
    const float mass_profile = static_cast<float>(
        (i * 13) & (kScannedMasses - 1)) / (kScannedMasses - 1);
    const float mass = 1.0f + inharmonicity * 0.45f * (i & 1) + \
        structure * (0.25f + 1.35f * mass_profile);
    inverse_mass_[i] = 1.0f / mass;
  }
  mass_inharmonicity_ = inharmonicity;
  mass_structure_ = structure;
}

// Smoothed noise in the hammer's shape: a bowed-like push that keeps the
// string sounding with no trigger.
void ScannedEngine::Drive(
    float nonlinearity,
    float* acceleration,
    float* acceleration_sum) {
  drive_lp_ += 0.3f * ((Random::GetFloat() - 0.5f) - drive_lp_);
  const float drive = drive_lp_ * (0.04f + 0.03f * nonlinearity);
  const bool noisy = drive_noise_ > 0.0f;
  float sum = *acceleration_sum;
  for (int i = 0; i < kScannedMasses; ++i) {
    float shape = drive_shape_[i];
    if (noisy) {
      shape += drive_noise_ * 2.0f * (Random::GetFloat() - 0.5f);
    }
    const float push = drive * shape;
    acceleration[i] += push;
    sum += push;
  }
  *acceleration_sum = sum;
}

void ScannedEngine::Step(
    float inharmonicity,
    float structure,
    float damping,
    float nonlinearity,
    bool driven) {
  if (inharmonicity != mass_inharmonicity_ || structure != mass_structure_) {
    ComputeMasses(inharmonicity, structure);
  }

  // The five neighbours of each mass slide through registers, so each
  // iteration loads one position instead of five (plus four wrapped index
  // computations). The arithmetic and its order are unchanged.
  const float biharmonic_amount = 0.018f * inharmonicity;
  const float nonlinear_amount = nonlinearity * 0.12f;
  const int mask = kScannedMasses - 1;
  float l2 = position_[kScannedMasses - 2];
  float l1 = position_[kScannedMasses - 1];
  float here = position_[0];
  float r1 = position_[1];
  float acceleration[kScannedMasses];
  float acceleration_mean = 0.0f;
  for (int i = 0; i < kScannedMasses; ++i) {
    const float r2 = position_[(i + 2) & mask];
    const float laplacian = l1 + r1 - 2.0f * here;
    const float biharmonic = l2 - 4.0f * l1 + 6.0f * here - 4.0f * r1 + r2;
    float a = (0.22f * laplacian - biharmonic_amount * biharmonic) * \
        inverse_mass_[i];
    a -= nonlinear_amount * here * fabsf(here);
    acceleration[i] = a;
    acceleration_mean += a;
    l2 = l1;
    l1 = here;
    here = r1;
    r1 = r2;
  }
  if (driven) {
    Drive(nonlinearity, acceleration, &acceleration_mean);
  }
  acceleration_mean /= static_cast<float>(kScannedMasses);

  float position_mean = 0.0f;
  float velocity_mean = 0.0f;
  for (int i = 0; i < kScannedMasses; ++i) {
    velocity_[i] = (velocity_[i] + acceleration[i] - acceleration_mean) * \
        damping;
    position_[i] += velocity_[i];
    position_mean += position_[i];
    velocity_mean += velocity_[i];
  }
  position_mean /= static_cast<float>(kScannedMasses);
  velocity_mean /= static_cast<float>(kScannedMasses);

  float peak = 0.0f;
  for (int i = 0; i < kScannedMasses; ++i) {
    position_[i] -= position_mean;
    velocity_[i] -= velocity_mean;
    peak = max(peak, fabsf(position_[i]));
  }
  if (peak > 1.0f) {
    const float gain = 1.0f / peak;
    for (int i = 0; i < kScannedMasses; ++i) {
      position_[i] *= gain;
      velocity_[i] *= gain;
    }
  }
}

// One virtual pickup: the interpolated readout blended toward its own spatial
// derivative by TIMBRE, then sine-wavefolded by MORPH. Stereo mode reads a
// second pickup on the same string, a quarter of the scan span away.
float ScannedEngine::ReadPickup(
    float phase,
    float timbre,
    float fold_amount,
    float* derivative) const {
  // The pickup and its two neighbours for the spatial derivative sit exactly
  // one mass apart (a phase step of 1 / kScannedMasses is one index), so all
  // three interpolations share this index and fractional part: four adjacent
  // masses and one float-to-int conversion instead of three separately
  // interpolated reads at phase and phase +- 1 / kScannedMasses (as this did
  // until 2026-09-28). Identical to them except when a neighbour wraps around
  // the string end, where the old "+ 1.0f" phase wrap rounded the fraction
  // differently.
  const float index = phase * static_cast<float>(kScannedMasses);
  const int integral = static_cast<int>(index);
  const float fractional = index - static_cast<float>(integral);
  const int mask = kScannedMasses - 1;
  const float before = position_[(integral - 1) & mask];
  const float here = position_[integral];
  const float next = position_[(integral + 1) & mask];
  const float after = position_[(integral + 2) & mask];
  const float sample = here + (next - here) * fractional;
  const float left = before + (here - before) * fractional;
  const float right = next + (after - next) * fractional;
  *derivative = right - left;
  // The slope across one mass halves as the mass count doubles; scaled by
  // 4.5 rather than the 32-mass string's 2.25, smooth shapes read as they
  // did there. A noisy hammer shape is steep from mass to mass, so the slope
  // is held to the +-4.5 that string could reach (|derivative| <= 2): beyond
  // it, noise would overdrive the fold.
  const float gradient = min(4.5f, max(-4.5f, *derivative * 4.5f));
  const float scanned = sample + (gradient - sample) * timbre;
  // Sine() requires a non-negative phase. The offset is safely larger than
  // the maximum negative excursion of the normalized scanned waveform.
  const float folded = Sine(
      16.0f + scanned * (0.25f + 1.25f * fold_amount));
  return scanned + (folded - scanned) * fold_amount;
}

void ScannedEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  const float structure = parameters.timbre * parameters.timbre;
  // With TRIG unpatched the parameters carry no rising edge, so only Reset()
  // strikes; the drive below keeps the string sounding instead.
  if (reset_pending_ || (parameters.trigger & TRIGGER_RISING_EDGE)) {
    Strike(parameters.harmonics, 0.3f + 0.5f * parameters.accent);
    reset_pending_ = false;
  }

  const float base_frequency = min(0.24f, NoteToFrequency(parameters.note));
  // Twice the step rate of a 32-mass string with the same springs keeps the
  // low modes of this 64-mass one at the same pitches.
  const float physics_rate = 40.0f * SemitonesToRatio(parameters.macro * 72.0f) / \
      kCorrectedSampleRate;
  // MORPH's left half sets how long the string rings, from nearly forever to
  // a short thud; its right half holds that short damping and adds the
  // nonlinearity and the fold. The damping is per step of a 32-mass string;
  // this one steps twice as often, so it takes the square root to ring as
  // long.
  const float ring = min(1.0f, parameters.morph * 2.0f);
  const float edge = max(0.0f, parameters.morph * 2.0f - 1.0f);
  const float damping = Sqrt(0.99999f - (0.99999f - 0.98360f) * ring * ring);
  const float nonlinearity = edge * edge;
  // The fold follows the nonlinearity: up to 1.5 cycles of sine wavefolding.
  const float fold_amount = nonlinearity;
  const bool driven = parameters.trigger & TRIGGER_UNPATCHED;
  if (driven && parameters.harmonics != drive_shape_harmonics_) {
    ComputeDriveShape(parameters.harmonics);
  }

  for (size_t i = 0; i < size; ++i) {
    physics_phase_ += physics_rate;
    while (physics_phase_ >= 1.0f) {
      physics_phase_ -= 1.0f;
      Step(
          parameters.harmonics,
          structure,
          damping,
          nonlinearity,
          driven);
    }

    float frequency = base_frequency;
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    if (parameters.frequency_offset) {
      frequency += parameters.frequency_offset[i];
      CONSTRAIN(frequency, PLAITS_BUILD_EXTENDED_TZFM ? -0.24f : 0.0f, 0.24f);
    }
#endif
    scan_phase_ += frequency;
    scan_phase_ = TzfmWrap(scan_phase_);
    // Phase distortion of the scan path makes TIMBRE audible even between
    // excitations, while remaining continuous at the waveform boundary.
    float warped_phase = scan_phase_ + 0.22f * structure * Sine(scan_phase_);
    if (warped_phase < 0.0f) {
      warped_phase += 1.0f;
    } else if (warped_phase >= 1.0f) {
      warped_phase -= 1.0f;
    }
    float derivative;
    const float shaped = ReadPickup(
        warped_phase, parameters.timbre, fold_amount, &derivative);
    out[i] = shaped * 0.8f;
    if ((PLAITS_STEREO_SCANNED && parameters.stereo)) {
      // OUT/AUX become L/R: a second pickup a quarter of the scan span away
      // reads the same string through the identical readout and wavefolder.
      // The physics is shared; only this readout is extra.
      float pickup_phase = warped_phase + 0.25f;
      if (pickup_phase >= 1.0f) {
        pickup_phase -= 1.0f;
      }
      float unused_derivative;
      aux[i] = 0.8f * ReadPickup(
          pickup_phase, parameters.timbre, fold_amount, &unused_derivative);
    } else {
      aux[i] = derivative * 2.0f;
    }
  }
}

}  // namespace plaits
