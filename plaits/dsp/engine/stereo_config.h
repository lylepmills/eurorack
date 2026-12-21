// Copyright 2026 Rubato Audio.
//
// Per-engine stereo build gate.
//
// The stereo aux-output render path (OUT/AUX as a true L/R pair) costs flash
// per engine, and only the engines a build actually enables need it. Each
// stereo-capable engine guards its stereo render branch with
// `if (PLAITS_STEREO_<X> && parameters.stereo)` and reports
// `stereo_capable() { return PLAITS_STEREO_<X>; }`. When the flag is 0 the
// branch's condition is a compile-time false, so the branch (and the code only
// it reaches) is dead-stripped, and the voice never routes stereo to that
// engine.
//
// Every flag defaults to 1 here, so host tests, local firmware, and stock
// builds carry stereo for every engine unchanged. The hosted builder passes
// -DPLAITS_STEREO_<X>=0 per object for the engines a recipe did NOT enable, so
// each engine object caches as just two variants (on / off) and the build stays
// warm. The macro name is the engine's catalog id, upper-cased with '-' -> '_'
// (the three DX7 banks share the six-op engine, hence PLAITS_STEREO_SIX_OP).

#ifndef PLAITS_DSP_ENGINE_STEREO_CONFIG_H_
#define PLAITS_DSP_ENGINE_STEREO_CONFIG_H_

