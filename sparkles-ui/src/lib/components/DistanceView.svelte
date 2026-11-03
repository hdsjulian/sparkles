<script>
  import { onMount } from 'svelte';
  import { devices } from '$lib/stores.js';
  import { getAddressList, distanceView } from '$lib/api.js';
  import NoUiSlider from '$lib/components/NoUiSlider.svelte';

  // a burst is running: the lamps are listening for chirps
  export let running = false;

  // the master's palettes: rainbow in order, red out to pink, or these four
  // repeating, neighbours far apart (MessageHandler::showDistanceView)
  const ALTERNATE = [0, 96, 160, 64];
  // FastLED's rainbow hue (0-255) to a css one, near enough for a swatch
  const STOPS = [[0, 0], [32, 30], [64, 60], [96, 120], [128, 180], [160, 240], [192, 280], [224, 320], [256, 360]];

  let bands = 6;
  let palette = 'rainbow';
  let brightness = 120;
  let path = [];        // the bands zoomed into, outermost first
  let radius = 5;
  let slider;
  let showing = '';     // 'bands', 'radius' or ''
  let error = '';

  onMount(async () => {
    if ($devices.size > 0) return;
    // opened straight on this page: the list otherwise comes with the main page
    try {
      const data = await getAddressList();
      devices.update(map => {
        const next = new Map(map);
        (data.addresses ?? []).forEach(d => next.set(d.id, { ...map.get(d.id), ...d, boardId: d.id }));
        return next;
      });
    } catch {
      error = 'No lamp list from the master';
    }
  });

  $: distances = [...$devices.values()].map(d => d.distance).filter(d => d > 0);
  $: unmeasured = $devices.size - distances.length;
  $: maxD = distances.length ? Math.max(...distances) : 0;
  $: range = rangeOf(path, maxD);
  $: legend = Array.from({ length: bands }, (_, k) => {
    const w = (range.hi - range.lo) / bands;
    const lo = range.lo + k * w;
    const hi = k === bands - 1 ? range.hi : lo + w;
    return { k, lo, hi, hue: hueOf(k, bands, palette), count: distances.filter(d => d >= lo && d < hi).length };
  });
  $: inside = distances.filter(d => d <= radius).length;

  // the farthest lamp sits inside the last band, not on its edge. A function and
  // not only the $: above: a click sets path and sends in one go, before $: runs
  function rangeOf(path, maxD) {
    return path.length ? path[path.length - 1] : { lo: 0, hi: +(maxD + 0.01).toFixed(2) };
  }

  function hueOf(k, n, pal) {
    return pal === 'alternate' ? ALTERNATE[k % 4] : (n > 1 ? Math.floor(k * 224 / (n - 1)) : 0);
  }

  function swatch(hue) {
    let i = 0;
    while (i < STOPS.length - 2 && hue > STOPS[i + 1][0]) i++;
    const [h0, c0] = STOPS[i], [h1, c1] = STOPS[i + 1];
    return `hsl(${c0 + (c1 - c0) * (hue - h0) / (h1 - h0)}, 100%, 50%)`;
  }

  async function send(params) {
    error = '';
    try {
      await distanceView({ brightness, ...params });
    } catch (e) {
      error = e.message;
    }
  }

  function showBands() {
    showing = 'bands';
    const r = rangeOf(path, maxD);
    send({ mode: 'bands', lo: r.lo, hi: r.hi, bands, palette, unmeasured: path.length === 0, fresh: true });
  }

  function zoom(row) {
    path = [...path, { lo: +row.lo.toFixed(2), hi: +row.hi.toFixed(2) }];
    showBands();
  }

  function back() {
    path = path.slice(0, -1);
    showBands();
  }

  // a slider step sends only to the lamps it moves across
  let radiusTimer = null;
  function showRadius(r) {
    radius = Math.max(0, Math.round(r * 10) / 10);
    clearTimeout(radiusTimer);
    radiusTimer = setTimeout(() => {
      send({ mode: 'radius', radius, fresh: showing !== 'radius' });
      showing = 'radius';
    }, 150);
  }

  function nudge(by) {
    showRadius(radius + by);
    slider?.setValues(radius);
  }

  function off() {
    showing = '';
    send({ mode: 'off' });
  }

  const metres = (d) => `${d.toFixed(1)}`;
</script>

