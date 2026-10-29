<script>
  import { onMount, onDestroy } from 'svelte';
  import { devices, distanceStatus } from '$lib/stores.js';
  import { getAddressList, getDistanceResults, recalibrateDistances, acceptDistance, commandBlink } from '$lib/api.js';

  // a burst is running: the master would turn another one down
  export let running = false;

  // Fewer of the ten chirps agreeing than this is a distance worth a look. In the
  // first field run 95 of 103 boards had 7 or more, the rest 6 or fewer.
  const MIN_KEPT = 7;
  const CHIRPS = 10;

  let results = {};       // boardId -> {distance, kept, chirps, at, accepted}
  let skip = new Set();   // doubtful boards unticked, not to be measured again
  let extra = new Set();  // fine-looking boards ticked to be measured again anyway
  let sortBy = 'lamp';
  let blinking = null;
  let msg = '';
  let error = '';

  async function load() {
    try {
      const r = await getDistanceResults();
      results = Object.fromEntries(Object.entries(r.boards ?? {}).map(([k, v]) => [Number(k), v]));
    } catch (e) {
      error = `Results not loaded: ${e.message}`;
    }
  }

  onMount(async () => {
    load();
    if ($devices.size > 0) return;
    // opened straight on this page: the list otherwise comes with the main page
    try {
      const data = await getAddressList();
      devices.update(map => {
        const next = new Map(map);
        (data.addresses ?? []).forEach(d => next.set(d.id, d));
        return next;
      });
    } catch {
      // the boards with a result are listed anyway
    }
  });

  // a batch's results are in by the time the next one starts syncing, all of them by the done
  const unsub = distanceStatus.subscribe(ev => {
    if (!ev || ev.status === 'running' && ev.chirp) return;
    load();
  });
  onDestroy(unsub);

  function issueOf(r) {
    if (!r) return 'no result';
    if (r.manual) return '';   // typed in on the dashboard
    if (r.chirps === 0) return 'heard no chirp';
    if (r.kept < MIN_KEPT) return `only ${r.kept} of ${CHIRPS} chirps agreed`;
    return '';
  }

  $: ids = [...new Set([...$devices.keys(), ...Object.keys(results)].map(Number))]
    .filter(n => !isNaN(n));
  $: rows = ids.map(id => {
    const r = results[id];
    const issue = issueOf(r);
    // one that heard nothing kept the distance it had
    const heard = r && (r.chirps > 0 || r.manual);
    const distance = heard ? r.distance : $devices.get(id)?.distance;
    return { id, r, issue, accepted: !!r?.accepted, distance, old: !heard && distance > 0 };
  });
  $: problems = rows.filter(row => row.issue && !row.accepted);
  $: shown = [...rows].sort(sortBy === 'distance'
    ? (a, b) => (a.distance || Infinity) - (b.distance || Infinity) || a.id - b.id
    : (a, b) => a.id - b.id);
  $: chosen = rows
    .filter(row => (row.issue && !row.accepted) ? !skip.has(row.id) : extra.has(row.id))
    .map(row => row.id);

  function picked(row, skip, extra) {
    return (row.issue && !row.accepted) ? !skip.has(row.id) : extra.has(row.id);
  }

  function toggle(row) {
    const set = (row.issue && !row.accepted) ? skip : extra;
    set.has(row.id) ? set.delete(row.id) : set.add(row.id);
    skip = skip;
    extra = extra;
  }

  async function blink(id) {
    error = '';
    try {
      const r = await commandBlink(id);
      if (r.detail) throw new Error(r.detail);
      blinking = id;
      setTimeout(() => { if (blinking === id) blinking = null; }, 2000);
    } catch (e) {
      error = `Blink failed: ${e.message}`;
    }
  }

  async function accept(id, accepted) {
    error = '';
    try {
      const r = await acceptDistance(id, accepted);
      if (r.detail) throw new Error(r.detail);
      await load();
    } catch (e) {
      error = `Not saved: ${e.message}`;
    }
  }

  async function measureAgain() {
    error = '';
    msg = '';
    try {
      const r = await recalibrateDistances(chosen);
      msg = r.msg;
      extra = new Set();
    } catch (e) {
      error = e.message;
    }
  }

  const metres = (d) => (d > 0 ? `${d.toFixed(2)} m` : '—');
</script>

