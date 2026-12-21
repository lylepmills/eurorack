// Copyright 2021 Emilie Gillet.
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
// Wave terrain synthesis.

#include "plaits/dsp/engine2/wave_terrain_engine.h"
#include "plaits/dsp/integrated_wavetable.h"

#include <cmath>
#include <algorithm>

#include "plaits/build_config.h"
#include "plaits/dsp/oscillator/wavetable_oscillator.h"

#if PLAITS_BUILD_ENABLE_SYNC_INPUT
#define PLAITS_HARD_SYNC_EVENTS(parameters) ((parameters).hard_sync)
#else
#define PLAITS_HARD_SYNC_EVENTS(parameters) 0u
#endif

namespace plaits {

using namespace std;
using namespace stmlib;

void WaveTerrainEngine::Init(BufferAllocator* allocator) {
  path_.Init();
  offset_ = 0.0f;
  y_offset_ = 0.0f;
  terrain_ = 0.0f;
  temp_buffer_ = allocator->Allocate<float>(kMaxBlockSize * 8);
#if PLAITS_HAS_TERRAIN_BANK
  terrain_bank_ = NULL;
#endif
  user_terrain_ = NULL;
}

void WaveTerrainEngine::Reset() {
  
}

inline float TerrainLookup(float x, float y, const int8_t* terrain) {
  const int terrain_size = 64;
  const float value_scale = 1.0f / 128.0f;
  const float coord_scale = float(terrain_size - 2) * 0.5f;

  x = (x + 1.0f) * coord_scale;
  y = (y + 1.0f) * coord_scale;

  MAKE_INTEGRAL_FRACTIONAL(x);
  MAKE_INTEGRAL_FRACTIONAL(y);
  
  float xy[2];
  
  terrain += y_integral * terrain_size;
  xy[0] = InterpolateWave(terrain, x_integral, x_fractional);
  terrain += terrain_size;
  xy[1] = InterpolateWave(terrain, x_integral, x_fractional);
  return (xy[0] + (xy[1] - xy[0]) * y_fractional) * value_scale;
}

// The derivative of an integrated wave between two of its samples: with a, b
// and c the samples from the index on, (b - a) + (c - b - b + a) * t. Both
// differences are taken in integers, which is exact, as it was in floats; the
// M4 does each in one instruction, from two loads instead of three. The waves
// are in flash, where every load costs wait states.
inline float InterpolateIntegratedWave(const int16_t* wave, float t) {
  const uint32_t pair = *reinterpret_cast<const SamplePair*>(wave);
  const int32_t c = wave[2];
  int32_t slope;
  int32_t curve;
#if defined(__arm__)
  __asm ("smusd %0, %1, %2" : "=r" (slope) : "r" (pair), "r" (0xffffffffu));
  __asm ("smlad %0, %1, %2, %3"
      : "=r" (curve) : "r" (pair), "r" (0xfffe0001u), "r" (c));
#else
  const int32_t a = static_cast<int16_t>(pair);
  const int32_t b = static_cast<int32_t>(pair) >> 16;
  slope = b - a;
  curve = c - b - b + a;
#endif
  return static_cast<float>(slope) + static_cast<float>(curve) * t;
}

// Lookup from the wavetable data re-interpreted as a terrain. :facepalm:
// The wavetables are stored in integrated form, and differentiated here to
// recover the original waveform.
inline float TerrainLookupWT(float x, float y, const int16_t* waves) {
  const int table_size = 128;
  const int table_size_full = table_size + 4;  // Includes 4 wrapped samples
  const int num_waves = 64;
  const float value_scale = 1.0f / 1024.0f;
  const float sample = (y + 1.0f) * (0.5f * float(table_size));
  const float wt = (x + 1.0f) * (0.5f * float(num_waves - 1));
  
  MAKE_INTEGRAL_FRACTIONAL(sample);
  MAKE_INTEGRAL_FRACTIONAL(wt);
  
  waves += wt_integral * table_size_full + sample_integral;
  const float xy_0 = InterpolateIntegratedWave(waves, sample_fractional);
  const float xy_1 = InterpolateIntegratedWave(
      waves + table_size_full, sample_fractional);
  return (xy_0 + (xy_1 - xy_0) * wt_fractional) * value_scale;
}

// Sine(), with one address computed for both of its table reads (GCC 4.8 makes
// two): the analytic terrains take two sines at every point.
inline float TerrainSine(float phase) {
  phase -= static_cast<float>(static_cast<int32_t>(phase));
  phase *= kSineLUTSize;
  MAKE_INTEGRAL_FRACTIONAL(phase);
  const float* entry = lut_sine + phase_integral;
#if defined(__arm__)
  __asm ("" : "+r" (entry));
#endif
  const float a = entry[0];
  const float b = entry[1];
  return a + (b - a) * phase_fractional;
}

inline float Squash(float x, float a) {
  x *= a;
  return x / (1.0f + fabsf(x));
}

#if PLAITS_HAS_TERRAIN_BANK
#define PLAITS_FACTORY_TERRAINS PLAITS_WAVE_TERRAIN_FACTORY_MASK
#else
#define PLAITS_FACTORY_TERRAINS 0xff
#endif

// One loop per terrain, rather than a choice of terrain at every point: each
// loop keeps its own constants in registers.
#define RENDER_TERRAIN(height) \
  for (size_t i = 0; i < size; ++i) { \
    const float x = path_x[i]; \
    const float y = path_y[i]; \
    z[i] = height; \
  } \
  return;

__attribute__((noinline, optimize("no-unroll-loops")))
void WaveTerrainEngine::RenderTerrain(
    int terrain_index,
    const float* path_x,
    const float* path_y,
    float* z,
    size_t size) {
  const int8_t* data = NULL;
  int type = terrain_index;
#if PLAITS_HAS_TERRAIN_BANK
  if (terrain_bank_) {
    if (terrain_index < 0 || terrain_index >= int(terrain_bank_->size)) {
      type = -1;
    } else {
      type = terrain_bank_->types[terrain_index];
      if (type == WAVE_TERRAIN_CUSTOM) {
        data = terrain_bank_->data[terrain_index];
      } else if (type == WAVE_TERRAIN_NATIVE) {
        const WaveTerrainFunction function =
            terrain_bank_->functions[terrain_index];
        if (function) {
          RENDER_TERRAIN(function(x, y));
        }
      }
    }
  } else if (type == 8) {
    data = user_terrain_;
  }
#else
  if (type == 8) {
    data = user_terrain_;
  }
#endif  // PLAITS_HAS_TERRAIN_BANK
  if (data) {
    RENDER_TERRAIN(TerrainLookup(x, y, data));
  }

  // The Sine function only works for a positive argument.
  // Thus, all calls to Sine include a positive offset of the argument!
#if PLAITS_FACTORY_TERRAINS & 0x1f
  const float k = 4.0f;
#endif
  switch (type) {
#if PLAITS_FACTORY_TERRAINS & 0x01
    case 0:
      RENDER_TERRAIN((Squash(TerrainSine(k + x * 1.273f), 2.0f) -
          TerrainSine(k + y * (x + 1.571f) * 0.637f)) * 0.57f);
#endif
#if PLAITS_FACTORY_TERRAINS & 0x02
    case 1:
      RENDER_TERRAIN(TerrainSine(k + TerrainSine(k + (x + y) * 0.637f) /
          (0.2f + (x * y) * (x * y)) * 0.159f));
#endif
#if PLAITS_FACTORY_TERRAINS & 0x04
    case 2:
      RENDER_TERRAIN(TerrainSine(k + TerrainSine(k + 2.387f * (x * y)) /
          (0.350f + (x * y) * (x * y)) * 0.159f));
#endif
#if PLAITS_FACTORY_TERRAINS & 0x08
    case 3:
      RENDER_TERRAIN(TerrainSine(k + (x * y) /
          (2.0f + fabsf(5.0f * ((x - 0.25f) * (y + 0.25f)))) * 6.366f));
#endif
#if PLAITS_FACTORY_TERRAINS & 0x10
    case 4:
      RENDER_TERRAIN(TerrainSine(
          0.159f / (0.170f + fabsf(y - 0.25f)) +
          0.477f / (0.350f + fabsf((x + 0.5f) * (y + 1.5f))) + k));
#endif
  }
  
  // Only the wavetable banks that the mask names: a bank is 17 KB, and naming
  // one here links it into every build with this engine.
  const int16_t* waves = NULL;
#if PLAITS_FACTORY_TERRAINS & 0x20
  if (type == 5) waves = FactoryIntegratedWavetableBank(2);
#endif
#if PLAITS_FACTORY_TERRAINS & 0x40
  if (type == 6) waves = FactoryIntegratedWavetableBank(1);
#endif
#if PLAITS_FACTORY_TERRAINS & 0x80
  if (type == 7) waves = FactoryIntegratedWavetableBank(0);
#endif
  if (waves) {
    RENDER_TERRAIN(TerrainLookupWT(x, y, waves));
  }
  fill(&z[0], &z[size], 0.0f);
}

#undef RENDER_TERRAIN
#undef PLAITS_FACTORY_TERRAINS

__attribute__((optimize("no-unroll-loops")))
void WaveTerrainEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  const size_t kOversampling = 2;
  const float kScale = 1.0f / float(kOversampling);

