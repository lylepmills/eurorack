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

// The half-width of the push at HARMONICS' far left, in fractions of the ring.
const float kPushWidth = 0.09f;

// |x| as its bit pattern. Non-negative floats' patterns order like their
// values, so a running peak over the masses can be kept with integer
// compares: a float compare has to move the FPU's flags to the core (VMRS)
// every time, and that stalls this core's pipeline.
inline uint32_t MagnitudeBits(float x) {
  union { float f; uint32_t i; } u;
  u.f = x;
  return u.i & 0x7fffffffu;
}

inline float FromBits(uint32_t i) {
  union { uint32_t i; float f; } u;
  u.i = i;
  return u.f;
}

// A raised-cosine bump at x, the fraction of the ring from its centre (the
// bump wraps around the ring), half-width width_fraction. It is evaluated at
// every mass of a strike, so the caller passes 0.5 / width_fraction too and
// the divide is done once.
inline float Bump(float x, float width_fraction, float half_reciprocal) {
  const float d = min(x, 1.0f - x);
  return d < width_fraction
      ? 0.5f + 0.5f * Sine(0.25f + d * half_reciprocal)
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

// 1 - exp(-y) for y > 0, accurate to a few ulps even where exp(-y) is close
// to 1 (a series there, where the subtraction would cancel).
inline float OneMinusExp(float y) {
  if (y < 0.03f) {
    return y * (1.0f - 0.5f * y * (1.0f - y * (1.0f / 3.0f) * \
        (1.0f - 0.25f * y)));
  }
  return 1.0f - WaveScrollExp(-y);
}

// The hammer shapes over s in [0, 6), at every mass (x = i / kScannedMasses,
// the fraction of the ring from the strike point), with gain =
// HammerPulseGain(s):
//   0..1  a narrow bump widens (downward, onto the wave scroll's trough at
//         the strike point) until it is one full cosine cycle
//   1..5  the wave scroll: sine, triangle, saw, square, 2% pulse, each step a
//         change of shape on the scroll's shared phase (WaveScrollShape)
//   5..6  the 2% pulse, which the caller crossfades into noise
// Everything that depends only on s -- the stage, its pulse width, the
// high-pass's time constant and its normalisation -- is worked out once
// rather than at each mass: the per-mass version made a strike, or a turn of
// HARMONICS with TRIG unpatched, cost up to three audio blocks at once. Out
// of line and built for size: Strike() and ComputeDriveShape() both call it,
// and once the per-mass work is this light the flash matters more. (Clang
// has no optimize attribute.)
#if defined(__clang__)
__attribute__((noinline))
#else
__attribute__((noinline, optimize("Os")))
#endif
void HammerShapes(float s, float gain, float* shape) {
  if (s < 1.0f) {
    // The bump is symmetric about the strike point: mass i and mass
    // kScannedMasses - i are the same distance from it.
    const float width = 0.09f + 0.41f * s;
    const float half_reciprocal = 0.5f / width;
    const int half = kScannedMasses / 2;
    for (int i = 0; i <= half; ++i) {
      const float x = static_cast<float>(i) / static_cast<float>(kScannedMasses);
      shape[i] = 1.0f - 2.0f * Bump(x, width, half_reciprocal);
      if (i > 0 && i < half) {
        shape[kScannedMasses - i] = shape[i];
      }
    }
    return;
  }
  const float scroll = min(s - 1.0f, kWaveScrollMax);
  if (scroll < 1.0f) {
    // Sine to triangle: -cos and the triangle share trough and peak. The
    // masses fall exactly on the sine table's entries, so -cos is read
    // straight from it: the same value Sine(x + 0.25f) interpolates.
    const int lut_size = 1 << kSineLUTBits;
    const int stride = lut_size / kScannedMasses;
    for (int i = 0; i < kScannedMasses; ++i) {
      const float x = static_cast<float>(i) / static_cast<float>(kScannedMasses);
      const float sine = -lut_sine[(i * stride + lut_size / 4) & (lut_size - 1)];
      const float triangle = x < 0.5f ? -1.0f + 4.0f * x : 3.0f - 4.0f * x;
      shape[i] = (sine + (triangle - sine) * scroll) * gain;
    }
  } else if (scroll < 2.0f) {
    // Triangle to saw: the peak slides to the end of the cycle.
    const float pw = WaveScrollPulseWidth(scroll);
    const float rise = 2.0f / pw;
    const float fall = 2.0f / (1.0f - pw);
    for (int i = 0; i < kScannedMasses; ++i) {
      const float x = static_cast<float>(i) / static_cast<float>(kScannedMasses);
      shape[i] = (x < pw ? -1.0f + rise * x : 1.0f - fall * (x - pw)) * gain;
    }
  } else if (scroll < 3.0f) {
    // Saw to square: the saw less its copy half a cycle on, high-passed
    // (one pole, time constant tau cycles), in its steady state:
    //   copy(u) = 2 tau - a exp(-u / tau),  a = 2 / (1 - exp(-1 / tau)).
    // The copy's phase u steps through the masses in 64ths of a cycle, so
    // exp(-u / tau) is a power series in exp(-1 / (64 tau)), here as
    // f = 1 - exp(-u / tau), stepped by f' = g + (1 - g) f with
    // g = 1 - exp(-1 / (64 tau)) -- one multiply-add per mass instead of an
    // exp() and a divide. Written as 2 tau - a + a f, the large constant
    // 2 tau - a (which cancels badly as tau grows) is the same at every
    // mass, so the mean removal downstream takes its rounding away; the
    // shape itself comes out more exact than the direct form.
    const float tau = 1.0f / (6.2831853f * WaveScrollCutoff(scroll - 2.0f));
    if (tau < 1.0e-4f || tau > 1.0e3f) {
      // The saw alone, or the saw less its unfiltered copy (a square).
      const bool square = tau > 1.0e3f;
      for (int i = 0; i < kScannedMasses; ++i) {
        const float x = static_cast<float>(i) / static_cast<float>(kScannedMasses);
        float u = x + 0.5f;
        if (u >= 1.0f) u -= 1.0f;
        const float saw = 2.0f * x - 1.0f;
        shape[i] = (square ? saw - (2.0f * u - 1.0f) : saw) * gain;
      }
    } else {
      const float g = OneMinusExp(
          1.0f / (static_cast<float>(kScannedMasses) * tau));
      const float a = 2.0f / OneMinusExp(1.0f / tau);
      const float offset = 2.0f * tau - a;
      const int half = kScannedMasses / 2;
      float f = 0.0f;
      for (int k = 0; k < kScannedMasses; ++k) {
        // u = k / kScannedMasses lands on mass k + half (mod the ring).
        const int i = (k + half) & (kScannedMasses - 1);
        const float x = static_cast<float>(i) / static_cast<float>(kScannedMasses);
        shape[i] = (2.0f * x - 1.0f - (offset + a * f)) * gain;
        f = g + (1.0f - g) * f;
      }
    }
  } else {
    // Square to pulse, less its average so a narrow pulse has no DC.
    const float pw = WaveScrollPulseWidth(scroll);
    const float dc = 1.0f - 2.0f * pw;
    for (int i = 0; i < kScannedMasses; ++i) {
      const float x = static_cast<float>(i) / static_cast<float>(kScannedMasses);
      shape[i] = ((x < pw ? -1.0f : 1.0f) - dc) * gain;
    }
  }
}

// The five-point stencil of the string's forces: on a mass itself, its two
// nearest neighbours and the two beyond, and the stiffening nonlinearity.
struct Stencil {
  float here;
  float near;
  float far;
  float nonlinear;
};

// Every mass's acceleration (with TRIG unpatched, kDriven, plus the drive's
// push in the hammer's shape, and at the noise end, kNoisy, fresh noise on
// top). Returns their sum. The five neighbours of each mass slide through
// registers, so each iteration loads one position instead of five.
template<bool kDriven, bool kNoisy>
inline float Accelerations(
    const float* position,
    const float* inverse_mass,
    const float* drive_shape,
    const Stencil& stencil,
    float drive,
    float drive_noise,
    float* acceleration) {
  const int mask = kScannedMasses - 1;
  const float c_here = stencil.here;
  const float c_near = stencil.near;
  const float c_far = stencil.far;
  const float c_nonlinear = stencil.nonlinear;
  float l2 = position[kScannedMasses - 2];
  float l1 = position[kScannedMasses - 1];
  float here = position[0];
  float r1 = position[1];
  float sum = 0.0f;
  for (int i = 0; i < kScannedMasses; ++i) {
    const float r2 = position[(i + 2) & mask];
    float a = (c_here * here + c_near * (l1 + r1) + c_far * (l2 + r2)) * \
        inverse_mass[i];
    a -= c_nonlinear * here * fabsf(here);
    if (kDriven) {
      float shape = drive_shape[i];
      if (kNoisy) {
        shape += drive_noise * 2.0f * (Random::GetFloat() - 0.5f);
      }
      a += drive * shape;
    }
    acceleration[i] = a;
    sum += a;
    l2 = l1;
    l1 = here;
    here = r1;
    r1 = r2;
  }
  return sum / static_cast<float>(kScannedMasses);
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
  position_drift_ = 0.0f;
  velocity_drift_ = 0.0f;
  reset_pending_ = true;
  // No knob is ever negative: these mark the masses and the drive's shape
  // as not yet computed, which the blocks after this do before the strike.
  mass_inharmonicity_ = mass_structure_ = -1.0f;
  drive_shape_harmonics_ = -1.0f;
  drive_shape_turn_ = false;
  drive_noise_ = 0.0f;
  drive_lp_ = 0.0f;
}

// The hammer sets the string's shape, as in the original scanned synthesis:
// the first cycles read as the chosen waveform, then the string carries it
// off. It lands at the start of the scan, so the shape reads in phase with
// the note. At HARMONICS' far left it is a push (velocity) in a narrow bump
// instead, handing over to the shape as the bump widens.
float ScannedEngine::Strike(float harmonics, float amount) {
  const float s = harmonics * 5.999f;
  float shape[kScannedMasses];
  HammerShapes(s, HammerPulseGain(s), shape);
  float mean = 0.0f;
  if (s > 5.0f) {
    // The noise end: the pulse crossfades into fresh noise.
    const float noise_amount = s - 5.0f;
    for (int i = 0; i < kScannedMasses; ++i) {
      const float noise = 2.0f * (Random::GetFloat() - 0.5f);
      shape[i] += (noise - shape[i]) * noise_amount;
      mean += shape[i];
    }
  } else if (s < 1.0f) {
    const float shape_amount = s;
    for (int i = 0; i < kScannedMasses; ++i) {
      shape[i] *= shape_amount;
      mean += shape[i];
    }
    // The push: a narrow bump of velocity at the strike point, on the few
    // masses within kPushWidth of it. The string's mean velocity stays at
    // zero: the push's own mean joins the drift the next step takes off.
    const int reach = static_cast<int>(kPushWidth * kScannedMasses);
    const float push_amount = (1.0f - shape_amount) * amount;
    float push_sum = 0.0f;
    for (int k = -reach; k <= reach; ++k) {
      const int i = k & (kScannedMasses - 1);
      const float x = static_cast<float>(i) / \
          static_cast<float>(kScannedMasses);
      const float push = Bump(x, kPushWidth, 0.5f / kPushWidth) * push_amount;
      velocity_[i] += push;
      push_sum += push;
    }
    velocity_drift_ += push_sum / static_cast<float>(kScannedMasses);
  } else {
    for (int i = 0; i < kScannedMasses; ++i) {
      mean += shape[i];
    }
  }
  mean /= static_cast<float>(kScannedMasses);
  const float scale = amount * 1.2f;
  uint32_t peak = 0;
  for (int i = 0; i < kScannedMasses; ++i) {
    position_[i] += (shape[i] - mean) * scale;
    peak = max(peak, MagnitudeBits(position_[i]));
  }
  return FromBits(peak);
}

// The unpatched drive pushes the whole string in the hammer's shape, so
// HARMONICS means the same with or without a trigger. Mean-free, and scaled
// to the norm (1.22) of a push spread over three neighbouring masses as
// 0.5, 1, 0.5, the level the drive was voiced at.
void ScannedEngine::ComputeDriveShape(float harmonics) {
  const float s = harmonics * 5.999f;
  HammerShapes(s, HammerPulseGain(s), drive_shape_);
  float mean = 0.0f;
  float square_sum = 0.0f;
  if (s > 5.0f) {
    // At the noise end this is the pulse's share of the crossfade; Step()
    // adds the noise's share fresh each time.
    const float noise_amount = s - 5.0f;
    for (int i = 0; i < kScannedMasses; ++i) {
      drive_shape_[i] += (0.0f - drive_shape_[i]) * noise_amount;
      mean += drive_shape_[i];
      square_sum += drive_shape_[i] * drive_shape_[i];
    }
  } else {
    for (int i = 0; i < kScannedMasses; ++i) {
      mean += drive_shape_[i];
      square_sum += drive_shape_[i] * drive_shape_[i];
    }
  }
  mean /= static_cast<float>(kScannedMasses);
  // The norm of the mean-free shape, from the sum of squares the pass above
  // could not take without the mean: sum (d - mean)^2 = sum d^2 - N mean^2.
  // The shapes are bounded by 1, so nothing cancels badly.
  const float norm = square_sum - \
      static_cast<float>(kScannedMasses) * mean * mean;
  const float scale = norm > 1e-6f ? 1.22f / Sqrt(norm) : 0.0f;
  for (int i = 0; i < kScannedMasses; ++i) {
    drive_shape_[i] = (drive_shape_[i] - mean) * scale;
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
        (i * 13) & (kScannedMasses - 1)) * (1.0f / (kScannedMasses - 1));
    const float mass = 1.0f + inharmonicity * 0.45f * (i & 1) + \
        structure * (0.25f + 1.35f * mass_profile);
    inverse_mass_[i] = 1.0f / mass;
  }
  mass_inharmonicity_ = inharmonicity;
  mass_structure_ = structure;
}

