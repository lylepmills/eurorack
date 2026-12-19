// Copyright 2016 Emilie Gillet.
//
// Author: Emilie Gillet (emilie.o.gillet@gmail.com)
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// 
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
// 
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.
// 
// See http://creativecommons.org/licenses/MIT/ for more information.
//
// -----------------------------------------------------------------------------
//
// Swarm of sawtooths and sines.
//
// OUT: swarm of sawtooths. AUX: swarm of sine waves.
// alt firmware, stereo mode: the sawtooths are spread across the stereo
// field - the least detuned voices at the center, the most detuned at the
// edges - and the sine waves are not rendered.

#ifndef PLAITS_DSP_ENGINE_SWARM_ENGINE_H_
#define PLAITS_DSP_ENGINE_SWARM_ENGINE_H_

#include "stmlib/dsp/polyblep.h"
#include "stmlib/dsp/units.h"
#include "stmlib/utils/random.h"

#include "plaits/dsp/chords/chord_snap.h"
#include "plaits/dsp/engine/engine.h"
#include "plaits/dsp/oscillator/oscillator.h"
#include "plaits/dsp/oscillator/string_synth_oscillator.h"
#include "plaits/dsp/oscillator/sine_oscillator.h"
#include "plaits/resources.h"

namespace plaits {

const int kNumSwarmVoices = 8;
// The mono render takes the voices two at a time.
STATIC_ASSERT(kNumSwarmVoices % 2 == 0, swarm_voices_pair_up);

class SwarmGrainEnvelope {
 public:
  SwarmGrainEnvelope() { }
  ~SwarmGrainEnvelope() { }
  
  void Init() {
    from_ = 0.0f;
    interval_ = 1.0f;
    phase_ = 1.0f;
    fm_ = 0.0f;
    amplitude_ = 0.5f;
    previous_size_ratio_ = 0.0f;
    filter_coefficient_ = 0.0f;
  }
  
  inline void Step(float rate, bool burst_mode, bool start_burst) {
    bool randomize = false;
    if (start_burst) {
      phase_ = 0.5f;
      fm_ = 16.0f;
      randomize = true;
    } else {
      phase_ += rate * fm_;
      if (phase_ >= 1.0f) {
        phase_ -= static_cast<float>(static_cast<int>(phase_));
        randomize = true;
      }
    }
    
    if (randomize) {
      from_ += interval_;
      interval_ = stmlib::Random::GetFloat() - from_;
      // Randomize the duration of the grain.
      if (burst_mode) {
        fm_ *= 0.8f + 0.2f * stmlib::Random::GetFloat();
      } else {
        fm_ = 0.5f + 1.5f * stmlib::Random::GetFloat();
      }
    }
  }
  
  inline float frequency(float size_ratio) const {
    // We approximate two overlapping grains of frequencies f1 and f2
    // By a continuous tone ramping from f1 to f2. This allows a continuous
    // transition between the "grain cloud" and "swarm of glissandi" textures.
    if (size_ratio < 1.0f) {
      return 2.0f * (from_ + interval_ * phase_) - 1.0f;
    } else {
      return from_;
    }
  }
  
  inline float amplitude(float size_ratio) {
    float target_amplitude = 1.0f;
    if (size_ratio >= 1.0f) {
      float phase = (phase_ - 0.5f) * size_ratio;
      CONSTRAIN(phase, -1.0f, 1.0f);
      float e = Sine(0.5f * phase + 1.25f);
      target_amplitude = 0.5f * (e + 1.0f);
    }
    
    if ((size_ratio >= 1.0f) ^ (previous_size_ratio_ >= 1.0f)) {
      filter_coefficient_ = 0.5f;
    }
    filter_coefficient_ *= 0.95f;
    
    previous_size_ratio_ = size_ratio;
    ONE_POLE(amplitude_, target_amplitude, 0.5f - filter_coefficient_);
    return amplitude_;
  }
  
 private:
  float from_;
  float interval_;
  float phase_;
  float fm_;
  float amplitude_;
  float previous_size_ratio_;
  float filter_coefficient_;
  
