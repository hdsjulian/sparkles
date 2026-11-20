<script>
  import { onMount } from 'svelte';
  import { setSyncAsyncParams, commandStrobeAll, commandBatteryBlinkAll, commandAnimationOff, commandBreath, commandBioluminescence, commandCandleAll, commandHearth, getDrift, setDrift, commandDrift } from '$lib/api.js';
  import { devices, numDevices } from '$lib/stores.js';
  import HueSatPicker from '$lib/components/HueSatPicker.svelte';
  import DistanceWave from '$lib/components/DistanceWave.svelte';
  import NoUiSlider from '$lib/components/NoUiSlider.svelte';

  let error = '';
  let successMsg = '';

  // ----- Drift, the idle default -----
  // the firmware's palettes (LedHandler.cpp), FastLED hue and saturation, dim end first
  const PALETTES = [
    { name: 'Ember',     stops: [[21, 255], [14, 128], [7, 0]] },
    { name: 'Dusk',      stops: [[200, 220], [240, 170], [20, 90]] },
    { name: 'Moonlight', stops: [[160, 255], [172, 150], [150, 35]] },
    { name: 'Sea glass', stops: [[128, 255], [112, 170], [96, 60]] },
    { name: 'Aurora',    stops: [[96, 255], [130, 230], [190, 210]] },
  ];

  // FastLED's rainbow hue isn't the CSS wheel: yellow sits at 64, not 43
  function fastledCss(h, s) {
    const anchors = [0, 30, 60, 120, 180, 240, 270, 330, 360];
    const i = Math.min(7, Math.floor(h / 32));
    const deg = anchors[i] + (anchors[i + 1] - anchors[i]) * (h - i * 32) / 32;
    const sat = s / 255;
    const f = (n) => {
      const k = (n + deg / 60) % 6;
      return Math.round(255 * (1 - sat * Math.max(0, Math.min(k, 4 - k, 1))));
    };
    return `rgb(${f(5)}, ${f(3)}, ${f(1)})`;
  }

  function paletteAt(stops, along) {
    const x = along * 2;
    const i = x >= 1 ? 1 : 0;
    const t = x - i;
    let dh = stops[i + 1][0] - stops[i][0];
    if (dh > 128) dh -= 256; else if (dh < -128) dh += 256;
    const h = ((stops[i][0] + Math.round(dh * t)) % 256 + 256) % 256;
    return fastledCss(h, stops[i][1] + (stops[i + 1][1] - stops[i][1]) * t);
  }

  const gradient = (stops) =>
    `linear-gradient(to right, ${[0, 0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875, 1].map(a => paletteAt(stops, a)).join(', ')})`;

  let drift = { min: 20, max: 110, glowS: 60, restS: 30, palette: 0, speed: 5, turnMinS: 4, turnMaxS: 12 };
  let driftSlider;
  let driftSpeedSlider;
  let driftTurnSlider;
  let driftLoaded = false;

  onMount(async () => {
    try {
      drift = { ...drift, ...(await getDrift()) };
      if (driftSlider) driftSlider.setValues([drift.min, drift.max]);
      if (driftSpeedSlider) driftSpeedSlider.setValues([drift.speed]);
      if (driftTurnSlider) driftTurnSlider.setValues([drift.turnMinS, drift.turnMaxS]);
      driftLoaded = true;
    } catch (e) {
      error = `Could not load the drift: ${e.message}`;
    }
  });

  // what the quarter cap makes of glow and rest, as the lamps work it out
  $: lamps = Math.max(1, $numDevices, $devices.size);
  $: atOnce = Math.max(1, Math.floor(lamps / 4));
  $: cycleS = drift.restS > 0 ? Math.max(drift.glowS + drift.restS, (drift.restS + 1) * lamps / atOnce) : drift.glowS;
  $: glowEffective = Math.round(cycleS - drift.restS);

  // every change goes straight to the lamps, a drift on air takes it over without starting again
  async function saveDrift(change) {
    error = '';
    drift = { ...drift, ...change };
    try {
      await setDrift(drift);
      successMsg = 'Drift saved';
      setTimeout(() => { successMsg = ''; }, 1500);
    } catch (e) {
      error = e.message;
    }
  }

  async function startDrift() {
    error = '';
    try {
      await commandDrift();
      successMsg = 'Drift started';
      setTimeout(() => { successMsg = ''; }, 2500);
    } catch (e) {
      error = e.message;
    }
  }

  // ----- Strobe -----
  let strobe = { frequency: 10, duration: 3000, hue: 0, saturation: 0, brightness: 255 };

  async function submitStrobe() {
    error = '';
    successMsg = '';
    try {
      await commandStrobeAll(strobe);
      successMsg = 'Strobe sent';
      setTimeout(() => { successMsg = ''; }, 2500);
    } catch (e) {
      error = e.message;
    }
  }

  async function sendBatteryBlink() {
    error = '';
    successMsg = '';
    try {
      await commandBatteryBlinkAll();
      successMsg = 'Battery blink sent';
      setTimeout(() => { successMsg = ''; }, 2500);
    } catch (e) {
      error = e.message;
    }
  }

  // ----- Colors + Candle variant -----
  let colorsCandle = {
    minRed: 0,
    maxRed: 255,
    minGreen: 0,
    maxGreen: 255,
    minBlue: 0,
    maxBlue: 255,
    minAniReps: 1,
    maxAniReps: 5,
    minSpeed: 10,
    maxSpeed: 100,
    minPause: 0,
    maxPause: 500,
    minReps: 1,
    maxReps: 10,
    minSpread: 0,
    maxSpread: 100,
    // Candle-specific: use hours/minutes/seconds for candle duration
    hours: 0,
    minutes: 30,
    seconds: 0,
    brightness: 200
  };

  // ----- Colors + Spatial variant -----
  let colorsSpatial = {
    minRed: 0,
    maxRed: 255,
    minGreen: 0,
    maxGreen: 255,
    minBlue: 0,
    maxBlue: 255,
    minAniReps: 1,
    maxAniReps: 5,
    minSpeed: 10,
    maxSpeed: 100,
    minPause: 0,
    maxPause: 500,
    minReps: 1,
    maxReps: 10,
    minSpread: 0,
    maxSpread: 100,
    hours: 0,
    minutes: 30,
    seconds: 0,
    brightness: 200
  };

  // ----- Good morning / good night -----
  let goodMorningHour = '07';
  let goodMorningMinute = '00';
  let goodNightHour = '22';
  let goodNightMinute = '00';

  async function submitColorsCandle() {
    error = '';
    successMsg = '';
    try {
      const params = {
        minRed: colorsCandle.minRed,
        maxRed: colorsCandle.maxRed,
        minGreen: colorsCandle.minGreen,
        maxGreen: colorsCandle.maxGreen,
        minBlue: colorsCandle.minBlue,
        maxBlue: colorsCandle.maxBlue,
        minAniReps: colorsCandle.minAniReps,
        maxAniReps: colorsCandle.maxAniReps,
        minSpeed: colorsCandle.minSpeed,
        maxSpeed: colorsCandle.maxSpeed,
        minPause: colorsCandle.minPause,
        maxPause: colorsCandle.maxPause,
        minReps: colorsCandle.minReps,
        maxReps: colorsCandle.maxReps,
        minSpread: colorsCandle.minSpread,
        maxSpread: colorsCandle.maxSpread,
        hours: colorsCandle.hours,
        minutes: colorsCandle.minutes,
        seconds: colorsCandle.seconds,
        brightness: colorsCandle.brightness
      };
      await setSyncAsyncParams(params);
      successMsg = 'Colors + Candle params saved';
      setTimeout(() => { successMsg = ''; }, 2500);
    } catch (e) {
      error = e.message;
    }
  }

  async function submitColorsSpatial() {
    error = '';
    successMsg = '';
    try {
      const params = {
        minRed: colorsSpatial.minRed,
        maxRed: colorsSpatial.maxRed,
        minGreen: colorsSpatial.minGreen,
        maxGreen: colorsSpatial.maxGreen,
        minBlue: colorsSpatial.minBlue,
        maxBlue: colorsSpatial.maxBlue,
        minAniReps: colorsSpatial.minAniReps,
        maxAniReps: colorsSpatial.maxAniReps,
        minSpeed: colorsSpatial.minSpeed,
        maxSpeed: colorsSpatial.maxSpeed,
        minPause: colorsSpatial.minPause,
        maxPause: colorsSpatial.maxPause,
        minReps: colorsSpatial.minReps,
        maxReps: colorsSpatial.maxReps,
        minSpread: colorsSpatial.minSpread,
        maxSpread: colorsSpatial.maxSpread,
        hours: colorsSpatial.hours,
        minutes: colorsSpatial.minutes,
        seconds: colorsSpatial.seconds,
        brightness: colorsSpatial.brightness
      };
      await setSyncAsyncParams(params);
      successMsg = 'Colors + Spatial params saved';
      setTimeout(() => { successMsg = ''; }, 2500);
    } catch (e) {
      error = e.message;
    }
  }

  // ----- Candle -----
  let candle = { hue: 20, saturation: 210, brightness: 180 };
  let candleActive = false;

  async function toggleCandle() {
    error = ''; successMsg = '';
    try {
      if (candleActive) {
        await commandAnimationOff();
        candleActive = false;
        successMsg = 'Candle off';
      } else {
        await commandCandleAll(candle);
        candleActive = true;
        successMsg = 'Candle started';
      }
      setTimeout(() => { successMsg = ''; }, 2500);
    } catch (e) {
      error = e.message;
    }
  }

  // ----- Hearth -----
  let hearth = { minBurnS: 60, maxBurnS: 180, minDarkS: 15, maxDarkS: 50,
                 fadeInMs: 1800, fadeOutMs: 2500, hue: 20, hueVariance: 6,
                 saturation: 230, brightness: 70, flarePercent: 3 };
  let hearthActive = false;

  // share of the cycle a window spends lit, times the brightness cap — roughly
  // what the LEDs draw against being lit solid at full
  $: hearthDuty = (hearth.minBurnS + hearth.maxBurnS) /
                  (hearth.minBurnS + hearth.maxBurnS + hearth.minDarkS + hearth.maxDarkS);
  $: hearthLoad = Math.round(hearthDuty * (hearth.brightness / 255) * 100);
  $: hearthLit  = Math.round(hearthDuty * 100);

  async function toggleHearth() {
    error = ''; successMsg = '';
    try {
      if (hearthActive) {
        await commandAnimationOff();
        hearthActive = false;
        successMsg = 'Hearth stopped';
      } else {
        await commandHearth(hearth);
        hearthActive = true;
        successMsg = 'Hearth burning';
      }
      setTimeout(() => { successMsg = ''; }, 2500);
    } catch (e) {
      error = e.message;
    }
  }

  // ----- Bioluminescence -----
  let bioLum = { minInterval: 2000, maxInterval: 8000, fadeDuration: 1500, hue: 140, hueVariance: 20, saturation: 220, brightness: 80, repetitions: 0 };
  let bioLumActive = false;

  async function toggleBioluminescence() {
    error = ''; successMsg = '';
    try {
      if (bioLumActive) {
        await commandAnimationOff();
        bioLumActive = false;
        successMsg = 'Bioluminescence stopped';
      } else {
        await commandBioluminescence(bioLum);
        bioLumActive = true;
        successMsg = 'Bioluminescence started';
      }
      setTimeout(() => { successMsg = ''; }, 2500);
    } catch (e) {
      error = e.message;
    }
  }

  // ----- Breath -----
  let breath = { cycleDuration: 4000, spreadDelay: 2000, hue: 96, saturation: 180, brightness: 200, repetitions: 0, waveEvery: 0 };
  let breathActive = false;

  async function toggleBreath() {
    error = ''; successMsg = '';
    try {
      if (breathActive) {
        await commandAnimationOff();
        breathActive = false;
        successMsg = 'Breath stopped';
      } else {
        await commandBreath(breath);
        breathActive = true;
        successMsg = 'Breath started';
      }
      setTimeout(() => { successMsg = ''; }, 2500);
    } catch (e) {
      error = e.message;
    }
  }
