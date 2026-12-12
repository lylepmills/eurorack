# Plaits Palette future work

This is the central index for Plaits Palette features that are worth retaining
but are not active work. Use it for ideas that have enough product or technical
substance to resume later; quick implementation TODOs should stay beside the
code they describe.

## Statuses

- **Idea** — plausible, but not investigated enough to estimate.
- **Parked** — investigated or prototyped, deliberately not a current priority.
- **Planned** — accepted work with a clear next step.
- **Declined** — retained for decision history, but should not be pursued unless
  its constraints materially change.

When an item ships, remove it from this file and let the implementation,
release notes, and user documentation become the source of truth.

## Index

| Feature | Status | Last reviewed | Resume from |
| --- | --- | --- | --- |
| Renaissance-style Speech remix | Parked | 2026-08-11 | `codex/renaissance-sam-prototype` at `a815337` |
| Four independent pitch CVs for chord engines | Parked | 2026-08-11 | `session/plaits-four-voct` at `ebed081` |
| Palette on the disting NT | Parked | 2026-12-12 | Rubato Audio `claude/plaits-palette-disting-nt-bs77bk` at `00135a9ca` |

## Parked

### Renaissance-style Speech remix

**Concept.** Keep stock Plaits Speech and eventually offer a second speech
model centered on retriggerable word playback and frozen-frame scanning. A
selected word starts at a position chosen within that word when triggered; with
no trigger, the same axis can hold and scan individual LPC frames as a playable
formant oscillator. Custom word banks should feed both models, but each instance
of the remix can initially carry one bank rather than reproducing stock Speech's
multi-bank interface.

**Decision.** Parked after shipping custom banks for the current split Speech
architecture. Plaits Palette now exposes Speech Sounds and LPC Words as
separate models, while Original Speech and LPC Words share a bank editor and
selectable stock/custom LPC banks. The listening work established enough
musical difference to keep the Renaissance remix as a possible third model: it
is a focused word instrument whose distinctive behavior is starting within,
retriggering, and freezing a word, rather than another bank-management variant.

**Prototypes.** Firmware branch `codex/renaissance-sam-prototype`, through
commit `a815337` (`make LPC word playback jack aware`). The website listening
and custom-bank A/B work is on Rubato Audio branch
`codex/plaits-custom-words-prototype`; commit `b5172b49` added previews through
both engines and `c3ce1085` deliberately returned the active editor to stock
Speech. Treat all of these as research, not release-ready firmware.

#### What we learned

- The musically useful Renaissance idea is the interaction model, not its
  circulated SAM data: choose a word, choose a frame offset, trigger forward
  playback from that offset, or hold a frame when no trigger is present.
- The remix can be recreated from Plaits' MIT-licensed LPC speech machinery and
  newly encoded/custom word data. Do not copy or distribute the SoftVoice-derived
  tables circulated with Braids Renaissance; their provenance is unclear and the
  Renaissance source files have no individual license headers.
- A continuous-phrase bank truncated useful material and made selection vague.
  Splitting phrases into independently bounded words fixed both problems. The
  later jack-aware prototype also stays in held-frame oscillator mode only while
  TRIG is genuinely unpatched; a patched but infrequent trigger must not fall
  back to free-running behavior.
- Natural source pitch and a normalized 100 Hz pitch both sounded useful enough
  to preserve as bank-generation choices. Inverse prosody did not.
- Custom-bank previews proved that one editor can generate material for both
  engines, but the hardware assignment UI should not conflate stock Speech's
  several selectable banks with the remix's one-bank-per-model-slot design.

#### Work required to resume

1. Rebase the firmware prototype onto current `origin/master` and re-run the
   trigger-edge regression suite, including long intervals between patched
   triggers and held-frame behavior when TRIG is unpatched.
2. Decide the final control map and naming. Preserve a full-range prosody control
   and make the frozen-frame/word-playback distinction understandable from the
   model description rather than hidden lore.
3. Connect the production custom-word-bank format to the firmware generator.
   Start with one selected bank per remix model slot; multiple independent remix
   slots can carry different banks if flash permits.