  float* path_x = &temp_buffer_[0];
  float* path_y = &temp_buffer_[kOversampling * size];
  
  const float f0 = NoteToFrequency(parameters.note);
  const float attenuation = max(1.0f - 8.0f * f0, 0.0f);
  const float radius = 0.1f + 0.9f * parameters.timbre * attenuation * \
      (2.0f - attenuation);

  // Use the "magic sine" algorithm to generate sin and cos functions for the
  // trajectory coordinates.
  const uint32_t hard_sync = PLAITS_HARD_SYNC_EVENTS(parameters);
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
  if (parameters.frequency_offset) {
    float frequency_offset[kMaxBlockSize * kOversampling];
    for (size_t i = 0; i < size; ++i) {
      const float offset = parameters.frequency_offset[i] * kScale;
      frequency_offset[kOversampling * i] = offset;
      frequency_offset[kOversampling * i + 1] = offset;
    }
    path_.RenderQuadratureLinearFm(
        f0 * kScale,
        radius,
        frequency_offset,
        path_x,
        path_y,
        size * kOversampling,
        hard_sync,
        kOversampling);
  } else {
#endif
  path_.RenderQuadrature(
      f0 * kScale,
      radius,
      path_x,
      path_y,
      size * kOversampling,
      hard_sync,
      kOversampling);
#if PLAITS_BUILD_FREQUENCY_OFFSET_FM
  }
#endif
  
