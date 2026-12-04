// Copyright 2012 Emilie Gillet.
// Copyright 2018 Tom Burns.
// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Shared scale-degree machinery for the two Braids Renaissance ports,
// `diatonic-chord` and `scale-stack`.
//
// Upstream is Tom Burns' Braids Renaissance (boourns/eurorack-renaissance),
// whose CHORD_* and STACK_* models both funnel into one
// DigitalOscillator::renderChord: voice 0 plays the root, and every other voice
// is placed at a SCALE DEGREE above it, resolved through Braids' built-in
// quantizer codebook. That is the whole idea, and it is what separates these
// from Plaits' own `chords` engine -- the chord's quality is not stored
// anywhere, it falls out of where the played note lands in the scale, so one
// knob position gives Cmaj7 on the tonic and Am7 on the sixth.
//
// Plaits has no quantizer and no scale setting, so the scale bank is compiled
// into the engine and MACRO selects its entries. Hosted builds can supply one
// to sixteen scales; ordinary builds retain the original eight. In a
// pentatonic, whole-tone, or microtonal scale a "third" is not a 12-TET third,
// and the chord shapes bend accordingly.
//
// SCALE PITCHES USE BRAIDS' 1/128-SEMITONE UNITS. Keeping the source precision
// is what makes the raga-derived scales genuinely microtonal; an int8 semitone
// table silently rounds away the feature this prototype is meant to audition.
//
// THE ROOT IS C. Braids resolved the scale against the quantizer's own root;
// here degree 0 is the nearest scale tone at or below the played note measured
// from C, which is the same convention Braids shipped with by default.
//
// FINE PITCH SURVIVES QUANTISATION. Braids kept `fm = pitch_ -
// codebook_[index]` and added it back to every voice, so bends and FM moved the
// whole chord rather than being swallowed by the quantizer. The residual here
// does the same job.

#ifndef PLAITS_DSP_ENGINE2_SCALE_VOICES_H_
#define PLAITS_DSP_ENGINE2_SCALE_VOICES_H_

#include "stmlib/stmlib.h"

#include "plaits/dsp/dsp.h"
#include "plaits/dsp/engine/engine.h"

namespace plaits {

const int kScaleVoicesMaxDegrees = 12;  // Any 12-TET set, up to Chromatic.
const int kScaleVoicesMaxVoices = 6;
const int kScaleVoicesUnitsPerSemitone = 128;
const int kScaleVoicesUnitsPerOctave = 12 * kScaleVoicesUnitsPerSemitone;

// Widest reach either engine asks for: `scale-stack` at its top span places its
// last voice 4 * 16 = 64 degrees up, which in a pentatonic scale is nearly 13
// octaves. Voices past the audible range are dropped rather than aliased.
const int kScaleVoicesMaxDegreeOffset = 64;

// TIMBRE's ensemble detune, in cents, applied symmetrically (+ to one voice, -
// to the next) so the chord itself stays in tune while the voices beat.
const float kScaleVoicesMaxDetuneCents = 25.0f;

// Renaissance drove its sine model through Braids' `ws_sine_fold` waveshaper
// with a gain running 2048..32768. This is the same move: TIMBRE folds, and
// only in the sine region, which is exactly where upstream put it.
const float kScaleVoicesMaxFoldDrive = 4.0f;

// Voices above this normalised frequency are muted rather than rendered. A
// naive saw at 0.45 of the sample rate is nothing but alias.
const float kScaleVoicesMaxVoiceFrequency = 0.45f;

struct Scale {
  int16_t pitches[kScaleVoicesMaxDegrees];
  int num_degrees;
};

// The recipe's MACRO positions, in order.
extern const int kScaleVoicesNumScales;
extern const Scale kScaleVoicesScales[];

// Resolves a played note onto the scale: returns the index of the nearest
// scale degree (counting across octaves, so degree n + num_degrees is one
// octave up) and writes the leftover semitones to `residual`.
int QuantizeToScale(float note, int scale, float* residual);

// The MIDI note of an absolute scale degree.
float ScaleDegreeToNote(int degree, int scale);

// Stereo placement of the voicing, used when `stereo` is set. The root stays
// in the centre -- it is also what mono_aux carries, so the third output is
// the centre of the image -- and the other voices alternate left and right in
// voicing order, each pair a little wider than the one below it. Equal-power
// gains with the mix level folded in.
const float kScaleVoicesStereoSpread[kScaleVoicesMaxVoices] = {
  0.0f, 0.25f, 0.25f, 0.33f, 0.33f, 0.4f
};

inline void ScaleVoicePanGains(int voice, float mix, float* left, float* right) {
  float position = 0.5f;
  if (voice > 0) {
    const float spread = kScaleVoicesStereoSpread[voice];
    position += (voice & 1) ? -spread : spread;
  }
  StereoPanGains(position, left, right);
  *left *= mix;
  *right *= mix;
}

// A bank of oscillators shared by the four classical scale models and their
// dedicated wavetable counterparts. Naive rather than
// band-limited on purpose: Braids rendered these models with plain phase
// accumulators, that raw stacked-oscillator sound is the engine's identity, and
// six band-limited voices would not fit the CPU budget in any case. What the
// original could lean on and this cannot is its 96 kHz sample rate, so the two
// waveforms with a real discontinuity get a PolyBLEP -- a few operations per
// wrap, far cheaper than a full BLEP oscillator, and enough to keep the top of
// the waveform axis from turning to gravel an octave down from where Braids
// did.
class ScaleVoiceBank {
 public:
  ScaleVoiceBank() { }
  ~ScaleVoiceBank() { }

