// Copyright 2012 Emilie Gillet.
// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Braids' PLUK: round-robin Karplus-Strong voices, four where Braids has
// three.

#include "plaits/dsp/engine2/plucked_engine.h"

#include <algorithm>
#include <cmath>

#include "plaits/build_config.h"
#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/parameter_interpolator.h"
#include "stmlib/utils/random.h"

namespace plaits {

using namespace std;
using namespace stmlib;

const float kPluckedPan[] = { 0.1f, 0.37f, 0.63f, 0.9f };

namespace {

// The struck period for one voice, clamped to what the fixed-size delay
// line can hold (SPEC R6: reciprocal of NoteToFrequency, never multiplied
// by kCorrectedSampleRate). `frequency` is the played note's frequency times
// the strike's chord-tone ratio.
inline float PluckedPeriod(float frequency) {
  float period = 1.0f / max(frequency, 1e-7f);
  CONSTRAIN(period, kPluckedMinPeriod, kPluckedDelaySize - 4.0f);
  return period;
}

// Mirrors the shift search at digital_oscillator.cc:1099-1105: the smallest
// power-of-two buffer Braids would pick for this pitch, which is >= the true
// period but not equal to it (a coarse, power-of-two-only quantisation).
// Used ONLY to scale COLOR's excitation-length fraction the way Braids
// scales it against its own `size`, not against the true period the way the
// delay-line reads (PluckedPeriod) do -- using the true period there instead
// measured 10-15% short at COLOR extremes and read audibly duller/quieter
// through the harmonic-rich mid band than Braids in every case, corrected by
// this.
inline float PluckedQuantizedSize(float frequency) {
  float doubled_increment = frequency * 4294967296.0f;
  float size = 1024.0f;
  while (doubled_increment > 8388608.0f) {
    doubled_increment *= 0.5f;
    size *= 0.5f;
  }
  CONSTRAIN(size, 8.0f, static_cast<float>(kPluckedDelaySize));
  return size;
}

// The string's two loop taps, at the period and one sample before, share one
// fraction, so its Hermite weights are worked out once per block.
struct LoopTaps {
  size_t integral;
  float weight[4];

  inline void Set(float period) {
    integral = static_cast<size_t>(period);
    const float f = period - static_cast<float>(integral);
    const float f2 = f * f;
    const float f3 = f2 * f;
    weight[0] = f2 - 0.5f * (f + f3);
    weight[1] = 1.0f - 2.5f * f2 + 1.5f * f3;
    weight[2] = 0.5f * f + 2.0f * f2 - 1.5f * f3;
    weight[3] = 0.5f * (f3 - f2);
  }
};

// Level trim over TWIST, in tenths of the knob. The string's loop filter
// passes a dark burst and sheds a bright one, so the rung level moved by 7 dB
// either way; this undoes the average, measured over notes 36-72 and Damping
// 0.3-0.7.
const float kPluckedToneTrimDb[11] = {
  -7.32f, -7.62f, -6.60f, -4.58f, -1.99f, 0.0f,
  3.34f, 4.80f, 5.74f, 6.30f, 6.57f
};

const float kPluckedDbToSemitones = 1.9931569f;  // 12 * log2(10) / 20

}  // namespace

void PluckedEngine::Init(BufferAllocator* allocator) {
  chords_.Init(allocator);
  for (int v = 0; v < kNumPluckVoices; ++v) {
    delay_line_[v].Init(allocator->Allocate<float>(kPluckedDelaySize));
  }
  Reset();
}

void PluckedEngine::Reset() {
  for (int v = 0; v < kNumPluckVoices; ++v) {
    delay_line_[v].Reset();
    period_[v] = kPluckedDelaySize * 0.25f;
    min_period_[v] = kPluckedMinPeriod;
    excitation_remaining_[v] = 0.0f;
    burst_lowpass_[v] = 0.0f;
    burst_previous_[v] = 0.0f;
  }
  UpdateTone(0.5f);
  active_voice_ = 0;
  chords_.Reset();
  slot_count_ = 0;
  slot_ = -1;
  tone_counter_ = 0;
  active_ratio_ = 1.0f;
  ever_struck_ = false;
  loss_frac_ = 0.0f;
  update_probability_frac_ = 1.0f;
}

// TWIST: Tone, the colour of the noise burst that plucks the string.
void PluckedEngine::UpdateTone(float twist) {
  tone_ = twist;
  tone_lowpass_ = 1.0f;
  tone_difference_ = 0.0f;
  tone_gain_ = 1.0f;
  if (twist == 0.5f) {
    return;  // White noise, as Braids.
  }
  if (twist < 0.5f) {
    // Darker: a one-pole low-pass whose cutoff falls seven octaves from
    // 24 kHz, faded in over the first tenth of the travel.
    const float amount = (0.5f - twist) * 2.0f;
    const float pole = SemitonesToRatio(
        -kPluckedToneOpenPole * SemitonesToRatio(-84.0f * amount));
    tone_lowpass_ = 1.0f - pole * min(1.0f, amount * 10.0f);
    tone_gain_ = Sqrt((2.0f - tone_lowpass_) / tone_lowpass_);
  } else {
    // Brighter: a first difference, mixed in fast off noon.
    const float amount = (twist - 0.5f) * 2.0f;
    tone_difference_ = 0.95f * Sqrt(amount);
    tone_gain_ = 1.0f / Sqrt(1.0f + tone_difference_ * tone_difference_);
  }
  const float x = twist * 10.0f;
  int i = static_cast<int>(x);
  CONSTRAIN(i, 0, 9);
  const float trim = kPluckedToneTrimDb[i] +
      (kPluckedToneTrimDb[i + 1] - kPluckedToneTrimDb[i]) *
      (x - static_cast<float>(i));
  tone_gain_ *= SemitonesToRatio(trim * kPluckedDbToSemitones);
}

int PluckedEngine::SelectChord(
    const EngineParameters& parameters, float* ratios) {
  // Slot 0 is unison; slots 1..N are the table's chords. The quantizer's
  // hysteresis and the x1.02 reach match ChordBank::set_chord, the way every
  // other chord engine walks a table.
  const int slot_count =
      ChordBank::table_size(parameters.chord_set_option) + 1;
  if (slot_count != slot_count_) {
    slot_count_ = slot_count;
    slot_quantizer_.Init(slot_count, 0.075f, false);
  }
  const int slot = slot_quantizer_.Process(parameters.morph * 1.02f);
  if (slot != slot_) {
    slot_ = slot;
    tone_counter_ = 0;
  }

  if (slot == 0) {
    ratios[0] = 1.0f;
    return 1;
  }
  chords_.set_chord_index(slot - 1, parameters.chord_set_option);
  int count = chords_.num_notes();
  CONSTRAIN(count, 1, kChordNumNotes);
  // A one-tone chord ("Octave" in the stock table) would only repeat the
  // unison slot; sound its stored octave as a second tone.
  if (count == 1 && chords_.ratio(kChordNumNotes - 1) > 1.01f) {
    ratios[0] = chords_.ratio(0);
    ratios[1] = chords_.ratio(kChordNumNotes - 1);
    return 2;
  }
  for (int i = 0; i < count; ++i) {
    ratios[i] = chords_.ratio(i);
  }
  return count;
}

void PluckedEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  *already_enveloped = false;

