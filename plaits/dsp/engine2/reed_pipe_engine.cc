// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Lightweight nonlinear reed and fractional-delay bore engine.

#include "plaits/dsp/engine2/reed_pipe_engine.h"

#include <algorithm>
#include <cmath>

#include "plaits/build_config.h"
#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/parameter_interpolator.h"

namespace plaits {

namespace {

// The loop plays flat by an amount that depends on the reed's compliance, the
// bell's reflection and the note together: a loose reed and a dull, lossy bell
// can pull it down by more than three semitones. These are the measured
// offsets in cents at notes 36, 48, 60, 72 and 84 (planes), over MORPH (rows)
// and TWIST (columns) in eighths; the bore is retuned by the trilinear
// interpolation of the table.
const int16_t kReedPipeTuning[5][9][9] = {
  {
    { -130, -123, -117, -97, -64, -45, -32, -25, -19 },
    { -98, -94, -90, -75, -51, -36, -26, -20, -16 },
    { -70, -67, -64, -55, -38, -27, -20, -16, -13 },
    { -45, -43, -41, -35, -25, -19, -15, -12, -10 },
    { -22, -21, -20, -18, -14, -12, -10, -8, -7 },
    { -5, -5, -4, -5, -5, -6, -5, -5, -5 },
    { 3, 3, 4, 2, 0, -2, -2, -3, -3 },
    { 0, 0, 1, 0, -1, -2, -2, -2, -2 },
    { -8, -8, -7, -7, -5, -4, -3, -3, -3 }
  },
  {
    { -249, -232, -161, -103, -69, -48, -35, -26, -21 },
    { -183, -172, -124, -82, -55, -39, -29, -23, -18 },
    { -124, -117, -89, -61, -43, -31, -24, -19, -15 },
    { -72, -69, -58, -42, -31, -24, -18, -15, -12 },
    { -27, -26, -31, -25, -20, -16, -13, -11, -9 },
    { 8, 7, -9, -11, -11, -10, -9, -8, -7 },
    { 25, 24, 3, -3, -5, -6, -6, -6, -5 },
    { 22, 21, 1, -4, -4, -5, -5, -5, -4 },
    { 15, 13, -8, -8, -7, -6, -5, -4, -4 }
  },
  {
    { -297, -247, -171, -111, -74, -51, -38, -29, -21 },
    { -216, -187, -135, -90, -61, -44, -33, -25, -19 },
    { -147, -133, -102, -70, -49, -36, -28, -21, -18 },
    { -86, -85, -71, -52, -38, -29, -22, -18, -15 },
    { -34, -42, -44, -35, -28, -22, -18, -14, -12 },
    { 7, -8, -21, -21, -18, -16, -14, -12, -10 },
    { 30, 10, -8, -12, -13, -12, -11, -10, -8 },
    { 32, 11, -7, -10, -10, -10, -9, -8, -7 },
    { 32, 8, -12, -12, -10, -9, -8, -7, -6 }
  },
  {
    { -326, -270, -187, -120, -81, -54, -38, -6, -16 },
    { -243, -210, -150, -101, -70, -48, -37, -6, -15 },
    { -174, -156, -118, -82, -57, -41, -32, -17, -14 },
    { -113, -108, -88, -64, -47, -36, -27, -12, -14 },
    { -61, -66, -62, -48, -37, -30, -23, -10, -13 },
    { -19, -32, -40, -34, -29, -24, -20, -10, -10 },
    { 6, -11, -25, -25, -23, -19, -16, -11, -10 },
    { 15, -4, -20, -21, -18, -16, -14, -10, -9 },
    { 21, -2, -20, -19, -15, -13, -12, -9, -8 }
  },
  {
    { -362, -299, -207, -138, -89, -18, -33, -33, -32 },
    { -282, -241, -171, -111, -81, -22, -33, -32, -31 },
    { -213, -189, -142, -95, -69, -36, -33, -31, -29 },
    { -154, -143, -113, -81, -58, -36, -26, -28, -28 },
    { -101, -101, -86, -67, -49, -27, -27, -26, -26 },
    { -59, -67, -65, -54, -42, -28, -26, -25, -25 },
    { -30, -43, -50, -43, -35, -26, -24, -24, -23 },
    { -15, -30, -39, -34, -29, -23, -22, -21, -21 },
    { 0, -20, -33, -28, -23, -19, -18, -17, -17 }
  }
};

float ReedPipeTuningCents(float note, float morph, float twist) {
  float z = (note - 36.0f) * (1.0f / 12.0f);
  CONSTRAIN(z, 0.0f, 4.0f);
  const float y = morph * 8.0f;
  const float x = twist * 8.0f;
  int zi = static_cast<int>(z);
  int yi = static_cast<int>(y);
  int xi = static_cast<int>(x);
  CONSTRAIN(zi, 0, 3);
  CONSTRAIN(yi, 0, 7);
  CONSTRAIN(xi, 0, 7);
  const float zf = z - static_cast<float>(zi);
  const float yf = y - static_cast<float>(yi);
  const float xf = x - static_cast<float>(xi);
  float edge[4];
  for (int i = 0; i < 4; ++i) {
    const int16_t* row = kReedPipeTuning[zi + (i >> 1)][yi + (i & 1)];
    const float a = static_cast<float>(row[xi]);
    edge[i] = a + (static_cast<float>(row[xi + 1]) - a) * xf;
  }
  const float low = edge[0] + (edge[1] - edge[0]) * yf;
  const float high = edge[2] + (edge[3] - edge[2]) * yf;
  return low + (high - low) * zf;
}

}  // namespace

using namespace std;
using namespace stmlib;

void ReedPipeEngine::Init(BufferAllocator* allocator) {
  // Half of the 16 KiB shared engine arena is enough for a bore down to about
  // 12 Hz while leaving comfortable headroom for allocator alignment changes.
  bore_.Init(allocator->Allocate<float>(kReedPipeDelaySize));
  Reset();
}

void ReedPipeEngine::Reset() {
  bore_.Reset();
  delay_ = 100.0f;
  return_filter_ = 0.0f;
  outgoing_ = 0.0f;
  breath_envelope_ = 0.0f;
  excitation_ = 0.0f;
  reflection_coefficient_ = 0.934f;
  reflection_brightness_ = 0.245f;
  reed_compliance_ = 1.2f;
  breath_noise_ = 0.008f;
  pickup_position_ = 0.48f;
  pickup_amount_ = 0.15f;
  out_dc_input_ = 0.0f;
  out_dc_output_ = 0.0f;
  aux_dc_input_ = 0.0f;
  aux_dc_output_ = 0.0f;
  noise_state_ = 0x6d2b79f5;
}

void ReedPipeEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  if (parameters.trigger & TRIGGER_RISING_EDGE) {
    // A deterministic pressure tongue makes articulation repeatable and also
    // kicks very soft reed settings away from their static equilibrium.
    excitation_ = 0.22f + 0.28f * parameters.accent;
  }

