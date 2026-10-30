# 28. Muse scores calm on one scale for everybody

- Status: Experimental
- Date: 2026-10-30

## Context

Scored against their own arrival (27), every visitor at a live test saw the same thing: the lamps came up from a faint red to the starting brightness while the baseline was learned, and stayed there. Someone who sits down calm has nothing left to improve on. Wanted instead: relaxing brightens the lamps, jumping or shouting dims them, for anyone who puts the headband on.

## Decision

- Each signal is scored against a fixed level, what someone sitting quietly at a desk reads in the recordings of 2026-10-25 and 27. That level scores 0.5, and a step better or worse (a doubling, or 8 bpm for heart rate) moves it to 0.73 or 0.27.
- alpha, beta and theta are compared as shares of the three together. Delta, mostly blinks and movement, was 40-90% of all four and swamped them.
- A calm point, adjustable live on the Brain page (default 0.5), takes over from the bias. In follow mode the lamps sit at "Brightness there" at the calm point, full a range (default 0.25) above it and at a faint glow as far below. Build mode climbs above the calm point and sinks below it.
- Colour follows the lamps' level: the shimmer colour at the calm point, red as they sink below it, white as they rise above. muse.py sends where the lamps stand against the calm point as `tone`, -1..1, and serial_bridge turns it into hue and saturation for the headband's frames only.
- The default weights are the new Balanced preset (alpha 2, beta 1, heart rate, stillness and jaw 1 each). Under Brain waves the body counted for a fifth, and jumping barely registered.
- Scoring against arrival stays as a setting, with the anchor window that goes with it.

## Consequences

- No baseline window: the lamps follow from the first steady brain signal, about 10 s after the headband goes on.
- Heads differ. Someone with little alpha reads tenser than they are; the calm point and weights are what to tune.
- The scale's levels come from one person's desk and talk recordings; there is no relaxed recording yet. Replayed, desk work sits at evidence 0.43-0.51 and the lamps move between about 0.1 and 0.4 within a session.