void ScannedEngine::Step(
    float inharmonicity,
    float structure,
    float damping,
    float nonlinearity,
    bool driven) {
  // With TRIG unpatched the string is driven by smoothed noise in the
  // hammer's shape: a bowed-like push that keeps it sounding. The noise is
  // low-passed so it pushes rather than hisses.
  float drive = 0.0f;
  bool noisy = false;
  if (driven) {
    drive_lp_ += 0.3f * ((Random::GetFloat() - 0.5f) - drive_lp_);
    drive = drive_lp_ * (0.04f + 0.03f * nonlinearity);
    noisy = drive_noise_ > 0.0f;
  }

  // The springs (a Laplacian) and the stiffness (a biharmonic) together are
  // one five-point stencil, weighted per mass by 1 / mass; the nonlinearity
  // stiffens it further.
  const float biharmonic_amount = 0.018f * inharmonicity;
  Stencil stencil;
  stencil.here = -0.44f - 6.0f * biharmonic_amount;
  stencil.near = 0.22f + 4.0f * biharmonic_amount;
  stencil.far = -biharmonic_amount;
  stencil.nonlinear = nonlinearity * 0.12f;
  float acceleration[kScannedMasses];
  float acceleration_mean;
  if (!driven) {
    acceleration_mean = Accelerations<false, false>(
        position_, inverse_mass_, NULL, stencil, 0.0f, 0.0f, acceleration);
  } else if (!noisy) {
    acceleration_mean = Accelerations<true, false>(
        position_, inverse_mass_, drive_shape_, stencil, drive, 0.0f,
        acceleration);
  } else {
    acceleration_mean = Accelerations<true, true>(
        position_, inverse_mass_, drive_shape_, stencil, drive, drive_noise_,
        acceleration);
  }

  // The string's mean position and velocity stay at zero: the drive and the
  // pulls between masses are made mean-free, so all that collects is
  // rounding, which is taken off one step late, in the same pass, instead of
  // in a pass of its own.
  const float position_drift = position_drift_;
  const float velocity_drift = velocity_drift_;
  float position_mean = 0.0f;
  float velocity_mean = 0.0f;
  uint32_t peak = 0;
  for (int i = 0; i < kScannedMasses; ++i) {
    const float velocity = (velocity_[i] - velocity_drift + acceleration[i] - \
        acceleration_mean) * damping;
    const float position = position_[i] - position_drift + velocity;
    velocity_[i] = velocity;
    position_[i] = position;
    position_mean += position;
    velocity_mean += velocity;
    peak = max(peak, MagnitudeBits(position));
  }
  position_drift_ = position_mean / static_cast<float>(kScannedMasses);
  velocity_drift_ = velocity_mean / static_cast<float>(kScannedMasses);

  Limit(FromBits(peak));
}