  void Init();
  void Reset();

  // QuantizeToScale(), remembering the last answer: it searches three octaves
  // of degrees, and a held note asks the same question every block.
  inline int Quantize(float note, int scale, float* residual) {
    if (!quantized_ || note != quantized_note_ || scale != quantized_scale_) {
      quantized_root_ = QuantizeToScale(note, scale, &quantized_residual_);
      quantized_note_ = note;
      quantized_scale_ = scale;
      quantized_ = true;
    }
    *residual = quantized_residual_;
    return quantized_root_;
  }

  // `notes` holds `num_voices` MIDI notes; voice 0 is the root and is the one
  // written to `aux`. `waveform` runs sine -> triangle -> saw -> square;
  // `detune_cents` and `fold` come off TIMBRE.
  void Render(
      const float* notes,
      int num_voices,
      float waveform,
      float detune_cents,
      float fold,
      float* out,
      float* aux,
      size_t size,
      bool stereo = false,
      float* mono_aux = NULL);

  // Positive-frequency, per-sample transposition of the whole scale-derived
  // voicing. The offset is expressed at the played root; every upper voice
  // follows by its existing frequency ratio.
  void RenderFrequencyOffset(
      const float* notes,
      int num_voices,
      float waveform,
      float detune_cents,
      float fold,
      const float* root_frequency_offset,
      float* out,
      float* aux,
      size_t size,
      bool stereo = false,
      float* mono_aux = NULL);

  // The dedicated WTCH/WTx6 path. MORPH supplies `scan`; TIMBRE remains an
  // independent spread control through `detune_cents`.
  void RenderWavetable(
      const float* notes,
      int num_voices,
      float scan,
      float detune_cents,
      float* out,
      float* aux,
      size_t size,
      bool stereo = false,
      float* mono_aux = NULL);

  void RenderWavetableFrequencyOffset(
      const float* notes,
      int num_voices,
      float scan,
      float detune_cents,
      const float* root_frequency_offset,
      float* out,
      float* aux,
      size_t size,
      bool stereo = false,
      float* mono_aux = NULL);

 private:
  bool quantized_;
  float quantized_note_;
  int quantized_scale_;
  int quantized_root_;
  float quantized_residual_;
  float phase_[kScaleVoicesMaxVoices];
  float dc_in_;
  float dc_out_;
  float dc_aux_in_;
  float dc_aux_out_;
  float dc_right_in_;
  float dc_right_out_;

  DISALLOW_COPY_AND_ASSIGN(ScaleVoiceBank);
};

}  // namespace plaits

#endif  // PLAITS_DSP_ENGINE2_SCALE_VOICES_H_