  const bool stereo = PLAITS_STEREO_PLUCKED && parameters.stereo;

  // TIMBRE: Damping, two regimes split at TIMBRE 0.5
  // (digital_oscillator.cc:1125-1136). The pitch term reads the CURRENT
  // played note, unspread -- Braids' `loss` is computed from the globally
  // played pitch, not each voice's own struck pitch (header RATE note).
  const float frequency = NoteToFrequency(parameters.note);
  float loss_pitch_term = kPluckedLossPitchBase -
      frequency * kPluckedLossFreqScale;
  CONSTRAIN(loss_pitch_term, kPluckedLossPitchFloor, kPluckedLossPitchBase);

  const float p0 = parameters.timbre * kPluckedParamFull;
  float target_update_probability;
  float target_loss_raw;
  if (p0 < kPluckedTimbreHalf) {
    target_update_probability = kPluckedUpdateProbabilityFull;
    target_loss_raw = loss_pitch_term *
        (kPluckedTimbreHalf - p0) / kPluckedTimbreHalf;
  } else {
    target_update_probability = kPluckedUpdateProbabilityBase -
        p0 * kPluckedUpdateProbabilitySlope;
    target_loss_raw = 0.0f;
  }
  float target_loss_frac = target_loss_raw / kPluckedLossFull;
  float target_update_frac = target_update_probability /
      kPluckedProbabilityFull;
  CONSTRAIN(target_update_frac, 0.0f, 1.0f);

  if (parameters.twist != tone_) {
    UpdateTone(parameters.twist);
  }

  ParameterInterpolator loss_modulation(&loss_frac_, target_loss_frac, size);
  ParameterInterpolator update_modulation(
      &update_probability_frac_, target_update_frac, size);

  // MORPH: Chord. Fully CCW is unison, reproducing the module (and
  // inharmonic-string) exactly; the rest of the knob walks the chord table.
  float chord[kChordNumNotes];
  const int chord_length = SelectChord(parameters, chord);

  // TRIGGER_UNPATCHED has no Braids equivalent (the module always strikes
  // from its own trigger). Without this the engine renders pure SILENCE
  // with nothing patched to TRIG -- every sample of output here comes from
  // a strike. Follows the sibling stock engines' "unpatched fires once"
  // convention (struck_bell_engine.cc:65-70, struck_drum_engine.cc:84-89,
  // snare_engine.cc:171-177).
  const bool unpatched = (parameters.trigger & TRIGGER_UNPATCHED) != 0;
  const bool rising_edge = (parameters.trigger & TRIGGER_RISING_EDGE) != 0;
  const bool self_strike = unpatched && !ever_struck_;