<div class="view">
  <div class="title">Distance rings</div>
  <p class="hint">
    Every lamp in its band's colour. Stand at the chirp spot: lamps at the same distance sit on circles
    around you, so one in the wrong colour among its neighbours has a wrong distance. Click a band to split
    it. Each lamp stays lit 5 minutes, then goes dark by itself.
  </p>

  <div class="form-row">
    <div class="form-group">
      <label for="view-bands">Bands</label>
      <input id="view-bands" type="number" min="1" max="24" bind:value={bands} />
    </div>
    <div class="form-group">
      <label for="view-palette">Colours</label>
      <select id="view-palette" bind:value={palette}>
        <option value="rainbow">rainbow, in order</option>
        <option value="alternate">red, green, blue, yellow</option>
      </select>
    </div>
    <div class="form-group">
      <label for="view-bri">Brightness</label>
      <input id="view-bri" type="number" min="1" max="255" bind:value={brightness} />
    </div>
    <button class="btn btn-primary btn-sm" on:click={showBands} disabled={running || !distances.length}>Show rings</button>
  </div>

  <div class="crumbs">
    <span>{path.length ? 'Inside' : 'All'} {metres(range.lo)}–{metres(range.hi)} m</span>
    {#if path.length}
      <button class="link" on:click={back}>back out</button>
    {/if}
  </div>
  <ul class="legend">
    {#each legend as row (row.k)}
      <li>
        <button class="band" on:click={() => zoom(row)} disabled={running || row.count < 2}
                title="Split this band into {bands}">
          <span class="chip" style="background:{swatch(row.hue)}"></span>
          <span class="range">{metres(row.lo)}–{metres(row.hi)} m</span>
          <span class="count">{row.count} lamp{row.count === 1 ? '' : 's'}</span>
        </button>
      </li>
    {/each}
  </ul>
  {#if !path.length && unmeasured > 0}
    <p class="hint">{unmeasured} lamp{unmeasured === 1 ? '' : 's'} without a distance: dim white.</p>
  {/if}

  <div class="title radius-title">Radius</div>
  <p class="hint">
    Lamps within the radius light white, the rest stay dark. Stop at a distance and walk its edge with a
    tape measure from the chirp spot.
  </p>
  <div class="radius-row">
    <button class="btn btn-ghost btn-sm" on:click={() => nudge(-0.1)} disabled={running}>−0.1</button>
    <div class="slider">
      {#key maxD}
        <NoUiSlider bind:this={slider} min={0} max={Math.max(1, Math.ceil(maxD))} start={radius} step={0.1}
                    connect={true} tooltips={false} disabled={running}
                    on:slide={(e) => showRadius(e.detail)} on:change={(e) => showRadius(e.detail)} />
      {/key}
    </div>
    <button class="btn btn-ghost btn-sm" on:click={() => nudge(0.1)} disabled={running}>+0.1</button>
  </div>
  <div class="radius-val">{radius.toFixed(1)} m · {inside} lamp{inside === 1 ? '' : 's'} within</div>

  <div class="foot">
    <button class="btn btn-ghost btn-sm" on:click={off} disabled={running}>Lamps off</button>
    <span class="hint">
      A distance off by the same amount for every lamp looks right here: check a few with a tape measure.
    </span>
  </div>
  {#if error}
    <div class="status-msg error">{error}</div>
  {/if}
</div>

<style>
  .view {
    margin-top: 1.1rem;
    padding-top: 0.9rem;
    border-top: 1px solid var(--color-border);
  }

  .title {
    font-size: 0.9rem;
    margin-bottom: 0.3rem;
  }

  .radius-title {
    margin-top: 1.1rem;
  }

  .hint {
    font-size: 0.8rem;
    color: var(--color-text-muted);
    margin: 0 0 0.6rem;
    line-height: 1.45;
  }

  /* a row that wraps, also on a phone, where the global .form-row stacks */
  .form-row {
    flex-direction: row;
    margin-bottom: 0.6rem;
  }

  .form-group {
    margin-bottom: 0;
  }

  .form-group input {
    width: 5.5rem;
  }

  .form-group select {
    width: auto;
  }

  .crumbs {
    display: flex;
    gap: 0.6rem;
    align-items: baseline;
    font-size: 0.85rem;
    margin-bottom: 0.35rem;
  }

  .legend {
    list-style: none;
    margin: 0 0 0.5rem;
    padding: 0;
    display: grid;
    grid-template-columns: repeat(auto-fill, minmax(11rem, 1fr));
    gap: 0.35rem;
  }

  .band {
    width: 100%;
    display: flex;
    align-items: center;
    gap: 0.5rem;
    padding: 0.35rem 0.5rem;
    border: 1px solid var(--color-border);
    border-radius: 6px;
    background: none;
    color: inherit;
    font-size: 0.8rem;
    font-variant-numeric: tabular-nums;
    cursor: pointer;
    text-align: left;
  }

  .band:disabled {
    cursor: default;
    opacity: 0.6;
  }

  .chip {
    width: 0.9rem;
    height: 0.9rem;
    border-radius: 50%;
    flex: none;
  }

  .count {
    margin-left: auto;
    color: var(--color-text-muted);
  }

  .radius-row {
    display: flex;
    align-items: center;
    gap: 0.6rem;
  }

  .slider {
    flex: 1;
    padding: 0 0.4rem;
  }

  .radius-val {
    font-size: 0.85rem;
    font-variant-numeric: tabular-nums;
    margin: 0.5rem 0 0.8rem;
  }

  .foot {
    display: flex;
    align-items: center;
    gap: 0.75rem;
    flex-wrap: wrap;
  }

  .foot .hint {
    margin: 0;
  }

  .link {
    background: none;
    border: none;
    padding: 0;
    color: var(--color-accent);
    font-size: inherit;
    cursor: pointer;
    text-decoration: underline;
  }
</style>