#ifndef PLAITS_STEREO_NATURAL_SPEECH
#define PLAITS_STEREO_NATURAL_SPEECH 1
#endif
#ifndef PLAITS_STEREO_VIRTUAL_ANALOG
#define PLAITS_STEREO_VIRTUAL_ANALOG 1
#endif
#ifndef PLAITS_STEREO_VIRTUAL_ANALOG_DUAL
#define PLAITS_STEREO_VIRTUAL_ANALOG_DUAL 1
#endif
#ifndef PLAITS_STEREO_VIRTUAL_ANALOG_CROSSFADE
#define PLAITS_STEREO_VIRTUAL_ANALOG_CROSSFADE 1
#endif
#ifndef PLAITS_STEREO_WAVESHAPING
#define PLAITS_STEREO_WAVESHAPING 1
#endif
#ifndef PLAITS_STEREO_TWO_OP_FM
#define PLAITS_STEREO_TWO_OP_FM 1
#endif
#ifndef PLAITS_STEREO_GRANULAR_FORMANT
#define PLAITS_STEREO_GRANULAR_FORMANT 1
#endif
#ifndef PLAITS_STEREO_HARMONIC
#define PLAITS_STEREO_HARMONIC 1
#endif
#ifndef PLAITS_STEREO_WAVETABLE
#define PLAITS_STEREO_WAVETABLE 1
#endif
#ifndef PLAITS_STEREO_CHORDS
#define PLAITS_STEREO_CHORDS 1
#endif
#ifndef PLAITS_STEREO_SPEECH
#define PLAITS_STEREO_SPEECH 1
#endif
#ifndef PLAITS_STEREO_FORMANT_SPEECH
#define PLAITS_STEREO_FORMANT_SPEECH 1
#endif
#ifndef PLAITS_STEREO_LPC_SPEECH
#define PLAITS_STEREO_LPC_SPEECH 1
#endif
#ifndef PLAITS_STEREO_SWARM
#define PLAITS_STEREO_SWARM 1
#endif
#ifndef PLAITS_STEREO_FILTERED_NOISE
#define PLAITS_STEREO_FILTERED_NOISE 1
#endif
#ifndef PLAITS_STEREO_PARTICLE_NOISE
#define PLAITS_STEREO_PARTICLE_NOISE 1
#endif
#ifndef PLAITS_STEREO_INHARMONIC_STRING
#define PLAITS_STEREO_INHARMONIC_STRING 1
#endif
#ifndef PLAITS_STEREO_MODAL_RESONATOR
#define PLAITS_STEREO_MODAL_RESONATOR 1
#endif
#ifndef PLAITS_STEREO_ANALOG_BASS_DRUM
#define PLAITS_STEREO_ANALOG_BASS_DRUM 1
#endif
#ifndef PLAITS_STEREO_ANALOG_SNARE
#define PLAITS_STEREO_ANALOG_SNARE 1
#endif
#ifndef PLAITS_STEREO_ANALOG_HI_HAT
#define PLAITS_STEREO_ANALOG_HI_HAT 1
#endif
#ifndef PLAITS_STEREO_VIRTUAL_ANALOG_VCF
#define PLAITS_STEREO_VIRTUAL_ANALOG_VCF 1
#endif
#ifndef PLAITS_STEREO_WAVE_TERRAIN
#define PLAITS_STEREO_WAVE_TERRAIN 1
#endif
#ifndef PLAITS_STEREO_CHIPTUNE
#define PLAITS_STEREO_CHIPTUNE 1
#endif
#ifndef PLAITS_STEREO_SIX_OP
#define PLAITS_STEREO_SIX_OP 1
#endif
#ifndef PLAITS_STEREO_GLISSON
#define PLAITS_STEREO_GLISSON 1
#endif
#ifndef PLAITS_STEREO_GENDY
#define PLAITS_STEREO_GENDY 1
#endif
#ifndef PLAITS_STEREO_SCANNED
#define PLAITS_STEREO_SCANNED 1
#endif
#ifndef PLAITS_STEREO_LOOPBACK
#define PLAITS_STEREO_LOOPBACK 1
#endif
#ifndef PLAITS_STEREO_LOCKSTEP
#define PLAITS_STEREO_LOCKSTEP 1
#endif
#ifndef PLAITS_STEREO_TAPFIELD
#define PLAITS_STEREO_TAPFIELD 1
#endif
#ifndef PLAITS_STEREO_PHASE_WEAVE
#define PLAITS_STEREO_PHASE_WEAVE 1
#endif
#ifndef PLAITS_STEREO_SIDEBAND_BANK
#define PLAITS_STEREO_SIDEBAND_BANK 1
#endif
#ifndef PLAITS_STEREO_UNDERTOW
#define PLAITS_STEREO_UNDERTOW 1
#endif
#ifndef PLAITS_STEREO_REED_PIPE
#define PLAITS_STEREO_REED_PIPE 1
#endif
#ifndef PLAITS_STEREO_PHASE_FLOCK
#define PLAITS_STEREO_PHASE_FLOCK 1
#endif
#ifndef PLAITS_STEREO_RULEFIELD
#define PLAITS_STEREO_RULEFIELD 1
#endif
#ifndef PLAITS_STEREO_TOY
#define PLAITS_STEREO_TOY 1
#endif
#ifndef PLAITS_STEREO_BOWED
#define PLAITS_STEREO_BOWED 1
#endif
#ifndef PLAITS_STEREO_CSAW
#define PLAITS_STEREO_CSAW 1
#endif
#ifndef PLAITS_STEREO_FOLD
#define PLAITS_STEREO_FOLD 1
#endif
#ifndef PLAITS_STEREO_MORPH
#define PLAITS_STEREO_MORPH 1
#endif
#ifndef PLAITS_STEREO_SAW_SQUARE
#define PLAITS_STEREO_SAW_SQUARE 1
#endif
#ifndef PLAITS_STEREO_DUAL_SYNC
#define PLAITS_STEREO_DUAL_SYNC 1
#endif
#ifndef PLAITS_STEREO_BUZZ
#define PLAITS_STEREO_BUZZ 1
#endif
#ifndef PLAITS_STEREO_SAW_SWARM
#define PLAITS_STEREO_SAW_SWARM 1
#endif
#ifndef PLAITS_STEREO_NOISE_BANK
#define PLAITS_STEREO_NOISE_BANK 1
#endif
#ifndef PLAITS_STEREO_GRANULAR_CLOUD
#define PLAITS_STEREO_GRANULAR_CLOUD 1
#endif
#ifndef PLAITS_STEREO_PARTICLE_BURST
#define PLAITS_STEREO_PARTICLE_BURST 1
#endif
#ifndef PLAITS_STEREO_VOWEL
#define PLAITS_STEREO_VOWEL 1
#endif
#ifndef PLAITS_STEREO_HARMONICS
#define PLAITS_STEREO_HARMONICS 1
#endif
#ifndef PLAITS_STEREO_VOSIM
#define PLAITS_STEREO_VOSIM 1
#endif
#ifndef PLAITS_STEREO_PLUCKED
#define PLAITS_STEREO_PLUCKED 1
#endif
#ifndef PLAITS_STEREO_BLOWN
#define PLAITS_STEREO_BLOWN 1
#endif
#ifndef PLAITS_STEREO_STRUCK_BELL
#define PLAITS_STEREO_STRUCK_BELL 1
#endif
#ifndef PLAITS_STEREO_STRUCK_DRUM
#define PLAITS_STEREO_STRUCK_DRUM 1
#endif
#ifndef PLAITS_STEREO_KICK
#define PLAITS_STEREO_KICK 1
#endif
#ifndef PLAITS_STEREO_CYMBAL
#define PLAITS_STEREO_CYMBAL 1
#endif
#ifndef PLAITS_STEREO_SNARE
#define PLAITS_STEREO_SNARE 1
#endif
#ifndef PLAITS_STEREO_WAVE_SCAN
#define PLAITS_STEREO_WAVE_SCAN 1
#endif
#ifndef PLAITS_STEREO_WAVE_PARAPHONIC
#define PLAITS_STEREO_WAVE_PARAPHONIC 1
#endif
#ifndef PLAITS_STEREO_FLUTED
#define PLAITS_STEREO_FLUTED 1
#endif
#ifndef PLAITS_STEREO_QUESTION_MARK
#define PLAITS_STEREO_QUESTION_MARK 1
#endif
#ifndef PLAITS_STEREO_RING_MOD
#define PLAITS_STEREO_RING_MOD 1
#endif
#ifndef PLAITS_STEREO_VOWEL_FOF
#define PLAITS_STEREO_VOWEL_FOF 1
#endif
#ifndef PLAITS_STEREO_DIGITAL_MODULATION
#define PLAITS_STEREO_DIGITAL_MODULATION 1
#endif

