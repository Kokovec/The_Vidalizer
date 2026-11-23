<script lang="ts">
  import { store } from '../lib/state.svelte.ts';
  import { formatCount, formatTime } from '../lib/format.ts';
  import type { Snapshot } from '../lib/types.ts';
  import VirtualTable from './VirtualTable.svelte';

  let { snapshot: s }: { snapshot: Snapshot } = $props();

  const rows = $derived(store.clips.slice().reverse()); // newest first
  let copied = $state('');

  async function copy(path: string) {
    try {
      await navigator.clipboard.writeText(path);
      copied = path;
      setTimeout(() => (copied = ''), 1500);
    } catch {
      /* clipboard needs a secure context; the path is selectable anyway */
    }
  }

  // "2.1 ×23, 1.4 ×33": each indicator once, in order of first appearance.
  function alarmSummary(alarms: { indicator: string }[]): string {
    const counts = new Map<string, number>();
    for (const a of alarms) counts.set(a.indicator, (counts.get(a.indicator) ?? 0) + 1);
    return [...counts].map(([id, n]) => (n > 1 ? `${id} ×${n}` : id)).join(', ');
  }

  const mb = (bytes: number) => (bytes / 1e6).toFixed(1) + ' MB';
  const fileName = (path: string) => path.split(/[\\/]/).pop() ?? path;
</script>

<div class="captures">
  <div class="dim small">
    {#if !s.capture.enabled}
      Capture is off for this probe. To record TS clips around Priority 1 and 2 alarms, tick "capture clips" under
      the probe in the list and press Start (or Restart).
    {:else}
      Capturing: {s.capture.clips} clip{s.capture.clips === 1 ? '' : 's'}{s.capture.recording ? ', recording one now' : ''}{s.capture.heldOff
        ? `; ${formatCount(s.capture.heldOff)} repeats of an alarm captured less than 60 s before were skipped`
        : ''}. Clips are written on the server.
    {/if}
  </div>
  {#if rows.length}
    <VirtualTable {rows} key={(c) => c.seq}>
      {#snippet head()}
        <tr><th>Alarm at</th><th>Alarms</th><th>Clip</th><th class="num">Size</th><th>File (on the server)</th><th></th></tr>
      {/snippet}
      {#snippet row(c, i)}
        {@const alarms = alarmSummary(c.alarms)}
        <tr class:alt={i % 2 === 1}>
          <td class="mono">{formatTime(c.trigger)}</td>
          <td title={c.alarms.map((a) => `${a.indicator} ${store.indicatorName(a.indicator)}: ${a.detail}`).join('\n')}>{alarms}</td>
          <td class="mono">
            {formatTime(c.start)} – {formatTime(c.end)}{c.complete ? '' : ' (cut short)'}
          </td>
          <td class="num">{mb(c.bytes)}</td>
          <td class="fill" class:red={!!c.error} title={c.error || c.path}>{c.error || fileName(c.path)}</td>
          <td><button class="copy" onclick={() => copy(c.path)}>{copied === c.path ? 'copied' : 'copy path'}</button></td>
        </tr>
      {/snippet}
    </VirtualTable>
  {/if}
</div>

<style>
  .captures {
    display: flex;
    flex-direction: column;
    gap: 6px;
    min-height: 0;
    flex: 1;
  }

  .small {
    font-size: 12px;
  }

  .copy {
    padding: 0 6px;
    font-size: 12px;
  }
</style>