  ParameterInterpolator offset(&offset_, 1.9f * parameters.morph - 1.0f, size);
  ParameterInterpolator y_offset(
      &y_offset_, 1.9f * parameters.twist - 0.95f, size);
#if PLAITS_HAS_TERRAIN_BANK
  int num_terrains = terrain_bank_
      ? int(terrain_bank_->size)
      : (user_terrain_ ? 9 : 8);
  if (num_terrains < 1) {
    num_terrains = 1;
  }
  const float terrain_target = num_terrains > 1
      ? min(parameters.harmonics * 1.05f, 1.0f) *
          float(num_terrains - 1.0001f)
      : 0.0f;
#else
  int num_terrains = user_terrain_ ? 9 : 8;
  const float terrain_target = min(parameters.harmonics * 1.05f, 1.0f) *
      float(num_terrains - 1.0001f);
#endif
  float terrain = terrain_;
  const float terrain_increment =
      (terrain_target - terrain) / static_cast<float>(size);
  
  // Place the path on the terrains.
  float* x = path_x;
  float* y = path_y;
  for (size_t i = 0; i < size; ++i) {
    const float x_offset = offset.Next();
    const float current_y_offset = y_offset.Next();
    const float x_scale = 1.0f - fabsf(x_offset);
    const float y_scale = 1.0f - fabsf(current_y_offset);
    for (size_t j = 0; j < kOversampling; ++j) {
      *x = *x * x_scale + x_offset;
      ++x;
      *y = *y * y_scale + current_y_offset;
      ++y;
    }
  }

  // Render the two terrains being crossfaded, over each run of samples that
  // lies between the same two: a whole block, unless HARMONICS is moving on
  // to the next terrain.
  float* z_0 = &temp_buffer_[2 * kOversampling * size];
  float* z_1 = &temp_buffer_[3 * kOversampling * size];
  float crossfade[kMaxBlockSize];
  for (size_t start = 0, end = 0; start < size; start = end) {
    int terrain_index = -1;
    for (; end < size; ++end) {
      const float next_terrain = terrain + terrain_increment;
      float z = next_terrain;
#if PLAITS_HAS_TERRAIN_BANK
      CONSTRAIN(z, 0.0f, float(num_terrains - 1));
#endif
      MAKE_INTEGRAL_FRACTIONAL(z);
      if (end == start) {
        terrain_index = z_integral;
      } else if (z_integral != terrain_index) {
        break;
      }
      crossfade[end] = z_fractional;
      terrain = next_terrain;
    }
    const size_t first = kOversampling * start;
    const size_t points = kOversampling * (end - start);
    RenderTerrain(
        terrain_index, path_x + first, path_y + first, z_0 + first, points);
    if (terrain_index + 1 < num_terrains) {
      ++terrain_index;
    }
    RenderTerrain(
        terrain_index, path_x + first, path_y + first, z_1 + first, points);
  }
  terrain_ = terrain;

  for (size_t i = 0; i < size; ++i) {
    float out_s = 0.0f;
    float aux_s = 0.0f;
    for (size_t j = 0; j < kOversampling; ++j) {
      const float z0 = *z_0++;
      const float z = z0 + (*z_1++ - z0) * crossfade[i];
      out_s += z;
      aux_s += *path_y++ + z;
    }
    out[i] = kScale * out_s;
    aux[i] = TerrainSine(1.0f + 0.5f * kScale * aux_s);
  }
}

}  // namespace plaits

#undef PLAITS_HARD_SYNC_EVENTS
