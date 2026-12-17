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
      for (int i = 0; i < kChordNumNotes; ++i) {
        tone_[i] = chords_.semitones(i);
      }
    }
    return this;
  }

  // The chord tone nearest to `semitones` above the played note.
  PLAITS_CHORD_SNAP_SMALL float Process(float semitones) const {
    float nearest = 0.0f;
    float shortest = 12.0f;
    for (int i = 0; i < kChordNumNotes; ++i) {
      const float tone = tone_[i] + 12.0f * Floor(
          (semitones - tone_[i]) * (1.0f / 12.0f) + 0.5f);
      const float distance = tone > semitones
          ? tone - semitones
          : semitones - tone;
      if (distance < shortest) {
        shortest = distance;
        nearest = tone;
      }
    }
    return nearest;
  }

  // The same, for a voice which also carries a detuning ratio: the ratio is
  // folded into the snapped pitch, and cleared.
  PLAITS_CHORD_SNAP_SMALL float Process(
      float semitones, float* detune) const {
    const float ratio = *detune;
    *detune = 1.0f;
    return Process(semitones + FrequencyRatioToSemitones(ratio));
  }

 private:
  ChordBank chords_;
  stmlib::HysteresisQuantizer2 slot_quantizer_;
  int slot_count_;
  int chord_index_;
  float tone_[kChordNumNotes];

  DISALLOW_COPY_AND_ASSIGN(ChordSnap);
};

}  // namespace plaits

#endif  // PLAITS_DSP_CHORDS_CHORD_SNAP_H_
