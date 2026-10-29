<script>
  import { distanceWave } from '$lib/api.js';

  // a burst is running: the master would turn the wave down
  export let running = false;
  // a card of its own, on the animations page; otherwise a section of the calibration card
  export let card = false;

  let speed = 1;
  let duration = 200;
  let sending = false;
  let msg = '';
  let error = '';

  async function send() {
    error = '';
    msg = '';
    sending = true;
    try {
      const r = await distanceWave(speed, duration);
      msg = r.boards
        ? `${r.boards} lamps, the wave takes ${Math.ceil(r.seconds)} s`
        : 'No lamp has a distance yet';
    } catch (e) {
      error = e.message;
    } finally {
      sending = false;
    }
  }
</script>

<div class:card class:wave={!card}>
  <div class={card ? 'card-title' : 'title'}>Distance wave</div>
  <p class="hint">
    Every lamp flashes once as a ring moving out from the chirp spot passes it, so one that flashes
    out of turn has a wrong distance. Stops whatever is playing; lamps without a distance stay dark.
  </p>
  <div class="form-row">
    <div class="form-group">
      <label for="wave-speed">Speed (m/s)</label>
      <input id="wave-speed" type="number" min="0.1" max="20" step="0.1" bind:value={speed} />
    </div>
    <div class="form-group">
      <label for="wave-flash">Flash (ms)</label>
      <input id="wave-flash" type="number" min="20" max="2000" step="50" bind:value={duration} />
    </div>
    <button class="btn btn-primary btn-sm" on:click={send} disabled={running || sending}>Send wave</button>
  </div>
  {#if error}
    <div class="status-msg error">{error}</div>
  {/if}
  {#if msg}
    <div class="status-msg info">{msg}</div>
  {/if}
</div>

<style>
  .wave {
    margin-top: 1.1rem;
    padding-top: 0.9rem;
    border-top: 1px solid var(--color-border);
  }

  .card {
    margin-bottom: 1.25rem;
  }

  .title {
    font-size: 0.9rem;
    margin-bottom: 0.3rem;
  }

  .hint {
    font-size: 0.8rem;
    color: var(--color-text-muted);
    margin: 0 0 0.6rem;
    line-height: 1.45;
  }

  /* two short numbers and a button: a row that wraps, also on a phone, where
     the global .form-row stacks and right-aligns everything */
  .form-row {
    flex-direction: row;
    margin-bottom: 0.5rem;
  }

  .form-group {
    margin-bottom: 0;
  }

  .form-group input {
    width: 6.5rem;
  }
</style>
