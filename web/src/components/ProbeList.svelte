<script lang="ts">
  import { store } from '../lib/state.svelte.ts';
  import { formatBitrate } from '../lib/format.ts';
  import type { ProbeSummary } from '../lib/types.ts';
  import AddProbe from './AddProbe.svelte';

  let error = $state(''); // from Start/Stop/Remove

  // Settings for the next start, by probe id (default: as configured): real time
  // (files only) and capture.
  let restartRealtime = $state<Record<string, boolean>>({});
  let restartCapture = $state<Record<string, boolean>>({});
  let restartContent = $state<Record<string, boolean>>({});

  // Remove asks again in the page (click twice within 3 s): the browser's confirm()
  // can be switched off for a page ("don't show more dialogs"), and then answers
  // Cancel silently, so the button seemed dead.
  let removeArmed = $state<string | null>(null);
  let disarm: ReturnType<typeof setTimeout> | undefined;
  function removeClicked(p: ProbeSummary) {
    clearTimeout(disarm);
    if (removeArmed === p.id) {
      removeArmed = null;
      void act(() => store.removeProbe(p.id));
      return;
    }
    removeArmed = p.id;
    disarm = setTimeout(() => (removeArmed = null), 3000);
  }
  const isFile = (p: ProbeSummary) => !/^(udp|rtp|srt):\/\//i.test(p.config.source);

  function startedText(p: ProbeSummary): string {
    if (!p.startedAt) return '';
    const t = new Date(p.startedAt);
    const today = t.toDateString() === new Date().toDateString();
    return `run ${p.run}, started ${today ? t.toLocaleTimeString() : t.toLocaleString()}`;
  }

  // Red: a Priority 1 alarm is active; amber: a lower one; green: none; grey: not running.
  function status(p: ProbeSummary): string {
    if (p.state === 'Failed') return 'red';
    if (p.worstActivePriority === 1) return 'red';
    if (p.worstActivePriority > 1) return 'amber';
    if (p.state !== 'Running' && p.state !== 'Finished') return 'grey';
    return 'green';
  }

  async function act(fn: () => Promise<unknown>) {
    try {
      await fn();
    } catch (err) {
      error = (err as Error).message;
    }
  }
</script>

<div class="list">
  <h2>Probes ({store.probes.length})</h2>
  {#each store.probes as p (p.id)}
    <div
      class="probe"
      class:selected={p.id === store.selectedId}
      role="button"
      tabindex="0"
      onclick={() => store.select(p.id)}
      onkeydown={(e) => (e.key === 'Enter' || e.key === ' ') && store.select(p.id)}
    >
      <div class="line">
        <span class="dot {status(p)}"></span>
        <span class="name">{p.config.name}</span>
        <span class="rate mono dim">{p.state === 'Running' ? formatBitrate(p.bitrate) : p.state}</span>
      </div>
      <div class="source dim" title={p.config.source}>{p.config.source}</div>
      {#if p.startedAt}<div class="dim small">{startedText(p)}{isFile(p) && !p.config.realtime ? ' (as fast as it reads)' : ''}</div>{/if}
      {#if p.startError}
        <div class="red small">{p.startError}</div>
      {:else if p.activeAlarms > 0}
        <div class="small {status(p)}">{p.activeAlarms} active alarm{p.activeAlarms === 1 ? '' : 's'}</div>
      {/if}
      {#if p.id === store.selectedId}
        <div class="actions">
          {#if p.state === 'Running'}
            <button onclick={(e) => { e.stopPropagation(); act(() => store.stopProbe(p.id)); }}>Stop</button>
          {/if}
          <button
            onclick={(e) => {
              e.stopPropagation();
              const capture = restartCapture[p.id] ?? p.config.capture;
              const realtime = restartRealtime[p.id] ?? p.config.realtime;
              const content = restartContent[p.id] ?? p.config.content;
              act(async () => {
                await store.startProbe(p.id, isFile(p) ? { realtime, capture, content } : { capture, content });
                delete restartCapture[p.id]; // now the probe's own settings
                delete restartRealtime[p.id];
                delete restartContent[p.id];
              });
            }}
          >
            {p.state === 'Running' ? 'Restart' : 'Start'}
          </button>
          <button
            class="remove"
            class:armed={removeArmed === p.id}
            title={removeArmed === p.id ? `Click again to remove "${p.config.name}"` : 'Remove this probe'}
            onclick={(e) => {
              e.stopPropagation();
              removeClicked(p);
            }}>{removeArmed === p.id ? 'Remove?' : 'Remove'}</button
          >
        </div>
        <!-- Applied by Start/Restart; they stay with the probe for later runs. -->
        <div class="options small" role="group" aria-label="Settings for the next start">
          <span class="dim">Next start:</span>
          {#if isFile(p)}
            <label title="Read the file at its own pace (to watch its video), or as fast as it reads">
              <input
                type="checkbox"
                checked={restartRealtime[p.id] ?? p.config.realtime}
                onclick={(e) => e.stopPropagation()}
                onchange={(e) => (restartRealtime[p.id] = e.currentTarget.checked)}
              /> real time
            </label>
          {/if}
          <label title="Write TS clips around Priority 1 and 2 alarms (on the server)">
            <input
              type="checkbox"
              checked={restartCapture[p.id] ?? p.config.capture}
              onclick={(e) => e.stopPropagation()}
              onchange={(e) => (restartCapture[p.id] = e.currentTarget.checked)}
            /> capture clips
          </label>
          <label
            title="Content checks: black and frozen pictures, silence, loudness, captions that stop. Decodes every video and audio stream; real-time inputs only"
          >
            <input
              type="checkbox"
              checked={restartContent[p.id] ?? p.config.content}
              onclick={(e) => e.stopPropagation()}
              onchange={(e) => (restartContent[p.id] = e.currentTarget.checked)}
            /> check content
          </label>
          {#if (restartCapture[p.id] ?? p.config.capture) !== p.config.capture || (restartContent[p.id] ?? p.config.content) !== p.config.content || (isFile(p) && (restartRealtime[p.id] ?? p.config.realtime) !== p.config.realtime)}
            <span class="amber">changed: press {p.state === 'Running' ? 'Restart' : 'Start'}</span>
          {/if}
        </div>
      {/if}
    </div>
  {/each}

  {#if error}<div class="red small error">{error}</div>{/if}
  <AddProbe />
</div>

<style>
  .error {
    padding: 4px 12px;
  }

  .list {
    display: flex;
    flex-direction: column;
  }

  h2 {
    margin: 0;
    padding: 8px 12px;
    font-size: 13px;
    font-weight: 600;
    color: var(--dim);
  }

  .probe {
    padding: 6px 12px;
    border-left: 3px solid transparent;
    cursor: pointer;
  }

  .probe:hover {
    background: var(--row-alt);
  }

  .probe.selected {
    background: var(--panel-head);
    border-left-color: var(--accent);
  }

  .line {
    display: flex;
    align-items: baseline;
    gap: 8px;
  }

  .name {
    font-weight: 600;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }

  .rate {
    margin-left: auto;
    font-size: 12px;
    white-space: nowrap;
  }

  .source {
    font-size: 12px;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }

  .small {
    font-size: 12px;
  }

  .actions {
    display: flex;
    align-items: center;
    gap: 6px;
    margin-top: 6px;
  }

  .remove {
    margin-left: auto;
  }

  .remove.armed {
    background: var(--red);
    border-color: var(--red);
    color: #fff;
  }

  .options {
    display: flex;
    align-items: center;
    flex-wrap: wrap;
    gap: 4px 10px;
    margin-top: 6px;
  }

</style>