  DISALLOW_COPY_AND_ASSIGN(SwarmGrainEnvelope);
};

// Keeps a product from being fused into the sum it feeds, so that it is
// rounded on its own as before.
#if defined(__arm__) && !defined(TEST)
#define PLAITS_SWARM_ROUNDED(x) __asm ("" : "+t" (x))
#else
#define PLAITS_SWARM_ROUNDED(x)
#endif

class AdditiveSawOscillator {
 public:
  AdditiveSawOscillator() { }
  ~AdditiveSawOscillator() { }

  inline void Init() {
    phase_ = 0.0f;
    next_sample_ = 0.0f;
    frequency_ = 0.01f;
    gain_ = 0.0f;
  }

  inline void Render(
      float frequency,
      float level,
      float* out,
      size_t size) {
    RenderInternal<false, false>(
        frequency, level, out, size, 0, NULL, 1.0f, 1.0f);
  }

  inline void Render(
      float frequency,
      float level,
      float* out,
      size_t size,
      uint32_t hard_sync) {
    if (hard_sync) {
      RenderInternal<true, false>(
          frequency, level, out, size, hard_sync, NULL, 1.0f, 1.0f);
    } else {
      RenderInternal<false, false>(
          frequency, level, out, size, 0, NULL, 1.0f, 1.0f);
    }
  }

  // alt firmware: stereo - each sample is multiply-accumulated into both
  // channels with a pair of pan gains, instead of going through a mono
  // buffer and a separate pan pass. The arithmetic is the same: the mono
  // buffer held exactly this voice's sample.
  inline void RenderStereo(
      float frequency,
      float level,
      float left_gain,
      float right_gain,
      float* left,
      float* right,
      size_t size,
      uint32_t hard_sync) {
    if (hard_sync) {
      RenderInternal<true, true>(
          frequency, level, left, size, hard_sync,
          right, left_gain, right_gain);
    } else {
      RenderInternal<false, true>(
          frequency, level, left, size, 0,
          right, left_gain, right_gain);
    }
  }

  // Two oscillators in one pass, for the mono swarm without hard sync: each
  // sample of `out` is that of `in`, plus this oscillator's term, then
  // `other`'s - the sums that two Render calls in turn make on a buffer
  // holding `in`, with one load and one store per sample instead of two.
  // `in` may be `out`.
  inline void RenderPair(
      AdditiveSawOscillator* other,
      float frequency,
      float level,
      float other_frequency,
      float other_level,
      const float* in,
      float* out,
      size_t size) {
    if (frequency >= kMaxFrequency) {
      frequency = kMaxFrequency;
    }
    if (other_frequency >= kMaxFrequency) {
      other_frequency = kMaxFrequency;
    }
    stmlib::ParameterInterpolator fm(&frequency_, frequency, size);
    stmlib::ParameterInterpolator gain(&gain_, level, size);
    stmlib::ParameterInterpolator other_fm(
        &other->frequency_, other_frequency, size);
    stmlib::ParameterInterpolator other_gain(
        &other->gain_, other_level, size);

    float next_sample = next_sample_;
    float phase = phase_;
    float other_next_sample = other->next_sample_;
    float other_phase = other->phase_;

    while (size--) {
      const float this_sample = Tick(fm.Next(), &phase, &next_sample);
      const float other_this_sample = Tick(
          other_fm.Next(), &other_phase, &other_next_sample);
      float sum = *in++;
      sum += (2.0f * this_sample - 1.0f) * gain.Next();
      sum += (2.0f * other_this_sample - 1.0f) * other_gain.Next();
      *out++ = sum;
    }
    phase_ = phase;
    next_sample_ = next_sample;
    other->phase_ = other_phase;
    other->next_sample_ = other_next_sample;
  }

  inline void RenderLinearFm(
      float frequency,
      float level,
      const float* frequency_offset,
      float* out,
      size_t size,
      uint32_t hard_sync) {
    if (!frequency_offset) {
      Render(frequency, level, out, size, hard_sync);
      return;
    }
    stmlib::ParameterInterpolator fm(&frequency_, frequency, size);
    stmlib::ParameterInterpolator gain(&gain_, level, size);
    while (size--) {
      if (hard_sync & 1) {
        phase_ = 0.0f;
      }
      hard_sync >>= 1;
      float f = fm.Next() + *frequency_offset++;
      CONSTRAIN(f, -kMaxFrequency, kMaxFrequency);
      phase_ += f;
      if (phase_ >= 1.0f) {
        phase_ -= 1.0f;
      } else if (phase_ < 0.0f) {
        phase_ += 1.0f;
      }
      *out++ += (2.0f * phase_ - 1.0f) * gain.Next();
    }
    next_sample_ = phase_;
  }