</script>

<div class="page-content">
  <div style="display:flex; align-items:center; justify-content:space-between; margin-bottom:1rem;">
    <h1 class="page-title" style="margin-bottom:0;">Animations</h1>
    <button class="btn btn-ghost" on:click={() => commandAnimationOff()}>All Off</button>
  </div>
  <p style="font-size:0.85rem;color:var(--color-text-muted);margin:-0.25rem 0 1rem;">
    Singing, MIDI and the headband take the lamps over. After 5 minutes without any of them, the last
    Bioluminescence, Candle, Hearth or Breath started here starts again, or else the Drift. All Off
    stops everything, the Drift too, until ▶ Animate or Start Drift.
  </p>

  {#if error}
    <div class="status-msg error">{error}</div>
  {/if}
  {#if successMsg}
    <div class="status-msg success">{successMsg}</div>
  {/if}

  <!-- Drift -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Drift — the idle default</div>
    <p style="font-size:0.85rem;color:var(--color-text-muted);margin-bottom:0.75rem;">
      The shimmer with nobody singing: every lamp wanders slowly on its own within the brightness
      range and along the palette, brighter leaning to its far end, and now and then rests dark.
      Never more than a quarter of the lamps rest at once. Changes reach the lamps as you make them.
    </p>

    <div class="param-heading">Palette</div>
    <div class="palettes">
      {#each PALETTES as p, i}
        <button class="palette" class:chosen={drift.palette === i} disabled={!driftLoaded}
                on:click={() => saveDrift({ palette: i })}>
          <span class="swatch" style="background:{gradient(p.stops)}"></span>
          <span>{p.name}{i === 0 ? ' (default)' : ''}</span>
        </button>
      {/each}
    </div>

    <div class="param-heading">Brightness (0–255)</div>
    <div class="slider-row">
      <span class="slider-val">{drift.min}</span>
      <div class="slider-container">
        <NoUiSlider
          bind:this={driftSlider}
          min={0}
          max={255}
          start={[drift.min, drift.max]}
          step={1}
          connect={true}
          tooltips={true}
          disabled={!driftLoaded}
          on:change={(e) => saveDrift({ min: Math.round(e.detail[0]), max: Math.round(e.detail[1]) })}
        />
      </div>
      <span class="slider-val">{drift.max}</span>
    </div>

    <div class="param-heading">Speed — brightness steps a second</div>
    <div class="slider-row">
      <span class="slider-val">1</span>
      <div class="slider-container">
        <NoUiSlider
          bind:this={driftSpeedSlider}
          min={1}
          max={40}
          start={[drift.speed]}
          step={1}
          tooltips={true}
          disabled={!driftLoaded}
          on:change={(e) => saveDrift({ speed: Math.round(e.detail[0]) })}
        />
      </div>
      <span class="slider-val">40</span>
    </div>

    <div class="param-heading">Decides again which way every (s)</div>
    <div class="slider-row">
      <span class="slider-val">{drift.turnMinS}</span>
      <div class="slider-container">
        <NoUiSlider
          bind:this={driftTurnSlider}
          min={1}
          max={60}
          start={[drift.turnMinS, drift.turnMaxS]}
          step={1}
          connect={true}
          tooltips={true}
          disabled={!driftLoaded}
          on:change={(e) => saveDrift({ turnMinS: Math.round(e.detail[0]), turnMaxS: Math.round(e.detail[1]) })}
        />
      </div>
      <span class="slider-val">{drift.turnMaxS}</span>
    </div>
    <p style="font-size:0.85rem;color:var(--color-text-muted);margin:0.25rem 0 0;">
      Each lamp starts somewhere of its own and drifts up or down at about {drift.speed} step{drift.speed === 1 ? '' : 's'}
      a second, each move a little faster or slower, easing round when it turns; every
      {drift.turnMinS}–{drift.turnMaxS} s it decides again at random.
      The whole range takes about {Math.round(Math.abs(drift.max - drift.min) / Math.max(1, drift.speed))} s to cross.
      The colour follows the brightness along the palette.
    </p>

    <div class="form-row" style="margin-top:1rem;">
      <div class="form-group">
        <label>Glow, at least (s)</label>
        <input type="number" min="0" max="3600" value={drift.glowS} disabled={!driftLoaded}
               on:change={(e) => saveDrift({ glowS: Math.max(0, Math.min(3600, +e.target.value || 0)) })} />
      </div>
      <div class="form-group">
        <label>Rest dark (s, 0 never)</label>
        <input type="number" min="0" max="3600" value={drift.restS} disabled={!driftLoaded}
               on:change={(e) => saveDrift({ restS: Math.max(0, Math.min(3600, +e.target.value || 0)) })} />
      </div>
    </div>
    {#if drift.restS > 0}
      <p style="font-size:0.85rem;color:var(--color-text-muted);margin-bottom:0.75rem;">
        With {lamps} lamp{lamps === 1 ? '' : 's'}, at most <strong>{atOnce}</strong> rest at once, so each
        glows about <strong>{glowEffective} s</strong> between rests of {drift.restS} s{glowEffective > drift.glowS + 1 ? ' — the quarter cap stretches the glow' : ''}.
      </p>
    {/if}
    <button class="btn btn-primary" on:click={startDrift}>Start Drift now</button>
  </div>

  <!-- Battery Blink -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Battery Blink All</div>
    <p style="font-size:0.85rem;color:var(--color-text-muted);margin-bottom:0.75rem;">
      Each device blinks in its own battery color — white when full, red when low.
    </p>
    <button class="btn btn-primary" on:click={sendBatteryBlink}>Send Battery Blink</button>
  </div>

  <!-- Strobe -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Strobe All</div>
    <HueSatPicker bind:hue={strobe.hue} bind:saturation={strobe.saturation} brightness={strobe.brightness} />
    <div class="param-section">
      <div class="form-row">
        <div class="form-group">
          <label>Frequency (flashes/s)</label>
          <input type="number" min="1" max="255" bind:value={strobe.frequency} />
        </div>
        <div class="form-group">
          <label>Duration (ms)</label>
          <input type="number" min="100" bind:value={strobe.duration} />
        </div>
        <div class="form-group">
          <label>Brightness (0–255)</label>
          <input type="number" min="0" max="255" bind:value={strobe.brightness} />
        </div>
      </div>
    </div>
    <button class="btn btn-primary" on:click={submitStrobe}>Send Strobe</button>
  </div>

  <!-- Colors + Candle -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Colors + Candle</div>

    <div class="param-section">
      <div class="param-heading">Color Ranges (0–255)</div>
      <div class="form-row">
        <div class="form-group"><label>Min Red</label><input type="number" min="0" max="255" bind:value={colorsCandle.minRed} /></div>
        <div class="form-group"><label>Max Red</label><input type="number" min="0" max="255" bind:value={colorsCandle.maxRed} /></div>
        <div class="form-group"><label>Min Green</label><input type="number" min="0" max="255" bind:value={colorsCandle.minGreen} /></div>
        <div class="form-group"><label>Max Green</label><input type="number" min="0" max="255" bind:value={colorsCandle.maxGreen} /></div>
        <div class="form-group"><label>Min Blue</label><input type="number" min="0" max="255" bind:value={colorsCandle.minBlue} /></div>
        <div class="form-group"><label>Max Blue</label><input type="number" min="0" max="255" bind:value={colorsCandle.maxBlue} /></div>
      </div>
    </div>

    <hr class="section-sep" />

    <div class="param-section">
      <div class="param-heading">Animation Parameters</div>
      <div class="form-row">
        <div class="form-group"><label>Min Ani Reps</label><input type="number" min="0" bind:value={colorsCandle.minAniReps} /></div>
        <div class="form-group"><label>Max Ani Reps</label><input type="number" min="0" bind:value={colorsCandle.maxAniReps} /></div>
        <div class="form-group"><label>Min Speed</label><input type="number" min="0" bind:value={colorsCandle.minSpeed} /></div>
        <div class="form-group"><label>Max Speed</label><input type="number" min="0" bind:value={colorsCandle.maxSpeed} /></div>
        <div class="form-group"><label>Min Pause</label><input type="number" min="0" bind:value={colorsCandle.minPause} /></div>
        <div class="form-group"><label>Max Pause</label><input type="number" min="0" bind:value={colorsCandle.maxPause} /></div>
        <div class="form-group"><label>Min Reps</label><input type="number" min="0" bind:value={colorsCandle.minReps} /></div>
        <div class="form-group"><label>Max Reps</label><input type="number" min="0" bind:value={colorsCandle.maxReps} /></div>
        <div class="form-group"><label>Min Spread</label><input type="number" min="0" bind:value={colorsCandle.minSpread} /></div>
        <div class="form-group"><label>Max Spread</label><input type="number" min="0" bind:value={colorsCandle.maxSpread} /></div>
      </div>
    </div>

    <hr class="section-sep" />

    <div class="param-section">
      <div class="param-heading">Duration & Brightness</div>
      <div class="form-row">
        <div class="form-group"><label>Hours</label><input type="number" min="0" max="23" bind:value={colorsCandle.hours} /></div>
        <div class="form-group"><label>Minutes</label><input type="number" min="0" max="59" bind:value={colorsCandle.minutes} /></div>
        <div class="form-group"><label>Seconds</label><input type="number" min="0" max="59" bind:value={colorsCandle.seconds} /></div>
        <div class="form-group"><label>Brightness</label><input type="number" min="0" max="255" bind:value={colorsCandle.brightness} /></div>
      </div>
    </div>

    <button class="btn btn-primary" on:click={submitColorsCandle}>Save Colors + Candle</button>
  </div>

  <!-- Colors + Spatial -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Colors + Spatial</div>

    <div class="param-section">
      <div class="param-heading">Color Ranges (0–255)</div>
      <div class="form-row">
        <div class="form-group"><label>Min Red</label><input type="number" min="0" max="255" bind:value={colorsSpatial.minRed} /></div>
        <div class="form-group"><label>Max Red</label><input type="number" min="0" max="255" bind:value={colorsSpatial.maxRed} /></div>
        <div class="form-group"><label>Min Green</label><input type="number" min="0" max="255" bind:value={colorsSpatial.minGreen} /></div>
        <div class="form-group"><label>Max Green</label><input type="number" min="0" max="255" bind:value={colorsSpatial.maxGreen} /></div>
        <div class="form-group"><label>Min Blue</label><input type="number" min="0" max="255" bind:value={colorsSpatial.minBlue} /></div>
        <div class="form-group"><label>Max Blue</label><input type="number" min="0" max="255" bind:value={colorsSpatial.maxBlue} /></div>
      </div>
    </div>

    <hr class="section-sep" />

    <div class="param-section">
      <div class="param-heading">Animation Parameters</div>
      <div class="form-row">
        <div class="form-group"><label>Min Ani Reps</label><input type="number" min="0" bind:value={colorsSpatial.minAniReps} /></div>
        <div class="form-group"><label>Max Ani Reps</label><input type="number" min="0" bind:value={colorsSpatial.maxAniReps} /></div>
        <div class="form-group"><label>Min Speed</label><input type="number" min="0" bind:value={colorsSpatial.minSpeed} /></div>
        <div class="form-group"><label>Max Speed</label><input type="number" min="0" bind:value={colorsSpatial.maxSpeed} /></div>
        <div class="form-group"><label>Min Pause</label><input type="number" min="0" bind:value={colorsSpatial.minPause} /></div>
        <div class="form-group"><label>Max Pause</label><input type="number" min="0" bind:value={colorsSpatial.maxPause} /></div>
        <div class="form-group"><label>Min Reps</label><input type="number" min="0" bind:value={colorsSpatial.minReps} /></div>
        <div class="form-group"><label>Max Reps</label><input type="number" min="0" bind:value={colorsSpatial.maxReps} /></div>
        <div class="form-group"><label>Min Spread</label><input type="number" min="0" bind:value={colorsSpatial.minSpread} /></div>
        <div class="form-group"><label>Max Spread</label><input type="number" min="0" bind:value={colorsSpatial.maxSpread} /></div>
      </div>
    </div>

    <hr class="section-sep" />

    <div class="param-section">
      <div class="param-heading">Duration & Brightness</div>
      <div class="form-row">
        <div class="form-group"><label>Hours</label><input type="number" min="0" max="23" bind:value={colorsSpatial.hours} /></div>
        <div class="form-group"><label>Minutes</label><input type="number" min="0" max="59" bind:value={colorsSpatial.minutes} /></div>
        <div class="form-group"><label>Seconds</label><input type="number" min="0" max="59" bind:value={colorsSpatial.seconds} /></div>
        <div class="form-group"><label>Brightness</label><input type="number" min="0" max="255" bind:value={colorsSpatial.brightness} /></div>
      </div>
    </div>

    <button class="btn btn-primary" on:click={submitColorsSpatial}>Save Colors + Spatial</button>
  </div>

  <!-- Candle -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Candle</div>
    <p style="font-size:0.85rem;color:var(--color-text-muted);margin-bottom:0.75rem;">
      Each lamp flickers independently like a candle flame until switched off.
    </p>
    <HueSatPicker bind:hue={candle.hue} bind:saturation={candle.saturation} brightness={candle.brightness} />
    <div class="form-row" style="margin-bottom:0.75rem;">
      <div class="form-group"><label>Brightness (0–255)</label><input type="number" min="0" max="255" bind:value={candle.brightness} /></div>
    </div>
    <button class="btn {candleActive ? 'btn-warning' : 'btn-primary'}" on:click={toggleCandle}>
      {candleActive ? 'Turn Off Candle' : 'Start Candle'}
    </button>
  </div>

  <!-- Hearth -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Hearth</div>
    <p style="font-size:0.85rem;color:var(--color-text-muted);margin-bottom:0.75rem;">
      Every window burns like a candle, gutters out on its own, stays dark a while and
      catches again. Runs forever from one broadcast — nothing is sent per frame. The dark
      stretch is the battery saving as much as the effect.
    </p>
    <HueSatPicker bind:hue={hearth.hue} bind:saturation={hearth.saturation} brightness={hearth.brightness} />
    <div class="form-row">
      <div class="form-group"><label>Burn min (s)</label><input type="number" min="5" max="3600" bind:value={hearth.minBurnS} /></div>
      <div class="form-group"><label>Burn max (s)</label><input type="number" min="5" max="3600" bind:value={hearth.maxBurnS} /></div>
      <div class="form-group"><label>Dark min (s)</label><input type="number" min="0" max="3600" bind:value={hearth.minDarkS} /></div>
      <div class="form-group"><label>Dark max (s)</label><input type="number" min="0" max="3600" bind:value={hearth.maxDarkS} /></div>
      <div class="form-group"><label>Brightness cap</label><input type="number" min="1" max="255" bind:value={hearth.brightness} /></div>
      <div class="form-group"><label>Hue variance</label><input type="number" min="0" max="40" bind:value={hearth.hueVariance} /></div>
      <div class="form-group"><label>Gust chance (%)</label><input type="number" min="0" max="30" bind:value={hearth.flarePercent} /></div>
      <div class="form-group"><label>Catch / gutter (ms)</label><input type="number" min="100" max="10000" step="100" bind:value={hearth.fadeOutMs} /></div>
    </div>
    <p style="font-size:0.85rem;color:var(--color-text-muted);margin-bottom:0.75rem;">
      About <strong>{hearthLit}%</strong> of windows lit at any moment — roughly
      <strong>{hearthLoad}%</strong> of the LED draw of holding them all on at full.
    </p>
    <button class="btn {hearthActive ? 'btn-warning' : 'btn-primary'}" on:click={toggleHearth}>
      {hearthActive ? 'Stop Hearth' : 'Start Hearth'}
    </button>
  </div>

  <!-- Bioluminescence -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Bioluminescence</div>
    <p style="font-size:0.85rem;color:var(--color-text-muted);margin-bottom:0.75rem;">
      Each lamp pulses independently at random intervals with a slow blue-green glow.
    </p>
    <HueSatPicker bind:hue={bioLum.hue} bind:saturation={bioLum.saturation} brightness={bioLum.brightness} />
    <div class="form-row">
      <div class="form-group"><label>Min interval (ms)</label><input type="number" min="100" max="30000" step="100" bind:value={bioLum.minInterval} /></div>
      <div class="form-group"><label>Max interval (ms)</label><input type="number" min="100" max="60000" step="100" bind:value={bioLum.maxInterval} /></div>
      <div class="form-group"><label>Fade duration (ms)</label><input type="number" min="100" max="10000" step="100" bind:value={bioLum.fadeDuration} /></div>
      <div class="form-group"><label>Hue variance</label><input type="number" min="0" max="127" bind:value={bioLum.hueVariance} /></div>
      <div class="form-group"><label>Brightness</label><input type="number" min="0" max="255" bind:value={bioLum.brightness} /></div>
      <div class="form-group"><label>Reps (0=∞)</label><input type="number" min="0" max="999" bind:value={bioLum.repetitions} /></div>
    </div>
    <button class="btn {bioLumActive ? 'btn-warning' : 'btn-primary'}" on:click={toggleBioluminescence}>
      {bioLumActive ? 'Stop Bioluminescence' : 'Start Bioluminescence'}
    </button>
  </div>

  <!-- Breath -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Breath</div>
    <p style="font-size:0.85rem;color:var(--color-text-muted);margin-bottom:0.75rem;">
      All lamps fade in and out like breathing. Lamps farther from the chirp spot start later, by up to the spread, so the ripple runs outward from it.
      With Wave every, each lamp breathes once per wave and stays dark until the next wave leaves the middle; 0 breathes without a break.
    </p>
    <HueSatPicker bind:hue={breath.hue} bind:saturation={breath.saturation} brightness={breath.brightness} />
    <div class="form-row">
      <div class="form-group"><label>Cycle (ms)</label><input type="number" min="500" max="30000" step="500" bind:value={breath.cycleDuration} /></div>
      <div class="form-group"><label>Spread (ms)</label><input type="number" min="0" max="10000" step="250" bind:value={breath.spreadDelay} /></div>
      <div class="form-group"><label>Brightness</label><input type="number" min="0" max="255" bind:value={breath.brightness} /></div>
      <div class="form-group"><label>Wave every (ms)</label><input type="number" min="0" max="120000" step="500" bind:value={breath.waveEvery} /></div>
    </div>
    <button class="btn {breathActive ? 'btn-warning' : 'btn-primary'}" on:click={toggleBreath}>
      {breathActive ? 'Stop Breath' : 'Start Breath'}
    </button>
  </div>

  <DistanceWave card />

  <!-- Good Morning / Good Night -->
  <div class="card">
    <div class="card-title">Good Morning / Good Night Times</div>
    <div class="form-row" style="align-items:flex-end;">
      <div class="time-block">
        <div class="param-heading">Good Morning</div>
        <div class="form-row">
          <div class="form-group">
            <label>Hour</label>
            <input type="number" min="0" max="23" bind:value={goodMorningHour} />
          </div>
          <div class="form-group">
            <label>Minute</label>
            <input type="number" min="0" max="59" bind:value={goodMorningMinute} />
          </div>
        </div>
      </div>
      <div class="time-block">
        <div class="param-heading">Good Night</div>
        <div class="form-row">
          <div class="form-group">
            <label>Hour</label>
            <input type="number" min="0" max="23" bind:value={goodNightHour} />
          </div>
          <div class="form-group">
            <label>Minute</label>
            <input type="number" min="0" max="59" bind:value={goodNightMinute} />
          </div>
        </div>
      </div>
    </div>
    <p style="font-size:0.8rem; color:var(--color-text-muted); margin-top:0.5rem;">
      These times are sent as part of the animation params (hours/minutes fields).
    </p>
  </div>
</div>

<style>
  .param-section {
    margin-bottom: 0.5rem;
  }

  .param-heading {
    font-size: 0.78rem;
    font-weight: 600;
    color: var(--color-text-muted);
    text-transform: uppercase;
    letter-spacing: 0.05em;
    margin-bottom: 0.5rem;
  }

  .time-block {
    flex: 1;
    min-width: 200px;
  }

  .palettes {
    display: grid;
    grid-template-columns: repeat(auto-fill, minmax(130px, 1fr));
    gap: 0.5rem;
    margin-bottom: 1rem;
  }

  .palette {
    display: flex;
    flex-direction: column;
    gap: 0.35rem;
    padding: 0.4rem;
    border: 2px solid transparent;
    border-radius: 8px;
    background: var(--color-surface);
    color: inherit;
    font: inherit;
    font-size: 0.8rem;
    cursor: pointer;
    text-align: left;
  }

  .palette.chosen {
    border-color: var(--color-accent);
  }

  .swatch {
    display: block;
    height: 28px;
    border-radius: 5px;
  }

  .slider-row {
    display: flex;
    align-items: center;
    gap: 0.75rem;
    margin-top: 2.25rem;
  }

  .slider-container {
    flex: 1;
  }

  .slider-val {
    min-width: 40px;
    font-size: 0.85rem;
    font-weight: 600;
    color: var(--color-accent);
    text-align: right;
  }
</style>