4. Add the remix as its own model destination alongside Speech Sounds and LPC
   Words. Reuse the shipped custom-bank preparation flow, but keep assignment
   and engine previews distinct: Original Speech and LPC Words share several
   selectable banks, while each remix slot initially selects one bank.
5. Measure ARM flash/CPU, render public previews, audit stereo/AUX behavior, and
   complete hardware listening before catalog or Palette exposure.

#### Constraints worth preserving

- Stock Speech remains available; the remix is an additional model, not a
  replacement or a claim of exact Renaissance behavior.
- Keep SoftVoice-derived tables out of distributable firmware unless their
  provenance and permission are independently resolved.
- A patched TRIG input is authoritative even during long quiet intervals.
- Word boundaries are first-class bank data; do not return to one long phrase
  chopped only by a fixed frame budget.

### Four independent pitch CVs for chord engines

**Concept.** In chord-capable modes, reinterpret V/OCT, MODEL, HARMONICS, and
LEVEL as four independently calibrated 1 V/oct pitch inputs. Outside those
modes the three repurposed jacks must retain their ordinary control behavior.

**Decision.** Parked because it is an interesting but non-priority feature. The
calibration/storage half has a working prototype; chord-engine routing and
hardware tracking tests were intentionally not started.

**Prototype.** Branch `session/plaits-four-voct`, commit `ebed081`
(`plaits: prototype four-input pitch calibration`). It is isolated from the
shipping branch and should be treated as research, not release-ready firmware.

#### What we learned

- Plaits already keeps independent `offset`, `scale`, and normalization data
  for all eight CV ADC channels. Stock two-point pitch calibration only derives
  a pitch slope for V/OCT; at its 1 V step it treats every other CV input as a
  zero reference and updates that channel's ordinary offset.
- Consequently, feeding 1 V to MODEL, HARMONICS, and LEVEL during an unmodified
  calibration would make 1 V their new control zero and damage their normal
  response. A four-pitch procedure must skip that ordinary offset update for
  those three channels.
- Do not repurpose the ordinary control coefficients as pitch coefficients.
  Keep a separate pitch-only profile and consume it only in the intended chord
  modes. This is the main protection against making the other CV roles
  unusable.
- The persistent calibration payload has 16 bytes of reserved padding. It can
  hold a four-byte signature plus 1 V and 3 V `int16_t` ADC readings for each of
  the three additional inputs. Keeping the payload at 112 bytes with the same
  `CALI` tag preserves compatibility with existing calibration flash; older
  firmware continues to carry those bytes as padding.
- A safe procedure captures settled, low-pass-filtered 1 V readings from all
  four inputs, then settled 3 V readings. The three extra curves map their raw
  low/high points to 12/36 semitones, matching V/OCT's convention.
- Validate all four two-volt deltas before saving anything. A missing or
  malformed extra profile must be inert, and a failed attempt must leave the
  previous saved profile intact.
- Two-point calibration corrects per-input gain and offset. It cannot remove
  ADC/front-end nonlinearity, noise, reference error, or temperature drift, so
  "four identical V/OCT inputs" still requires bench testing across the useful
  voltage range.

#### Prototype evidence

- Added host tests cover blank-profile rejection, exact 1 V/3 V/midpoint
  transforms, and preservation of the previous profile after a bad calibration
  pair. The full synthesis test suite passed.
- Both the normal Palette firmware and the calibration-enabled prototype linked
  successfully in the pinned AMD64 build container.
- Enabling the prototype added 832 bytes of firmware text in that build. Its
  filter/capture fields were kept outside compile-time class-layout gates to
  avoid an ODR mismatch between translation units.

#### Work required to resume

1. Decide exactly which engines count as chord-capable and how each voice maps
   to the four input jacks. The shared `ChordBank` machinery is currently used
   by Chords, String Machine, Chiptune, Helix, Wave Paraphonic, Plucked,
   Bubbletime, Supersaw Chords, and ZXPulse48k. Re-audit all `ChordBank`
   consumers when resuming this work.
2. Gate the reinterpretation on both chord mode and a valid extra calibration
   signature. Preserve the ordinary MODEL/HARMONICS/LEVEL paths everywhere
   else.