 private:
  template<bool process_hard_sync, bool stereo>
  inline void RenderInternal(
      float frequency,
      float level,
      float* out,
      size_t size,
      uint32_t hard_sync,
      float* right,
      float left_gain,
      float right_gain) {
    if (frequency >= kMaxFrequency) {
      frequency = kMaxFrequency;
    }
    stmlib::ParameterInterpolator fm(&frequency_, frequency, size);
    stmlib::ParameterInterpolator gain(&gain_, level, size);

    float next_sample = next_sample_;
    float phase = phase_;

    while (size--) {
      float this_sample = next_sample;

      const float frequency = fm.Next();

      if (process_hard_sync) {
        if (hard_sync & 1) {
          // Align every member of the swarm at the requested output-sample
          // boundary. Keep the pending polyBLEP contribution so a reset does
          // not discard the oscillator's antialiasing history.
          phase = 0.0f;
        }
        hard_sync >>= 1;
      }

      phase += frequency;
  
      // The next sample is the phase, less the blep past a wrap. (This was
      // 0, less the blep, plus the phase: the same sums without the zero,
      // which GCC reloaded from flash every sample. The blep is still
      // rounded before the phase is added.)
      // A wrap is the rare case: kept out of line, the common one falls
      // through, without the taken branches that refill the fetch from flash.
      if (__builtin_expect(phase >= 1.0f, 0)) {
        phase -= 1.0f;
        float t = phase / frequency;
        this_sample -= stmlib::ThisBlepSample(t);
        float next_blep = stmlib::NextBlepSample(t);
        PLAITS_SWARM_ROUNDED(next_blep);
        next_sample = phase - next_blep;
      } else {
        next_sample = phase;
      }
      if (stereo) {
        const float sample = (2.0f * this_sample - 1.0f) * gain.Next();
        *out++ += sample * left_gain;
        *right++ += sample * right_gain;
      } else {
        *out++ += (2.0f * this_sample - 1.0f) * gain.Next();
      }
    }
    phase_ = phase;
    next_sample_ = next_sample;
  }

  // One sample of RenderInternal's sawtooth, for RenderPair: the
  // phase advanced by `frequency`, the sample due now returned and the next
  // one left in `next_sample`.
  static inline float Tick(
      float frequency, float* phase, float* next_sample) {
    float this_sample = *next_sample;
    *phase += frequency;
    if (__builtin_expect(*phase >= 1.0f, 0)) {
      *phase -= 1.0f;
      float t = *phase / frequency;
      this_sample -= stmlib::ThisBlepSample(t);
      float next_blep = stmlib::NextBlepSample(t);
      PLAITS_SWARM_ROUNDED(next_blep);
      *next_sample = *phase - next_blep;
    } else {
      *next_sample = *phase;
    }
    return this_sample;
  }

  // Oscillator state.
  float phase_;
  float next_sample_;

  // For interpolation of parameters.
  float frequency_;
  float gain_;

  DISALLOW_COPY_AND_ASSIGN(AdditiveSawOscillator);
};

class SwarmVoice {
 public:
  SwarmVoice() { }
  ~SwarmVoice() { }
  
  void Init(float rank) {
    rank_ = rank;
    envelope_.Init();
    saw_.Init();
    sine_.Init();
  }
  
  // The grain envelope's step for this block: the voice's amplitude, and
  // its pitch above the played note, as semitones and a detuning ratio. The
  // engine steps every voice, snaps all their pitches to the chord in one
  // call, then renders the oscillators, whichever way they render.
  inline float Step(
      float density,
      bool burst_mode,
      bool start_burst,
      float spread,
      float size_ratio,
      float* semitones,
      float* detune) {
    envelope_.Step(density, burst_mode, start_burst);

    const float scale = 1.0f / kNumSwarmVoices;
    const float amplitude = envelope_.amplitude(size_ratio) * scale;

    const float expo_amount = envelope_.frequency(size_ratio);
    *semitones = 48.0f * expo_amount * spread * rank_;
    *detune = 1.0f + rank_ * (rank_ + 0.01f) * spread * 0.25f;
    return amplitude;
  }