  const float frequency = min(
      0.24f, max(0.000001f, NoteToFrequency(parameters.note)));
  const float target_reflection_coefficient = \
      0.88f + 0.108f * parameters.twist;
  // The reflection filter's corner is expressed in harmonics of the note so
  // the bore loses the same *relative* part of its spectrum at every pitch.
  // With a fixed coefficient the corner sat ~19 harmonics up at the bottom of
  // the keyboard, leaving the filter nearly transparent there -- which is why
  // TWIST, MORPH and TIMBRE all collapsed on low notes.
  const float brightness_harmonic = kReedPipeBrightnessMin + \
      kReedPipeBrightnessRange * parameters.twist * parameters.twist;
  float target_reflection_brightness = \
      6.2832f * brightness_harmonic * frequency;
  CONSTRAIN(target_reflection_brightness, 0.02f, 0.90f);
  // A negative bell reflection needs a half-period round trip. Compensating
  // the one-pole reflection filter keeps the perceived fundamental close to
  // the pitch anchor over the macro range.
  const float filter_delay = 0.88f * \
      (1.0f - target_reflection_brightness) / \
      target_reflection_brightness;
  // Retune the bore so the note sounds at its pitch across MORPH and TWIST.
  const float tuned_frequency = min(0.24f, frequency * SemitonesToRatio(
      -0.01f * ReedPipeTuningCents(
          parameters.note, parameters.morph, parameters.twist)));
  float target_delay = 0.5f / tuned_frequency - filter_delay;
  CONSTRAIN(target_delay, 4.0f, kReedPipeDelaySize - 4.0f);
  ParameterInterpolator delay_modulation(&delay_, target_delay, size);

