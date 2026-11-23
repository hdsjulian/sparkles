# TODO

## Muse headband

- **Investigate laughter.** Laughing reads as tension now: jaw muscle noise, head
  shaking and muscle leaking into beta dim the lamps and turn them red. The band
  sees a laugh as muscle bursts on the forehead and temple electrodes and the head
  shaking about 4-6 times a second, but talking looks much the same. The M22 mic
  could tell them apart: a pretrained sound classifier with a laughter class
  (YAMNet), if one installs on the Zero's Python 3.13. First step: a guided
  "laugh" test on the Brain page, something funny for three minutes with a key
  to mark each laugh, recording headband and mic together. Then decide: hold the
  calm score through a laugh, give it its own flare, or light the room from
  shared laughter.

- **Show when the headband is on a head but not fully on.** On 2026-11-12 a
  friend's ear electrodes never touched skin: they clipped on 50 Hz mains hum
  about a third of the time (1-2% on a good fit), yet counted 4/4, because
  channel_amplitude filters the hum out before judging. The noise scored as a
  clenched jaw, the lamps sat at faint red, then went dark. Wanted: count an
  electrode clipping on mains as not touching, and make a bad fit visible to the
  wearer instead of a red score, e.g. a distinct lamp cue or MIDI notes, and an
  "adjust the fit" state on the Brain page.

- **Make the absolute mode more individual.** The fixed scale comes from one
  person's desk and talk recordings, and heads differ two- to threefold in
  alpha, so someone with little alpha reads tense however calm they are.
  Scoring against arrival (ADR 27) went too far the other way: a visitor who sat
  down calm had nothing left to improve. Wanted: something in between, scaled to
  the person but not to how they happened to arrive. Needed first: exact,
  step-by-step instructions for calibrating it — what the visitor or operator
  does, for how long (e.g. eyes open, then eyes closed), what gets measured and
  how it sets the scale, and how to check the calibration worked.
