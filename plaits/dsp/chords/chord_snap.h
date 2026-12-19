// Copyright 2026 Lyle Mills.
// SPDX-License-Identifier: MIT
//
// Snaps a random pitch scatter to a chord. For engines whose voices each land
// on a random pitch (Swarm, Particle Noise): one control picks a chord from
// the selected chord table, and every voice goes to the nearest of its tones,
// taken as pitch classes, in whatever octave the scatter reaches.
//
// Slot 0, the control fully counter-clockwise, is free: no snapping at all.
// The table spans the rest of the travel, as on Plucked.

#ifndef PLAITS_DSP_CHORDS_CHORD_SNAP_H_
#define PLAITS_DSP_CHORDS_CHORD_SNAP_H_

#include "plaits/dsp/chords/chord_bank.h"
#include "plaits/dsp/dsp.h"
#include "plaits/dsp/engine/engine.h"

// One compact copy of each method, shared by every caller: inlined and
// unrolled they cost the module more than a kilobyte an engine. Select runs
// once a block and is built for size; the pitch snap runs for every new grain
// and stays fast, only not unrolled.
#if defined(__GNUC__) && !defined(__clang__)
#define PLAITS_CHORD_SNAP_SMALL \
    __attribute__((noinline, optimize("no-unroll-loops")))
#define PLAITS_CHORD_SNAP_COLD __attribute__((noinline, optimize("Os")))
#else
#define PLAITS_CHORD_SNAP_SMALL __attribute__((noinline))
#define PLAITS_CHORD_SNAP_COLD __attribute__((noinline))
#endif

namespace plaits {

class ChordSnap {
 public:
  ChordSnap() { }
  ~ChordSnap() { }

  void Init(stmlib::BufferAllocator* allocator) {
    chords_.Init(allocator);
    Reset();
  }

  void Reset() {
    chords_.Reset();
    slot_count_ = 0;
    chord_index_ = -1;
  }

  // Call once per block. Returns NULL while the control is in its free slot,
  // else this object, ready for Process.
  PLAITS_CHORD_SNAP_COLD const ChordSnap* Select(
      float parameter, uint8_t chord_set_option) {
    const int slot_count = ChordBank::table_size(chord_set_option) + 1;
    if (slot_count != slot_count_) {
      slot_count_ = slot_count;
      slot_quantizer_.Init(slot_count, 0.075f, false);
    }
    const int slot = slot_quantizer_.Process(parameter * 1.02f);
    if (slot == 0) {
      return NULL;
    }
    chords_.set_chord_index(slot - 1, chord_set_option);
    if (chords_.chord_index() != chord_index_) {
      chord_index_ = chords_.chord_index();
      UpdateBounds();
    }
    return this;
  }

  // The chord tone nearest to `semitones` above the played note. The tones
  // are taken as pitch classes, sorted once per chord (UpdateBounds): the
  // octave comes from one Floor, then the midpoints between neighbouring
  // classes, ascending and ending in an infinite sentinel, pick the tone -
  // the classes on either side of the octave included.
  PLAITS_CHORD_SNAP_SMALL float Process(float semitones) const {
    return Snap(semitones);
  }

  // For n voices which also carry a detuning ratio, as Swarm snaps its eight
  // voices each block: each voice's ratio is folded into its snapped pitch,
  // and cleared. One tight loop, so that its constants stay in registers.
  PLAITS_CHORD_SNAP_SMALL void Process(
      float* semitones, float* detune, int n) const {
    for (int i = 0; i < n; ++i) {
      semitones[i] = Snap(semitones[i] + FrequencyRatioToSemitones(detune[i]));
      detune[i] = 1.0f;
    }
  }

 private:
  inline float Snap(float semitones) const {
    const float octave = 12.0f * Floor(semitones * (1.0f / 12.0f));
    const float pitch_class = semitones - octave;
    const float* entry = snap_;
    while (pitch_class > entry[0]) {
      entry += 2;
    }
    return octave + entry[1];
  }

  ChordBank chords_;
  stmlib::HysteresisQuantizer2 slot_quantizer_;
  int slot_count_;
  int chord_index_;
  // The search table, one pair per interval of the octave: its upper bound,
  // then the tone it snaps to, relative to the octave. The bounds are the
  // midpoints between neighbouring pitch classes, ascending, then a sentinel
  // no pitch class passes; the tones are the highest class an octave down,
  // the four classes, then the lowest an octave up.
  float snap_[2 * (kChordNumNotes + 2)];

  PLAITS_CHORD_SNAP_COLD void UpdateBounds() {
    // The pitch classes, insertion-sorted into candidate[1..4], with the
    // index of the chord note each one came from. The sort is stable: a class
    // repeated (a root and its octave) keeps its notes in chord order.
    float candidate[kChordNumNotes + 2];
    int note[kChordNumNotes + 2];
    float* c = &candidate[1];
    int* n = &note[1];
    for (int i = 0; i < kChordNumNotes; ++i) {
      const float tone = chords_.semitones(i);
      const float pitch_class = tone - 12.0f * Floor(tone * (1.0f / 12.0f));
      int j = i;
      while (j > 0 && c[j - 1] > pitch_class) {
        c[j] = c[j - 1];
        n[j] = n[j - 1];
        --j;
      }
      c[j] = pitch_class;
      n[j] = i;
    }
    // A repeated class answers to its earliest note, which the stable sort
    // put first.
    for (int i = 1; i < kChordNumNotes; ++i) {
      if (c[i] == c[i - 1]) {
        n[i] = n[i - 1];
      }
    }
    candidate[0] = c[kChordNumNotes - 1] - 12.0f;
    note[0] = n[kChordNumNotes - 1];
    candidate[kChordNumNotes + 1] = c[0] + 12.0f;
    note[kChordNumNotes + 1] = n[0];
    for (int i = 0; i <= kChordNumNotes; ++i) {
      float bound = 0.5f * (candidate[i] + candidate[i + 1]);
      // A pitch exactly halfway between two tones goes to the one earlier in
      // the chord, as when each tone's distance was measured in turn. Snap
      // moves up only past a bound, so where that is the upper tone the bound
      // drops to the float just below the midpoint.
      if (note[i + 1] < note[i]) {
        bound = FloatBelow(bound);
      }
      snap_[2 * i] = bound;
      snap_[2 * i + 1] = candidate[i];
    }
    // +inf: even an infinite or NaN pitch stops the search inside the table.
    snap_[2 * (kChordNumNotes + 1)] = __builtin_inff();
    snap_[2 * (kChordNumNotes + 1) + 1] = candidate[kChordNumNotes + 1];
  }

  static float FloatBelow(float x) {
    union { float f; int32_t i; } value;
    value.f = x;
    if (x > 0.0f) {
      --value.i;
    } else if (x < 0.0f) {
      ++value.i;
    } else {
      value.i = static_cast<int32_t>(0x80000001u);  // the negative subnormal
    }
    return value.f;
  }

  DISALLOW_COPY_AND_ASSIGN(ChordSnap);
};

}  // namespace plaits

#endif  // PLAITS_DSP_CHORDS_CHORD_SNAP_H_