  const bool blowing = parameters.trigger & \
      (TRIGGER_HIGH | TRIGGER_UNPATCHED);
  const float breath_pressure = 0.52f + \
      0.46f * parameters.timbre * parameters.timbre;
  const float target_breath = blowing ? breath_pressure : 0.0f;
  // MORPH is the reed's physical stiffness: its compliance (how far it moves
  // for a given pressure) falls exponentially from loose to stiff.
  const float target_reed_compliance = kReedPipeLoosestCompliance * \
      SemitonesToRatio(-kReedPipeComplianceRange * parameters.morph);
  const float target_breath_noise = 0.003f + \
      0.010f * (1.0f - parameters.morph);

  // HARMONICS moves a pickup along the bore and increases its contribution at
  // the ends of the control. Keeping this tap out of the feedback path changes
  // the even/odd balance without pulling the pitch anchor.
  const float target_pickup_position = \
      0.14f + 0.68f * parameters.harmonics;
  const float target_pickup_amount = 0.15f + 0.35f * \
      fabsf(2.0f * parameters.harmonics - 1.0f);

  ParameterInterpolator reflection_coefficient_modulation(
      &reflection_coefficient_, target_reflection_coefficient, size);
  ParameterInterpolator reflection_brightness_modulation(
      &reflection_brightness_, target_reflection_brightness, size);
  ParameterInterpolator reed_compliance_modulation(
      &reed_compliance_, target_reed_compliance, size);
  ParameterInterpolator breath_noise_modulation(
      &breath_noise_, target_breath_noise, size);
  ParameterInterpolator pickup_position_modulation(
      &pickup_position_, target_pickup_position, size);
  ParameterInterpolator pickup_amount_modulation(
      &pickup_amount_, target_pickup_amount, size);