// Scales the string down to a peak displacement of 1 when it is beyond it.
void ScannedEngine::Limit(float peak) {
  if (peak > 1.0f) {
    const float gain = 1.0f / peak;
    for (int i = 0; i < kScannedMasses; ++i) {
      position_[i] *= gain;
      velocity_[i] *= gain;
    }
    position_drift_ *= gain;
    velocity_drift_ *= gain;
  }
}

// One virtual pickup: the interpolated readout blended toward its own spatial
// derivative by TIMBRE, then sine-wavefolded by MORPH. Stereo mode reads a
// second pickup on the same string, a quarter of the scan span away. `phase`
// may be anywhere in [-1, 2): the reads wrap by mass index, so the caller
// needs no wrap of its own.
inline float ScannedEngine::ReadPickup(
    float phase,
    float timbre,
    float fold_gain,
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
  const float index = (phase + 1.0f) * static_cast<float>(kScannedMasses);
  const int integral = static_cast<int>(index);
  const float fractional = index - static_cast<float>(integral);
  const int mask = kScannedMasses - 1;
  const float before = position_[(integral - 1) & mask];
  const float here = position_[integral & mask];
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
  // The fold, a sine of the scanned value read straight from the table: its
  // index needs no wrap to [0, 1) first. The 16-cycle offset keeps it
  // positive, safely beyond the scanned waveform's largest negative excursion.
  const int kFoldTableSize = static_cast<int>(kSineLUTSize);
  const float fold_index = (16.0f + scanned * fold_gain) * kSineLUTSize;
  const int fold_integral = static_cast<int>(fold_index);
  const float fold_fractional = fold_index - \
      static_cast<float>(fold_integral);
  const float* fold = &lut_sine[fold_integral & (kFoldTableSize - 1)];
  const float folded = fold[0] + (fold[1] - fold[0]) * fold_fractional;
  return scanned + (folded - scanned) * fold_amount;
}

void ScannedEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  const float structure = parameters.timbre * parameters.timbre;
  const bool driven = parameters.trigger & TRIGGER_UNPATCHED;
  // After a Reset (an engine switch, whose block also carries the switch
  // itself) the string waits at rest while its masses and then, with TRIG
  // unpatched, the drive's shape are computed, a block each; Reset()'s strike
  // follows, joined by any trigger in the meantime. Together in one block they
  // missed the deadline.
  const bool setting_up = reset_pending_ && (mass_inharmonicity_ < 0.0f || \
      (driven && drive_shape_harmonics_ < 0.0f));
  if (setting_up) {
    if (mass_inharmonicity_ < 0.0f) {
      ComputeMasses(parameters.harmonics, structure);
    } else {
      ComputeDriveShape(parameters.harmonics);
    }
  }
  // With TRIG unpatched the parameters carry no rising edge, so only Reset()
  // strikes; the drive below keeps the string sounding instead.
  const bool strike = !setting_up && (reset_pending_ || \
      (parameters.trigger & TRIGGER_RISING_EDGE));
  float struck_peak = 0.0f;
  if (strike) {
    struck_peak = Strike(parameters.harmonics, 0.3f + 0.5f * parameters.accent);
    reset_pending_ = false;
  }

  const float base_frequency = min(0.24f, NoteToFrequency(parameters.note));
  // Twice the step rate of a 32-mass string with the same springs keeps the
  // low modes of this 64-mass one at the same pitches. While setting up, the
  // physics stands still.
  const float physics_rate = setting_up ? 0.0f : 40.0f * \
      SemitonesToRatio(parameters.macro * 72.0f) / kCorrectedSampleRate;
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
  const float fold_gain = 0.25f + 1.25f * fold_amount;

  // The audio deadline is per block, and a physics step, a strike and the
  // recomputations a turn of HARMONICS or TIMBRE asks for each take a good
  // part of one, so they are kept apart. A strike's block holds the string
  // in its struck shape, putting its step off to the start of the next block
  // (at most 0.25 ms) and dropping the rest of that step's phase rather than
  // taking two steps in one block later; a step already put off is not put
  // off again, so triggers at audio rate cannot hold the string still. The
  // masses are recomputed in the next block with neither a step nor a strike,
  // and the drive's shape (TRIG unpatched) in the next such block after that,
  // a few blocks at most: a trigger reaches the engine five blocks after the
  // CVs that came with it (kTriggerDelay), so a strike still meets the masses
  // it was patched for, and with TRIG patched there is no drive to wait for.
  const bool hold = setting_up || (strike && physics_phase_ < 1.0f);
  const bool stepping = !hold && \
      physics_phase_ + physics_rate * static_cast<float>(size) >= 0.9999f;
  if (hold && physics_phase_ + physics_rate * static_cast<float>(size) >= \
      1.0f) {
    // The step put off would have reined the struck string in within this
    // block: do that much of it now.
    Limit(struck_peak);
  }
  const bool masses_due = parameters.harmonics != mass_inharmonicity_ || \
      structure != mass_structure_;
  const bool drive_shape_due = driven && \
      parameters.harmonics != drive_shape_harmonics_;
  const bool free = !setting_up && !stepping && !strike;
  if (free && masses_due && !(drive_shape_due && drive_shape_turn_)) {
    ComputeMasses(parameters.harmonics, structure);
    drive_shape_turn_ = true;
  } else if (free && drive_shape_due) {
    ComputeDriveShape(parameters.harmonics);
    drive_shape_turn_ = false;
  }
  // TRIG unplugged after a Reset with it patched: the drive needs its shape
  // before its first step.
  if (!setting_up && drive_shape_due && drive_shape_harmonics_ < 0.0f) {
    ComputeDriveShape(parameters.harmonics);
  }

  // The phases live in registers across the block: Step() touches neither.
  float physics_phase = physics_phase_;
  float scan_phase = scan_phase_;
  for (size_t i = 0; i < size; ++i) {
    physics_phase += physics_rate;
    while (!hold && physics_phase >= 1.0f) {
      physics_phase -= 1.0f;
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
    scan_phase += frequency;
    scan_phase = TzfmWrap(scan_phase);
    // Phase distortion of the scan path makes TIMBRE audible even between
    // excitations, while remaining continuous at the waveform boundary.
    const float warped_phase = scan_phase + \
        0.22f * structure * Sine(scan_phase);
    float derivative;
    const float shaped = ReadPickup(
        warped_phase, parameters.timbre, fold_gain, fold_amount, &derivative);
    out[i] = shaped * 0.8f;
    if ((PLAITS_STEREO_SCANNED && parameters.stereo)) {
      // OUT/AUX become L/R: a second pickup a quarter of the scan span away
      // reads the same string through the identical readout and wavefolder.
      // The physics is shared; only this readout is extra.
      float unused_derivative;
      aux[i] = 0.8f * ReadPickup(
          warped_phase + 0.25f, parameters.timbre, fold_gain, fold_amount,
          &unused_derivative);
    } else {
      aux[i] = derivative * 2.0f;
    }
  }
  physics_phase_ = hold ? min(physics_phase, 1.0f) : physics_phase;
  scan_phase_ = scan_phase;
}

}  // namespace plaits