3. Add deterministic DSP tests for four independent notes, profile fallback,
   mode transitions, and unchanged non-chord control behavior.
4. Bench-test all four inputs at several voltages and temperatures with a
   precision source and tuner/frequency counter. Establish an acceptable cents
   error before exposing the feature in the hosted builder.
5. Reassess panel interaction and discoverability. The prototype calibration
   expects the existing right-button-at-power-up flow with 1 V, then 3 V,
   patched to all four inputs.

#### Constraints worth preserving

- Do not change `sizeof(PersistentData)` or its `CALI` tag.
- Do not write the extra profile unless every pitch pair passes validation.
- Do not let invalid extra data reach a divide-by-zero or alter ordinary CV
  behavior.
- Firmware audio updates preserve the settings sector, but an SWD/settings
  erase and a power failure during flash erase/write remain the same risks as
  stock calibration.

### Palette on the disting NT

**Concept.** A customer asked whether Palette's customisation could reach the
Plaits algorithms on Expert Sleepers' disting EX or NT. The EX cannot host it:
its Plaits is inside closed firmware with no plug-in mechanism. The NT can,
through its C++ plug-in API (firmware 1.7+): a plug-in is one relocatable
object dropped in `programs/plug-ins/` on the card. The prototype is a disting
NT algorithm called Palette that carries the whole engine catalog, with the
model as a parameter instead of a built recipe.

**Decision.** Parked on 2026-12-12 because supporting the disting is not a
current priority. The prototype is complete as software; nothing hardware-side
has been tried.

**Prototype.** Rubato Audio branch `claude/plaits-palette-disting-nt-bs77bk`,
commit `00135a9ca` (`disting NT prototype: rebuild over the current Palette
core`), over `main` at `992cee9af`. Everything is under
`plugins/palette/nt/`: `README.md` has the status, build and open questions,
and `docs/PARAMETER_MAP.md` maps every Palette option to an NT parameter.
Only three small changes reach shared code (`core/`): `EngineHost` and
`PaletteVoice` gained `InitWithMemory` for hosts with no heap, and
`VoiceParameters` gained `sync_clocks_arpeggio`.

#### What we learned

- The flash budget disappears. `EngineHost` holds one engine at a time, so all
  96 engines fit in one plug-in that asks for about 4.8 KB SRAM, 18.5 KB DRAM
  and 3 KB DTC. There is no recipe to build; the module's 24- and 32-engine
  limit, bank order and bank colours have no NT equivalent.
- Most of the module's menus exist only because Plaits has four knobs. On the
  NT each menu option becomes an ordinary parameter (75 on 13 pages), following
  Swatches' dedicated controls and defaults.
- Wrap the shared `PaletteVoice` rather than copying the firmware voice. The NT
  side only needs the module's CV layer: an unassigned bus has to mean
  "unpatched", because unpatched TRIG and LEVEL change behaviour rather than
  going silent.
- Swap engines inside `step()` behind a short fade. `parameterChanged()` can
  run on the audio side, and an engine swap rewrites memory the render is
  reading.
- Detect TRIG and SYNC edges per frame and render on 12-frame engine blocks.
  That costs one engine block of latency and makes the output bit-identical at
  every NT block size.
- Save the engine and FM bank in presets by catalog id (the API's
  `serialise`/`deserialise`), so presets survive catalog growth and reordering.
- Do not rely on the module exporting printf or libgcc. Format text with
  `NT_intToString`/`NT_floatToString`, and link libgcc into the object.
- Parameter names must be unique, because the module finds parameters by name.

#### Work required to resume

1. Rebase onto current Rubato Audio `main`. Since `992cee9af`, `main` has
   changed `palette_voice` and added vendor patches 0005–0007.
2. Load it on a disting NT and measure CPU. This is the gate for whether it
   becomes a product, because an NT preset runs several algorithms at once.
   Check that the module's loader resolves every import `make symbols` lists,
   and time engine swaps on the audio thread.
3. Register the `RbPl` plug-in GUID with Expert Sleepers before release. Keep
   the name free of "Plaits".
4. Optional extensions: trigger-synchronised model sampling, and loading
   custom chord tables, word banks and FM banks from the card.
