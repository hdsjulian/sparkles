<script>
  import { onMount } from 'svelte';
  import { getMidiParams, setMidiParams, getColors, setColors, getAudioLevel, setRmsThresholds, getAddressList } from '$lib/api.js';
  import NoUiSlider from '$lib/components/NoUiSlider.svelte';
  import { PALETTES, gradient } from '$lib/palettes.js';

  let error = '';
  let successMsg = '';
  let loaded = false;

  // ---- Five-step level test ----------------------------------------------
  // aubio owns the audio device, so nothing else can open it. It reports what it
  // hears to /audioLevel and this samples that — the browser never touches audio.
  const TEST_STEPS = 5;
  const STEP_SECONDS = 3;
  const LEAD_SECONDS = 2;   // start the note before anything is measured
  // What to aim for at each step, so the loudness is prompted rather than guessed
  const STEP_LABELS = [
    'barely audible — only just singing',
    'quiet',
    'normal singing voice',
    'loud',
    'as loud as you will ever perform',
  ];
  let levelTest = { step: 0, phase: 'idle', remaining: 0, results: [],
                    error: '', live: null, stale: true, saved: null };
  let liveTimer = null;
  // Bumped only when the test writes new thresholds, so the slider below can be
  // re-keyed to show them. noUiSlider is built once at mount and ignores later
  // prop changes, which is the other half of why saving looked like a no-op.
  let rmsVersion = 0;

  async function pollLive() {
    try {
      const l = await getAudioLevel();
      levelTest.live = l.db;
      levelTest.stale = l.stale;
    } catch {
      levelTest.stale = true;
    }
    levelTest = levelTest;
  }

  function startLiveMeter() {
    if (liveTimer) return;
    pollLive();
    liveTimer = setInterval(pollLive, 400);
  }

  function stopLiveMeter() {
    if (liveTimer) clearInterval(liveTimer);
    liveTimer = null;
  }

  async function countdown(phase, seconds) {
    levelTest.phase = phase;
    for (let left = seconds; left > 0; left--) {
      levelTest.remaining = left;
      levelTest = levelTest;
      await new Promise(r => setTimeout(r, 1000));
    }
  }

  async function recordStep() {
    levelTest.error = '';
    // Lead-in first: measuring from the instant of the click would catch the
    // breath before the note and drag the step down.
    await countdown('ready', LEAD_SECONDS);

    levelTest.phase = 'recording';
    levelTest.remaining = STEP_SECONDS;
    levelTest = levelTest;
    const samples = [];
    const started = Date.now();
    const until = started + STEP_SECONDS * 1000;
    while (Date.now() < until) {
      try {
        const l = await getAudioLevel();
        // ignore the digital floor: silence would drag the average down and make
        // a step look quieter than it was actually sung
        if (!l.stale && typeof l.db === 'number' && l.db > -90) samples.push(l.db);
      } catch { /* keep sampling, one dropped read does not spoil a step */ }
      levelTest.remaining = Math.max(0, Math.ceil((until - Date.now()) / 1000));
      levelTest = levelTest;
      await new Promise(r => setTimeout(r, 200));
    }
    levelTest.phase = 'idle';
    if (!samples.length) {
      levelTest.error = 'Heard nothing — is aubio running and the input right?';
      levelTest = levelTest;
      return;
    }
    const avg = samples.reduce((a, b) => a + b, 0) / samples.length;
    const previous = levelTest.results[levelTest.results.length - 1];
    levelTest.results = [...levelTest.results, {
      step: levelTest.step + 1,
      db: avg,
      peak: Math.max(...samples),
      // step up from the previous level: the five steps are only meaningful if
      // each one is actually louder than the last
      delta: previous ? avg - previous.db : null,
    }];
    levelTest.step += 1;
    levelTest = levelTest;
  }

  function resetTest() {
    levelTest = { step: 0, phase: 'idle', remaining: 0, results: [], error: '',
                  live: levelTest.live, stale: levelTest.stale };
  }

  $: notLouder = levelTest.results.filter(r => r.delta !== null && r.delta <= 0);

  // quietest step sets the gate, loudest sets the top of the range
  $: testMin = levelTest.results.length ? Math.min(...levelTest.results.map(r => r.db)) : null;
  $: testMax = levelTest.results.length ? Math.max(...levelTest.results.map(r => r.db)) : null;

  async function applyTest() {
    levelTest.error = '';
    try {
      const res = await setRmsThresholds(testMin.toFixed(1), testMax.toFixed(1));
      rmsMin = res.rmsMin;
      rmsMax = res.rmsMax;
      rmsVersion += 1;
      levelTest.saved = { rmsMin: res.rmsMin, rmsMax: res.rmsMax, at: new Date() };
      // the page-level banner is ~200 lines of markup above this card, so it is
      // off screen exactly when it is needed — confirm in place as well
      successMsg = `RMS range set to ${res.rmsMin} … ${res.rmsMax} dB and saved`;
      setTimeout(() => { successMsg = ''; }, 3000);
    } catch (e) {
      levelTest.error = e.message;
    }
    levelTest = levelTest;
  }

  // Param state
  let valMin = 0;
  let valMax = 127;
  let satMin = 0;
  let satMax = 255;
  let hue = 180;
  let saturation = 200;
  let rangeMin = 200;
  let rangeMax = 800;
  let rmsMin = -60;
  let rmsMax = 0;
  // the numbers the master and aubio use, MIDI_MODE and FREQUENCY_MODE in MyDefines.h
  const MIDI_MODE = 1;
  const FREQUENCY_MODE = 2;
  let mode = FREQUENCY_MODE;
  let distanceSwitch = false;
  let distanceMode = 0; // 0 = brightness, 1 = delay
  // falloff radius in m; 0 on the wire means the boards use the calibrated max
  let distance = 20;
  let falloffAuto = true;
  let calibratedMax = 0;
  let distanceEdge = 50; // % of the centre's brightness a board at the falloff radius gets
  let shimmerHue = 31;
  let shimmerSat = 255;
  // -1 its own hue and saturation, else one of the drift's palettes
  let shimmerPalette = -1;
  // what its own colour does with pitch, as the pi has it: redder and whiter going up
  $: ownStops = (() => {
    const base = Math.round(shimmerHue * 255 / 360);
    return [[base, shimmerSat], [Math.max(0, base - 7), Math.round(shimmerSat / 2)], [Math.max(0, base - 14), 0]];
  })();

  // Slider refs for programmatic update
  let pitchSlider;
  let valSlider;
  let satSliderComp;
  let hueSlider;
  let satSingleSlider;
  let dbSlider;
  let distSlider;
  let shimmerHueSlider;
  let shimmerSatSlider;

  const instruments = [
    { label: 'Clarinet',   min: 180, max: 620 },
    { label: 'Alto Sax',   min: 138, max: 880 },
    { label: 'Tenor Sax',  min: 104, max: 698 },
    { label: 'Flute',      min: 262, max: 2093 },
    { label: 'Trumpet',    min: 165, max: 988 },
    { label: 'Low Voice',  min: 85,  max: 255 },
    { label: 'Mid Voice',  min: 165, max: 622 },
    { label: 'High Voice', min: 255, max: 1100 },
  ];

  import { onDestroy } from 'svelte';
  onDestroy(stopLiveMeter);

  onMount(async () => {
    startLiveMeter();
    try {
      const p = await getMidiParams();
      valMin = p.valMin ?? 0;
      valMax = p.valMax ?? 127;
      satMin = p.satMin ?? 0;
      satMax = p.satMax ?? 255;
      hue = p.hue ?? 180;
      saturation = p.saturation ?? 200;
      rangeMin = p.rangeMin ?? 200;
      rangeMax = p.rangeMax ?? 800;
      rmsMin = p.rmsMin ?? -60;
      rmsMax = p.rmsMax ?? 0;
      mode = p.mode ?? FREQUENCY_MODE;
      falloffAuto = !(p.distance > 0);
      if (!falloffAuto) distance = p.distance;
      distanceSwitch = !!p.distanceSwitch;
      distanceMode = p.distanceMode ?? 0;
      distanceEdge = p.distanceEdge ?? 50;
      // raspi color store is the source of truth for hues
      const c = await getColors();
      hue = c.midi?.hue ?? hue;
      saturation = c.midi?.saturation ?? saturation;
      shimmerHue = c.shimmer?.hue ?? shimmerHue;
      shimmerSat = c.shimmer?.saturation ?? shimmerSat;
      shimmerPalette = c.shimmer?.palette ?? -1;
      loaded = true;
    } catch (e) {
      error = `Failed to load MIDI params: ${e.message}`;
      loaded = true;
    }
    // only for showing what auto falloff means, the page works without it
    try {
      const data = await getAddressList();
      calibratedMax = Math.max(0, ...(data.addresses ?? []).map(d => d.distance ?? 0));
      // a hand-set radius starts from the calibrated one
      if (falloffAuto && calibratedMax > 0) distance = Math.min(100, Math.max(1, Math.round(calibratedMax)));
    } catch (e) {
      calibratedMax = 0;
    }
  });

  // straight to the lamps, the next shimmer frame has it
  async function pickShimmerPalette(i) {
    error = '';
    shimmerPalette = i;
    try {
      await setColors({ shimmerPalette: i });
      successMsg = i < 0 ? 'Shimmer back to its own colour' : `Shimmer in ${PALETTES[i].name}`;
      setTimeout(() => { successMsg = ''; }, 2500);
    } catch (e) {
      error = e.message;
    }
  }

  function applyPreset(inst) {
    rangeMin = inst.min;
    rangeMax = inst.max;
    if (pitchSlider) pitchSlider.setValues([inst.min, inst.max]);
  }

  async function handleSubmit() {
    error = '';
    successMsg = '';
    try {
      await setMidiParams({
        minVal: valMin,
        maxVal: valMax,
        minSat: satMin,
        maxSat: satMax,
        midiSaturation: saturation,
        midiHue: hue,
        rangeMin,
        rangeMax,
        minDb: rmsMin,
        maxDb: rmsMax,
        distance: falloffAuto ? 0 : distance,
        distanceSwitch: distanceSwitch ? 1 : 0,
        distanceMode,
        distanceEdge,
        mode
      });
      await setColors({
        midiHue: hue,
        midiSaturation: saturation,
        shimmerHue,
        shimmerSaturation: shimmerSat,
        shimmerPalette
      });
      successMsg = 'MIDI params saved';
      setTimeout(() => { successMsg = ''; }, 2500);
    } catch (e) {
      error = e.message;
    }
  }