  for (size_t i = 0; i < size; ++i) {
    float delay = delay_modulation.Next();
    const float reflection_coefficient = \
        reflection_coefficient_modulation.Next();
    float reflection_brightness = reflection_brightness_modulation.Next();
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    if (parameters.frequency_offset) {
      float instantaneous_frequency =
          frequency + parameters.frequency_offset[i];
      CONSTRAIN(instantaneous_frequency, 0.000001f, 0.24f);
      reflection_brightness =
          6.2832f * brightness_harmonic * instantaneous_frequency;
      CONSTRAIN(reflection_brightness, 0.02f, 0.90f);
      const float instantaneous_filter_delay = 0.88f *
          (1.0f - reflection_brightness) / reflection_brightness;
      delay = 0.5f / instantaneous_frequency - instantaneous_filter_delay;
      CONSTRAIN(delay, 4.0f, kReedPipeDelaySize - 4.0f);
    }
#endif
    const float reed_compliance = reed_compliance_modulation.Next();
    const float breath_noise = breath_noise_modulation.Next();
    const float pickup_position = pickup_position_modulation.Next();
    const float pickup_amount = pickup_amount_modulation.Next();
    breath_envelope_ += 0.018f * (target_breath - breath_envelope_);

    noise_state_ = noise_state_ * 1664525u + 1013904223u;
    const float noise = static_cast<float>(noise_state_ >> 9) * \
        (1.0f / 8388608.0f) - 1.0f;
    const float mouth_pressure = breath_envelope_ + noise * breath_noise * \
        breath_envelope_;

    const float delayed = bore_.Read(delay);
    return_filter_ += reflection_brightness * (delayed - return_filter_);
    const float pickup_wave = bore_.Read(max(2.0f, delay * pickup_position));
    const float returning = -reflection_coefficient * return_filter_;

    const float bore_pressure = outgoing_ + returning;
    const float pressure_difference = mouth_pressure - bore_pressure;
    // Only the oscillating part of the pressure difference moves the reed.
    // Letting the static breath term set the operating point too drove the
    // reed against its closed stop under hard blowing at high stiffness,
    // where it has no slope left and the note stopped dead. Anchoring the
    // rest position instead keeps the reed on the sloped part of its curve
    // at every setting, and lets stiffness span a much wider range.
    const float reed_drive = pressure_difference - breath_envelope_;
    // The reed's tip swings by its compliance times the drive, easing (a
    // cheap tanh, SoftClip) into both ends of its travel: fully open, and
    // shut against the lay. A loose reed swings far enough to reach both
    // every cycle and beats like a switch; a stiff one moves a little either
    // side of rest and closes only under hard blowing.
    const float swing = -reed_compliance * reed_drive;
    const float travel = swing > 0.0f
        ? 1.0f - kReedPipeRestOpening
        : kReedPipeRestOpening;
    float opening = kReedPipeRestOpening + travel * SoftClip(swing / travel);
    CONSTRAIN(opening, 0.0f, 1.0f);
    const float curvature = 1.0f - 0.18f * \
        min(1.5f, fabsf(pressure_difference));
    const float reed_flow = opening * pressure_difference * curvature;

    const float transient = excitation_ * 0.4f;
    excitation_ *= 0.982f;
    outgoing_ = SoftClip(returning + reed_flow + transient);
    bore_.Write(outgoing_);

    // OUT listens to the bore and its movable pickup; AUX exposes the reed
    // flow. Separate one-pole DC blockers remove the static mouth-pressure
    // solution without erasing low notes.
    const float pressure = (1.0f - pickup_amount) * \
        (outgoing_ + returning) + pickup_amount * pickup_wave;
    const float dc_out = pressure - out_dc_input_ + \
        0.9975f * out_dc_output_;
    out_dc_input_ = pressure;
    out_dc_output_ = dc_out;
    out[i] = 0.58f * SoftClip(dc_out);

    if ((PLAITS_STEREO_REED_PIPE && parameters.stereo)) {
      // OUT/AUX become L/R: a second pickup a fixed third of the bore away
      // from the movable one reads the same shared waveguide through the
      // identical blend, so the two taps always sit a fixed distance apart
      // (a plain mirror would collapse onto the first tap whenever HARMONICS
      // parks the pickup near the bore's midpoint). The R pickup reuses the
      // aux DC-blocker state and the reed-flow AUX is dropped.
      const float pickup_position_r = pickup_position > 0.5f
          ? pickup_position - 0.33f
          : pickup_position + 0.33f;
      const float pickup_wave_r = bore_.Read(
          max(2.0f, delay * pickup_position_r));
      const float pressure_r = (1.0f - pickup_amount) * \
          (outgoing_ + returning) + pickup_amount * pickup_wave_r;
      const float dc_aux_r = pressure_r - aux_dc_input_ + \
          0.9975f * aux_dc_output_;
      aux_dc_input_ = pressure_r;
      aux_dc_output_ = dc_aux_r;
      aux[i] = 0.58f * SoftClip(dc_aux_r);
    } else {
      const float dc_aux = reed_flow - aux_dc_input_ + \
          0.9975f * aux_dc_output_;
      aux_dc_input_ = reed_flow;
      aux_dc_output_ = dc_aux;
      // Reed flow is naturally much smaller than bore pressure. Give AUX enough
      // make-up gain to serve as a useful alternate output without changing the
      // nonlinear feedback path itself.
      aux[i] = 0.9f * SoftClip(2.8f * dc_aux);
    }
  }
}

}  // namespace plaits