{#if Object.keys(results).length}
  <div class="results">
    {#if error}
      <div class="status-msg error">{error}</div>
    {/if}
    {#if msg}
      <div class="status-msg info">{msg}</div>
    {/if}

    <div class="head">
      <span>
        {#if problems.length}
          <strong>{problems.length}</strong> lamp{problems.length === 1 ? '' : 's'} need a look
        {:else}
          Every lamp has a distance
        {/if}
      </span>
      <button class="btn btn-primary btn-sm" on:click={measureAgain} disabled={running || !chosen.length}>
        Measure {chosen.length || ''} again
      </button>
    </div>
    <p class="hint">
      Measuring again needs the chirp device where it stood for the calibration; every other lamp
      keeps its distance. Blink a lamp to find it and check its distance by hand.
    </p>

    {#if problems.length}
      <ul class="problems">
        {#each problems as row (row.id)}
          <li>
            <label class="pick">
              <input type="checkbox" checked={picked(row, skip, extra)} on:change={() => toggle(row)}
                     aria-label="Measure lamp {row.id} again" />
              <strong>#{row.id}</strong>
            </label>
            <span class="what">
              {metres(row.distance)}{row.old ? ' (old)' : ''}
              · {row.r ? `${row.r.kept}/${row.r.chirps}` : '—'}
              · <span class="bad">{row.issue}</span>
            </span>
            <span class="actions">
              <button class="btn btn-ghost btn-sm" class:lit={blinking === row.id} on:click={() => blink(row.id)}>Blink</button>
              <button class="btn btn-ghost btn-sm" on:click={() => accept(row.id, true)}>Distance is OK</button>
            </span>
          </li>
        {/each}
      </ul>
    {/if}

    <div class="head all">
      <span>All lamps ({rows.length})</span>
      <select bind:value={sortBy} aria-label="Sort">
        <option value="lamp">by lamp</option>
        <option value="distance">by distance</option>
      </select>
    </div>
    <div class="table-wrap">
      <table class="grid">
        <thead>
          <tr><th></th><th>Lamp</th><th>Distance</th><th>Chirps</th><th></th><th>Status</th></tr>
        </thead>
        <tbody>
          {#each shown as row (row.id)}
            <tr>
              <td><input type="checkbox" checked={picked(row, skip, extra)} on:change={() => toggle(row)}
                         aria-label="Measure lamp {row.id} again" /></td>
              <td>#{row.id}</td>
              <td>{metres(row.distance)}{row.old ? ' (old)' : ''}</td>
              <td>{row.r?.manual ? 'by hand' : row.r ? `${row.r.kept}/${row.r.chirps}` : '—'}</td>
              <td><button class="btn btn-ghost btn-sm" class:lit={blinking === row.id} on:click={() => blink(row.id)}>Blink</button></td>
              {#if row.r?.manual}
                <td class="muted">set by hand</td>
              {:else if !row.issue}
                <td class="ok">ok</td>
              {:else if row.accepted}
                <td class="muted">
                  let stand: {row.issue}
                  <button class="link" on:click={() => accept(row.id, false)}>undo</button>
                </td>
              {:else}
                <td class="bad">{row.issue}</td>
              {/if}
            </tr>
          {/each}
        </tbody>
      </table>
    </div>
    <p class="hint legend">Chirps: how many of the ten agreed / how many the lamp heard.</p>
  </div>
{/if}

<style>
  .results {
    margin-top: 1.1rem;
  }

  .head {
    display: flex;
    align-items: center;
    gap: 0.6rem;
    margin-bottom: 0.4rem;
    font-size: 0.9rem;
  }

  .head span {
    margin-right: auto;
  }

  .head.all {
    margin-top: 1.1rem;
    color: var(--color-text-muted);
  }

  .head select {
    width: auto;
  }

  /* a short list, so rows that wrap rather than a table that scrolls sideways:
     on a phone the buttons drop under the lamp instead of off the screen */
  .problems {
    list-style: none;
    margin: 0;
    padding: 0;
    border: 1px solid var(--color-border);
    border-radius: 6px;
    font-size: 0.85rem;
  }

  .problems li {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: 0.35rem 0.75rem;
    padding: 0.45rem 0.6rem;
    border-bottom: 1px solid var(--color-border);
  }

  .problems li:last-child {
    border-bottom: none;
  }

  .pick {
    display: flex;
    align-items: center;
    gap: 0.4rem;
  }

  .what {
    font-variant-numeric: tabular-nums;
  }

  .actions {
    margin-left: auto;
    display: flex;
    gap: 0.4rem;
  }

  .hint {
    font-size: 0.8rem;
    color: var(--color-text-muted);
    margin: 0 0 0.6rem;
    line-height: 1.45;
  }

  .legend {
    margin-top: 0.4rem;
  }

  .table-wrap {
    overflow-x: auto;
    max-height: 420px;
    overflow-y: auto;
    border: 1px solid var(--color-border);
    border-radius: 6px;
  }

  .grid {
    width: 100%;
    border-collapse: collapse;
    font-size: 0.8rem;
    font-variant-numeric: tabular-nums;
  }

  .grid th,
  .grid td {
    padding: 0.25rem 0.5rem;
    text-align: left;
    border-bottom: 1px solid var(--color-border);
    white-space: nowrap;
  }

  .grid th {
    position: sticky;
    top: 0;
    z-index: 1;
    background: var(--color-surface);
    color: var(--color-text-muted);
    font-weight: 600;
  }

  .ok    { color: var(--color-ok); }
  .bad   { color: var(--color-low); }
  .muted { color: var(--color-text-muted); }

  .lit {
    border-color: var(--color-mid);
    color: var(--color-mid);
  }

  .link {
    background: none;
    border: none;
    padding: 0 0 0 0.3rem;
    color: var(--color-accent);
    font-size: inherit;
    cursor: pointer;
    text-decoration: underline;
  }
</style>