</script>

<div class="page-content">
  <h1 class="page-title">MIDI Settings</h1>

  {#if error}
    <div class="status-msg error">{error}</div>
  {/if}
  {#if successMsg}
    <div class="status-msg success">{successMsg}</div>
  {/if}

  {#if !loaded}
    <div class="card" style="text-align:center; color:var(--color-text-muted); padding:2rem;">Loading...</div>
  {:else}

  <!-- Mode toggle -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Mode</div>
    <div class="mode-toggle">
      <button
        class="btn {mode === MIDI_MODE ? 'btn-primary' : 'btn-ghost'}"
        on:click={() => { mode = MIDI_MODE; }}
      >MIDI</button>
      <button
        class="btn {mode === FREQUENCY_MODE ? 'btn-primary' : 'btn-ghost'}"
        on:click={() => { mode = FREQUENCY_MODE; }}
      >Frequency</button>
    </div>
  </div>

  <!-- Instrument presets (frequency mode) -->
  {#if mode === FREQUENCY_MODE}
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Instrument Presets</div>
    <div class="preset-grid">
      {#each instruments as inst}
        <button class="btn btn-ghost btn-sm" on:click={() => applyPreset(inst)}>
          {inst.label}<br><span class="preset-range">{inst.min}–{inst.max} Hz</span>
        </button>
      {/each}
    </div>
  </div>
  {/if}

  <!-- Pitch Range -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Pitch Range {mode === FREQUENCY_MODE ? '(Hz)' : '(MIDI note)'}</div>
    <div class="slider-row">
      <span class="slider-val">{rangeMin}</span>
      <div class="slider-container">
        <NoUiSlider
          bind:this={pitchSlider}
          min={mode === FREQUENCY_MODE ? 20 : 0}
          max={mode === FREQUENCY_MODE ? 4000 : 127}
          start={[rangeMin, rangeMax]}
          step={1}
          connect={true}
          tooltips={true}
          on:change={(e) => { rangeMin = e.detail[0]; rangeMax = e.detail[1]; }}
        />
      </div>
      <span class="slider-val">{rangeMax}</span>
    </div>
  </div>

  <!-- Val Range -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Velocity / Val Range (0–127)</div>
    <div class="slider-row">
      <span class="slider-val">{valMin}</span>
      <div class="slider-container">
        <NoUiSlider
          bind:this={valSlider}
          min={0}
          max={127}
          start={[valMin, valMax]}
          step={1}
          connect={true}
          tooltips={true}
          on:change={(e) => { valMin = e.detail[0]; valMax = e.detail[1]; }}
        />
      </div>
      <span class="slider-val">{valMax}</span>
    </div>
  </div>

  <!-- Saturation Range -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Saturation Range (0–255)</div>
    <div class="slider-row">
      <span class="slider-val">{satMin}</span>
      <div class="slider-container">
        <NoUiSlider
          bind:this={satSliderComp}
          min={0}
          max={255}
          start={[satMin, satMax]}
          step={1}
          connect={true}
          tooltips={true}
          on:change={(e) => { satMin = e.detail[0]; satMax = e.detail[1]; }}
        />
      </div>
      <span class="slider-val">{satMax}</span>
    </div>
  </div>

  <!-- Hue (single) -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">MIDI Hue (0–360)</div>
    <div class="slider-row">
      <span class="slider-val">{hue}</span>
      <div class="slider-container">
        <NoUiSlider
          bind:this={hueSlider}
          min={0}
          max={360}
          start={hue}
          step={1}
          connect={true}
          tooltips={true}
          on:change={(e) => { hue = e.detail; }}
        />
      </div>
    </div>
  </div>

  <!-- Saturation single -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">MIDI Saturation (0–255)</div>
    <div class="slider-row">
      <span class="slider-val">{saturation}</span>
      <div class="slider-container">
        <NoUiSlider
          bind:this={satSingleSlider}
          min={0}
          max={255}
          start={saturation}
          step={1}
          connect={true}
          tooltips={true}
          on:change={(e) => { saturation = e.detail; }}
        />
      </div>
    </div>
  </div>

  <!-- Shimmer (mic) color -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Shimmer / Mic colour</div>
    <div class="palettes">
      <button class="palette" class:chosen={shimmerPalette < 0} on:click={() => pickShimmerPalette(-1)}>
        <span class="swatch" style="background:{gradient(ownStops)}"></span>
        <span>Own colour (default)</span>
      </button>
      {#each PALETTES as p, i}
        <button class="palette" class:chosen={shimmerPalette === i} on:click={() => pickShimmerPalette(i)}>
          <span class="swatch" style="background:{gradient(p.stops)}"></span>
          <span>{p.name}</span>
        </button>
      {/each}
    </div>
    <p class="hint">Low notes sit at the left of the swatch, high ones at the right. The palettes are the drift's;
      the headband keeps its own colours.</p>
    {#if shimmerPalette < 0}
    <div class="card-title">Shimmer / Mic Hue (0–360)</div>
    <div class="slider-row" style="margin-bottom:0.75rem;">
      <span class="slider-val">{shimmerHue}</span>
      <div class="slider-container">
        <NoUiSlider
          bind:this={shimmerHueSlider}
          min={0}
          max={360}
          start={shimmerHue}
          step={1}
          connect={true}
          tooltips={true}
          on:change={(e) => { shimmerHue = e.detail; }}
        />
      </div>
    </div>
    <div class="card-title">Shimmer / Mic Saturation (0–255)</div>
    <div class="slider-row">
      <span class="slider-val">{shimmerSat}</span>
      <div class="slider-container">
        <NoUiSlider
          bind:this={shimmerSatSlider}
          min={0}
          max={255}
          start={shimmerSat}
          step={1}
          connect={true}
          tooltips={true}
          on:change={(e) => { shimmerSat = e.detail; }}
        />
      </div>
    </div>
    {/if}
  </div>

  <!-- dB Range -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Sound Level Test</div>
    <p class="hint">
      Sing a sustained note at five steadily louder levels, three seconds each — from
      barely audible to as loud as you will ever perform. The quietest step becomes the
      gate, the loudest the top of the range. Saved on the pi, so it survives a reboot,
      and it stops the detector from deriving its own thresholds from the room.
    </p>

    <div class="live-row">
      <span class="muted">input</span>
      {#if levelTest.stale}
        <span class="live-bad">no signal — is aubio running?</span>
      {:else}
        <span class="live-db">{levelTest.live?.toFixed(1)} dB</span>
        <span class="live-bar"><span class="live-fill"
          style="width:{Math.max(0, Math.min(100, ((levelTest.live ?? -90) + 90) * 1.4))}%"></span></span>
      {/if}
    </div>

    {#if levelTest.error}
      <div class="status-msg error">{levelTest.error}</div>
    {/if}
    {#if levelTest.saved}
      <div class="status-msg success">
        Saved — gate {levelTest.saved.rmsMin} dB, top {levelTest.saved.rmsMax} dB.
        Stored on the pi and picked up by the detector within 30 s.
      </div>
    {/if}

    {#if levelTest.results.length}
      <table class="level-table">
        <thead><tr><th>step</th><th>level</th><th>average</th><th>peak</th><th>step up</th></tr></thead>
        <tbody>
          {#each levelTest.results as r}
            <tr>
              <td>{r.step}</td>
              <td class="muted">{STEP_LABELS[r.step - 1].split(' —')[0]}</td>
              <td>{r.db.toFixed(1)} dB</td>
              <td>{r.peak.toFixed(1)} dB</td>
              <td class:warn={r.delta !== null && r.delta <= 0}>
                {r.delta === null ? '—' : `${r.delta > 0 ? '+' : ''}${r.delta.toFixed(1)} dB`}
              </td>
            </tr>
          {/each}
        </tbody>
      </table>
      {#if notLouder.length}
        <p class="hint warn" style="margin-top:0.5rem;">
          Step{notLouder.length > 1 ? 's' : ''} {notLouder.map(r => r.step).join(', ')}
          {notLouder.length > 1 ? 'were' : 'was'} no louder than the one before. The range still
          works, but redoing those gives a truer spread.
        </p>
      {/if}
    {/if}

    {#if levelTest.step < TEST_STEPS}
      <div class="step-prompt">
        <span class="step-num">step {levelTest.step + 1} of {TEST_STEPS}</span>
        <strong>{STEP_LABELS[levelTest.step]}</strong>
        {#if levelTest.phase === 'ready'}
          <span class="step-cue">take a breath and start the note</span>
        {:else if levelTest.phase === 'recording'}
          <span class="step-cue recording">measuring — hold it steady</span>
        {/if}
      </div>
    {/if}

    <div class="btn-row" style="margin-top:0.75rem;">
      {#if levelTest.step < TEST_STEPS}
        <button class="btn btn-primary" on:click={recordStep}
                disabled={levelTest.phase !== 'idle'}>
          {#if levelTest.phase === 'ready'}
            Start singing… {levelTest.remaining}
          {:else if levelTest.phase === 'recording'}
            Hold it… {levelTest.remaining}s
          {:else}
            Record step {levelTest.step + 1} of {TEST_STEPS}
          {/if}
        </button>
      {:else if levelTest.saved}
        <button class="btn btn-secondary" on:click={applyTest}>Set again</button>
      {:else}
        <button class="btn btn-primary" on:click={applyTest}>
          Set {testMin?.toFixed(1)} … {testMax?.toFixed(1)} dB
        </button>
      {/if}
      {#if levelTest.results.length}
        <button class="btn btn-ghost" on:click={resetTest} disabled={levelTest.recording}>Start over</button>
      {/if}
    </div>
  </div>

  <div class="card">
    <div class="card-title">RMS dB Range</div>
    <div class="slider-row">
      <span class="slider-val">{rmsMin} dB</span>
      <div class="slider-container">
        {#key rmsVersion}
        <NoUiSlider
          bind:this={dbSlider}
          min={-120}
          max={0}
          start={[rmsMin, rmsMax]}
          step={1}
          connect={true}
          tooltips={true}
          on:change={(e) => { rmsMin = e.detail[0]; rmsMax = e.detail[1]; }}
        />
        {/key}
      </div>
      <span class="slider-val">{rmsMax} dB</span>
    </div>
  </div>

  <!-- Distance -->
  <div class="card" style="margin-bottom:1.25rem;">
    <div class="card-title">Distance</div>
    <p class="hint">Shapes the background shimmer by each lamp's distance from the last distance calibration.</p>

    <div class="switch-row">
      <label class="switch">
        <input type="checkbox" bind:checked={distanceSwitch} />
        <span class="slider-track"></span>
      </label>
      <span class="switch-label">Enable Distance Control</span>
    </div>

    {#if distanceSwitch}
      <div class="radio-group" style="margin-top:0.75rem;">
        <div class="card-title">Distance Mode</div>
        <label class="radio-label">
          <input type="radio" bind:group={distanceMode} value={0} />
          Brightness
        </label>
        <label class="radio-label">
          <input type="radio" bind:group={distanceMode} value={1} />
          Delay
        </label>
        <label class="radio-label">
          <input type="radio" bind:group={distanceMode} value={2} />
          Reach
        </label>
      </div>
      <p class="hint" style="margin-top:0.5rem;">
        {#if distanceMode === 0}
          Lamps farther out shimmer dimmer, the same at any volume.
        {:else if distanceMode === 1}
          Lamps farther out follow your voice later, as late as the sound reaches them: a tenth of a second at most.
        {:else}
          The louder you sing, the farther out the shimmer reaches. The quietest singing lights a fifth of the
          way, the loudest all of it; lamps beyond the reach stay dark.
        {/if}
      </p>

      {#if distanceMode === 0 || distanceMode === 2}
        <div class="switch-row" style="margin-top:0.75rem;">
          <label class="switch">
            <input type="checkbox" bind:checked={falloffAuto} />
            <span class="slider-track"></span>
          </label>
          <span class="switch-label">
            {distanceMode === 2 ? 'Reach out to' : 'Fall off to'} the calibrated max
            ({calibratedMax > 0 ? `${calibratedMax.toFixed(1)} m` : 'no calibration yet'})
          </span>
        </div>
        {#if !falloffAuto}
          <div class="slider-row" style="margin-top:0.75rem;">
            <span class="slider-val">{distance} m</span>
            <div class="slider-container">
              <NoUiSlider
                bind:this={distSlider}
                min={1}
                max={100}
                start={distance}
                step={1}
                connect={true}
                tooltips={true}
                on:change={(e) => { distance = Math.round(e.detail); }}
              />
            </div>
          </div>
        {/if}
      {/if}

      {#if distanceMode === 0}
        <div class="card-title" style="margin-top:1rem;">Brightness at the edge</div>
        <p class="hint">
          Centre 100% · halfway {Math.round(100 - (100 - distanceEdge) / 2)}% · edge {distanceEdge}%
          of what your voice gives the centre. Lower is a steeper falloff.
        </p>
        <div class="slider-row">
          <span class="slider-val">{distanceEdge}%</span>
          <div class="slider-container">
            <NoUiSlider
              min={0}
              max={100}
              start={distanceEdge}
              step={1}
              connect={true}
              tooltips={true}
              on:change={(e) => { distanceEdge = Math.round(e.detail); }}
            />
          </div>
        </div>
      {/if}
    {/if}
  </div>

  <button class="btn btn-primary" style="min-width:160px;" on:click={handleSubmit}>
    Save MIDI Settings
  </button>

  {/if}
</div>

<style>
  .step-prompt { display: flex; flex-wrap: wrap; align-items: baseline; gap: 0.5rem;
                 padding: 0.55rem 0.7rem; margin-bottom: 0.25rem; border-radius: var(--radius);
                 background: rgba(255,255,255,0.04); }
  .step-num { font-size: 0.75rem; text-transform: uppercase; letter-spacing: 0.05em;
              color: var(--color-text-muted); }
  .step-cue { font-size: 0.8rem; color: var(--color-text-muted); }
  .step-cue.recording { color: var(--color-ok, #4fbf7a); }
  .warn { color: #e9a04f; }

  .hint { font-size: 0.85rem; color: var(--color-text-muted); margin-bottom: 0.75rem; }
  .palettes {
    display: grid;
    grid-template-columns: repeat(auto-fill, minmax(130px, 1fr));
    gap: 0.5rem;
    margin-bottom: 0.75rem;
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
  .palette.chosen { border-color: var(--color-accent); }
  .swatch { display: block; height: 28px; border-radius: 5px; }
  .muted { color: var(--color-text-muted); font-size: 0.8rem; }
  .live-row { display: flex; align-items: center; gap: 0.6rem; margin-bottom: 0.75rem; }
  .live-db { font-variant-numeric: tabular-nums; font-weight: 700; min-width: 5rem; }
  .live-bad { color: var(--color-low, #f44336); font-size: 0.85rem; }
  .live-bar { flex: 1; height: 8px; border-radius: 4px; background: rgba(255,255,255,0.08); overflow: hidden; }
  .live-fill { display: block; height: 100%; background: var(--color-ok, #4fbf7a); transition: width 0.2s linear; }
  .level-table { width: 100%; font-size: 0.85rem; border-collapse: collapse; }
  .level-table th { text-align: left; color: var(--color-text-muted); font-weight: 500; padding: 0.2rem 0; }
  .level-table td { padding: 0.15rem 0; font-variant-numeric: tabular-nums; }

  .mode-toggle {
    display: flex;
    gap: 0.5rem;
  }

  .preset-grid {
    display: flex;
    flex-wrap: wrap;
    gap: 0.5rem;
  }

  .preset-grid .btn {
    flex-direction: column;
    line-height: 1.3;
    text-align: center;
  }

  .preset-range {
    font-size: 0.7rem;
    color: var(--color-text-muted);
    font-weight: 400;
  }

  .slider-row {
    display: flex;
    align-items: center;
    gap: 0.75rem;
  }

  .slider-container {
    flex: 1;
  }

  .slider-val {
    min-width: 50px;
    font-size: 0.85rem;
    font-weight: 600;
    color: var(--color-accent);
    text-align: right;
  }

  .radio-group {
    display: flex;
    flex-direction: column;
    gap: 0.4rem;
  }

  .radio-label {
    display: flex;
    align-items: center;
    gap: 0.5rem;
    font-size: 0.9rem;
    color: var(--color-text);
    cursor: pointer;
  }

  .radio-label input[type="radio"] {
    accent-color: var(--color-accent);
    width: 16px;
    height: 16px;
  }
</style>