// Engines whose stereo used to be their fixed MAIN/AUX pair, now rendering a
// stereo image of MAIN and keeping the pair's second signal for mono_aux.
// Built with the macro at 0, each renders its old fixed pair in stereo too.
#ifndef PLAITS_STEREO_DIATONIC_CHORD
#define PLAITS_STEREO_DIATONIC_CHORD 1
#endif
#ifndef PLAITS_STEREO_SCALE_STACK
#define PLAITS_STEREO_SCALE_STACK 1
#endif
#ifndef PLAITS_STEREO_WAVETABLE_CHORD
#define PLAITS_STEREO_WAVETABLE_CHORD 1
#endif
#ifndef PLAITS_STEREO_WAVETABLE_SCALE_STACK
#define PLAITS_STEREO_WAVETABLE_SCALE_STACK 1
#endif
#ifndef PLAITS_STEREO_TRIPLE
#define PLAITS_STEREO_TRIPLE 1
#endif
#ifndef PLAITS_STEREO_SUB_OSCILLATOR
#define PLAITS_STEREO_SUB_OSCILLATOR 1
#endif
#ifndef PLAITS_STEREO_RAW_FM
#define PLAITS_STEREO_RAW_FM 1
#endif
#ifndef PLAITS_STEREO_Z_FILTER
#define PLAITS_STEREO_Z_FILTER 1
#endif
#ifndef PLAITS_STEREO_SHAKERS
#define PLAITS_STEREO_SHAKERS 1
#endif
#ifndef PLAITS_STEREO_BRASS
#define PLAITS_STEREO_BRASS 1
#endif
#ifndef PLAITS_STEREO_PHASE_DISTORTION
#define PLAITS_STEREO_PHASE_DISTORTION 1
#endif
#ifndef PLAITS_STEREO_SAW_COMB
#define PLAITS_STEREO_SAW_COMB 1
#endif
#ifndef PLAITS_STEREO_BYTEBEAT
#define PLAITS_STEREO_BYTEBEAT 1
#endif

// The voice bank Diatonic Chord, Scale Stack and their wavetable counterparts
// share (scale_voices.o, scale_wavetable_voices.o). Its stereo placement is
// compiled unless all four engines have their stereo off; the makefile passes
// it to those two objects.
#ifndef PLAITS_STEREO_SCALE_VOICES
#define PLAITS_STEREO_SCALE_VOICES 1
#endif

#endif  // PLAITS_DSP_ENGINE_STEREO_CONFIG_H_