  // The oscillators alone, at the pitch and amplitude Step gave: the
  // sawtooth into `saw`, the sine bank into `sine`.
  void RenderOscillators(
      float f0,
      float amplitude,
      float* saw,
      float* sine,
      size_t size,
      uint32_t hard_sync) {
    saw_.Render(f0, amplitude, saw, size, hard_sync);
    sine_.Render(f0, amplitude, sine, size, hard_sync);
  }

  // The same for this voice and `other` together, without hard sync: `saw`
  // and `sine` take `saw_in` and `sine_in` (which may be them), plus this
  // voice's terms, then the other's, as when the two voices rendered in turn.
  void RenderOscillatorsPair(
      SwarmVoice* other,
      float f0,
      float amplitude,
      float other_f0,
      float other_amplitude,
      const float* saw_in,
      const float* sine_in,
      float* saw,
      float* sine,
      size_t size) {
    saw_.RenderPair(
        &other->saw_, f0, amplitude, other_f0, other_amplitude,
        saw_in, saw, size);
    sine_.RenderAdditivePair(
        &other->sine_, f0, amplitude, other_f0, other_amplitude,
        sine_in, sine, size);
  }

  // alt firmware: stereo render without linear FM - the sawtooth only,
  // panned straight into both channels.
  void RenderSawStereo(
      float f0,
      float amplitude,
      float left_gain,
      float right_gain,
      float* left,
      float* right,
      size_t size,
      uint32_t hard_sync) {
    saw_.RenderStereo(
        f0, amplitude, left_gain, right_gain, left, right, size, hard_sync);
  }

  // The oscillators under linear FM, at the pitch and amplitude Step gave:
  // `root` is the played note's frequency and `f0` this voice's, whose ratio
  // scales the frequency offset.
  void RenderOscillatorsLinearFm(
      float root,
      float f0,
      float amplitude,
      const float* frequency_offset,
      float* saw,
      float* sine,
      size_t size,
      uint32_t hard_sync) {
    float scaled_offset[kMaxBlockSize];
    ScaleFrequencyOffset(root, f0, frequency_offset, scaled_offset, size);
    saw_.RenderLinearFm(
        f0, amplitude, scaled_offset, saw, size, hard_sync);
    sine_.RenderLinearFm(
        f0, amplitude, scaled_offset, sine, size, hard_sync);
  }

  // alt firmware: stereo render under linear FM - the sawtooth only, the
  // sine bank is skipped.
  void RenderSawLinearFm(
      float root,
      float f0,
      float amplitude,
      const float* frequency_offset,
      float* saw,
      size_t size,
      uint32_t hard_sync) {
    float scaled_offset[kMaxBlockSize];
    ScaleFrequencyOffset(root, f0, frequency_offset, scaled_offset, size);
    saw_.RenderLinearFm(
        f0, amplitude, scaled_offset, saw, size, hard_sync);
  }

 private:
  static inline void ScaleFrequencyOffset(
      float root,
      float f0,
      const float* frequency_offset,
      float* scaled_offset,
      size_t size) {
    const float ratio = f0 / (root > 1.0e-9f ? root : 1.0e-9f);
    for (size_t i = 0; i < size; ++i) {
      scaled_offset[i] = frequency_offset[i] * ratio;
    }
  }

  float rank_;

  SwarmGrainEnvelope envelope_;
  AdditiveSawOscillator saw_;
  FastSineOscillator sine_;
};

class SwarmEngine : public Engine {
 public:
  SwarmEngine() { }
  ~SwarmEngine() { }
  
  virtual void Init(stmlib::BufferAllocator* allocator);
  virtual void Reset();
  virtual void LoadUserData(const uint8_t* user_data) { }
  virtual void Render(const EngineParameters& parameters,
      float* out,
      float* aux,
      size_t size,
      bool* already_enveloped);
  virtual bool stereo_capable() const { return PLAITS_STEREO_SWARM; }
#if PLAITS_BUILD_ENABLE_SYNC_INPUT
  virtual bool hard_sync_capable() const { return true; }
#endif
  virtual bool linear_tzfm_capable() const { return true; }

 private:
  SwarmVoice* swarm_voice_;
  ChordSnap chord_snap_;
  
  DISALLOW_COPY_AND_ASSIGN(SwarmEngine);
};

}  // namespace plaits

#endif  // PLAITS_DSP_ENGINE_SWARM_ENGINE_H_