  if (rising_edge || self_strike) {
    // Successive strikes play the chord's tones in turn, from its first. Each
    // tone owns a string, so a chord's tones all ring out together; in unison
    // the strings take turns.
    active_voice_ = chord_length > 1
        ? tone_counter_ % chord_length
        : (active_voice_ + 1) % kNumPluckVoices;
    active_ratio_ = chord[tone_counter_ % chord_length];
    ++tone_counter_;

    const float struck_period = PluckedPeriod(frequency * active_ratio_);
    period_[active_voice_] = struck_period;
    min_period_[active_voice_] = struck_period * 0.5f;

    // COLOR: Pluck, read once at strike time
    // (digital_oscillator.cc:1110-1112, 1114).
    const float p1 = parameters.harmonics * kPluckedParamFull;
    const float width = kPluckedWidthGain * p1;
    float excitation_fraction = (kPluckedWidthBase + width) /
        kPluckedWidthFull;
    CONSTRAIN(excitation_fraction, 0.0f, 1.0f);
    const float quantized_size = PluckedQuantizedSize(
        frequency * active_ratio_);
    excitation_remaining_[active_voice_] = max(
        1.0f, excitation_fraction * quantized_size);
    burst_lowpass_[active_voice_] = 0.0f;
    burst_previous_[active_voice_] = 0.0f;
    ever_struck_ = true;
  }

  // Continuous pitch tracking for the currently active voice only
  // (digital_oscillator.cc:1120-1122): follows the played note upward by
  // at most an octave above where it was struck, unclamped downward. The
  // other voices stay frozen at whatever pitch they were struck with.
  {
    float tracked = PluckedPeriod(frequency * active_ratio_);
    tracked = max(tracked, min_period_[active_voice_]);
    period_[active_voice_] = tracked;
  }

  LoopTaps taps[kNumPluckVoices];
  for (int v = 0; v < kNumPluckVoices; ++v) {
    taps[v].Set(period_[v]);
  }

  if (stereo) {
    fill(&out[0], &out[size], 0.0f);
    fill(&aux[0], &aux[size], 0.0f);
  }

  for (size_t i = 0; i < size; ++i) {
    const float loss_frac = loss_modulation.Next();
    const float update_frac = update_modulation.Next();
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
    if (parameters.frequency_offset) {
      float instantaneous_frequency =
          frequency + parameters.frequency_offset[i];
      instantaneous_frequency *= active_ratio_;
      instantaneous_frequency = max(instantaneous_frequency, 1e-7f);
      float tracked_period = 1.0f / instantaneous_frequency;
      CONSTRAIN(
          tracked_period, kPluckedMinPeriod, kPluckedDelaySize - 4.0f);
      period_[active_voice_] = max(
          tracked_period, min_period_[active_voice_]);
      taps[active_voice_].Set(period_[active_voice_]);
    }
#endif

    float voice_sample[kNumPluckVoices];
    float sum_out = 0.0f;
    float sum_aux = 0.0f;

    for (int v = 0; v < kNumPluckVoices; ++v) {
      float sample;
      if (excitation_remaining_[v] > 0.0f) {
        // digital_oscillator.cc:1149-1151: 25% of the content about to be
        // evicted blended with 75% fresh noise -- on a fresh voice the old
        // content is silence, so this is 0.75x full-scale noise, not 1.0x.
        const float white = static_cast<float>(Random::GetSample()) *
            (1.0f / 32768.0f);
        ONE_POLE(burst_lowpass_[v], white, tone_lowpass_);
        const float noise = tone_gain_ *
            (burst_lowpass_[v] - tone_difference_ * burst_previous_[v]);
        burst_previous_[v] = white;
        const float old = delay_line_[v].Read(period_[v]);
        const float excited = 0.25f * old + 0.75f * noise;
        delay_line_[v].Write(excited);
        sample = excited;
        excitation_remaining_[v] -= 1.0f;
        sum_aux += excited;
      } else {
        float a, b;
        delay_line_[v].ReadWeightedPair(
            taps[v].integral, taps[v].weight, &a, &b);
        const float filtered = 0.5f * (a + b) * (1.0f - loss_frac);
        const float gate = Random::GetFloat();
        const float value = (gate < update_frac) ? filtered : a;
        delay_line_[v].Write(value);
        sample = value;
      }
      voice_sample[v] = sample;
      sum_out += sample;
    }

    if (stereo) {
      for (int v = 0; v < kNumPluckVoices; ++v) {
        float left_gain, right_gain;
        StereoPanGains(kPluckedPan[v], &left_gain, &right_gain);
        out[i] += voice_sample[v] * left_gain;
        aux[i] += voice_sample[v] * right_gain;
      }
      CONSTRAIN(out[i], -1.0f, 1.0f);
      CONSTRAIN(aux[i], -1.0f, 1.0f);
    } else {
      CONSTRAIN(sum_out, -1.0f, 1.0f);
      CONSTRAIN(sum_aux, -1.0f, 1.0f);
      out[i] = sum_out;
      aux[i] = sum_aux;
    }
  }
}

}  // namespace plaits
