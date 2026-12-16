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
// Chord bank shared by several engines.

#ifndef PLAITS_DSP_CHORDS_CHORD_BANK_H_
#define PLAITS_DSP_CHORDS_CHORD_BANK_H_

#include "stmlib/dsp/hysteresis_quantizer.h"

#include "stmlib/utils/buffer_allocator.h"

#include <algorithm>

namespace plaits {

const int kChordNumNotes = 4;
const int kChordNumVoices = kChordNumNotes + 1;
// ChordBank::Sort() is a four-input sorting network.
STATIC_ASSERT(kChordNumNotes == 4, chord_bank_sort_is_for_four_notes);

class ChordBank {
 public:
  ChordBank() { }
  ~ChordBank() { }
  
  void Init(stmlib::BufferAllocator* allocator);
  void Reset();
  
  int ComputeChordInversion(
      float inversion, float* ratios, float* amplitudes);
  
  inline void Sort() {
    for (int i = 0; i < kChordNumNotes; ++i) {
      float r = ratios_[i];
      while (r > 2.0f) {
        r *= 0.5f;
      }
      sorted_ratios_[i] = r;
    }
    // A four-input sorting network. std::sort here went through introsort
    // and insertion sort (with a memmove) on every call, and Helix calls this
    // on every block. The sorted order of four floats is unique, so the result
    // is identical.
    float* s = sorted_ratios_;
    CompareSwap(&s[0], &s[1]);
    CompareSwap(&s[2], &s[3]);
    CompareSwap(&s[0], &s[2]);
    CompareSwap(&s[1], &s[3]);
    CompareSwap(&s[1], &s[2]);
  }
  
  void set_chord(float parameter, uint8_t chord_set_option);

  // Number of chords in a table (an out-of-range option reads table 0, as
  // set_chord does).
  static int table_size(uint8_t chord_set_option);

  // Selects chord `index` of a table directly, for an engine that maps its
  // own control onto the table instead of using set_chord's quantizer.
  void set_chord_index(int index, uint8_t chord_set_option);

#ifdef PLAITS_CHORD_RUNTIME_TABLE
  // Host builds only — see the long comment in chord_bank.cc. Repoints every
  // ChordBank at caller-owned chord tables instead of the compiled-in ones, so
  // a host (the website's in-browser preview) can sound a table the user is
  // editing. `cents` holds `table_offsets[count - 1] + table_sizes[count - 1]`
  // rows of four cent offsets; the caller owns all four arrays and must keep
  // them alive for as long as any ChordBank is rendering. Passing a null
  // pointer or a non-positive count restores the compiled-in tables.
  //
  // Call it BEFORE Init()/Reset() on the banks that should see it: a bank
  // caches its resolved chord index, so a swap under a live instance is not
  // picked up until the next index change.
  static void SetRuntimeTables(
      const int16_t (*cents)[kChordNumNotes],
      const uint8_t* arp_lengths,
      const uint8_t* table_offsets,
      const uint8_t* table_sizes,
      int table_count);
#endif  // PLAITS_CHORD_RUNTIME_TABLE

  inline int chord_index() const {
    return chord_index_;
  }
  
  inline const float* ratios() const {
    return ratios_;
  }

  inline float ratio(int note) const {
    return ratios_[note];
  }

  // The same tone as written in the table, in semitones above the root.
  float semitones(int note) const;

  inline float sorted_ratio(int note) const {
    return sorted_ratios_[note];
  }
  
  inline int num_notes() const {
    return num_notes_;
  }

 private:
  static inline void CompareSwap(float* a, float* b) {
    if (*b < *a) {
      const float t = *a;
      *a = *b;
      *b = t;
    }
  }

  void UpdateRatios(int chord_index);

  stmlib::HysteresisQuantizer2 chord_index_quantizer_;
  uint8_t chord_set_option_;
  int chord_index_;
  int num_notes_;
  float ratios_[kChordNumNotes];
  float sorted_ratios_[kChordNumNotes];

  DISALLOW_COPY_AND_ASSIGN(ChordBank);
};

}  // namespace plaits

#endif  // PLAITS_DSP_CHORDS_CHORD_BANK_H_
