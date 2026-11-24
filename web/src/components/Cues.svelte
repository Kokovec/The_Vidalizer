<script lang="ts">
  // SCTE 35 cue messages (ad breaks, program boundaries), newest first. splice_null
  // heartbeats aren't listed; the count above includes them.
  import { store } from '../lib/state.svelte.ts';
  import { formatCount, formatTime, pidText } from '../lib/format.ts';
  import type { CueEvent, Snapshot } from '../lib/types.ts';
  import VirtualTable from './VirtualTable.svelte';

  let { snapshot: s }: { snapshot: Snapshot } = $props();

  const rows = $derived(store.cues.slice().reverse());
  // PIDs the PMTs mark as SCTE 35 (stream_type 0x86).
  const cuePids = $derived(s.programs.flatMap((p) => (p.pmt?.streams ?? []).filter((es) => es.streamType === 0x86).map((es) => es.pid)));

  function kind(c: CueEvent): { text: string; cls: string } {
    if (c.command === 'malformed') return { text: 'malformed', cls: 'red' };
    if (c.command === 'splice_insert' && c.eventId != null) {
      if (c.cancel) return { text: 'cancel', cls: 'dim' };
      return c.out ? { text: 'OUT', cls: 'amber' } : { text: 'IN', cls: 'green' };
    }
    return { text: c.command.replace('splice_', ''), cls: '' };
  }

  const details = (c: CueEvent) =>
    [
      c.spliceTime != null ? `splice time (PTS) ${c.spliceTime.toFixed(3)} s` : '',
      ...(c.segmentations ?? []).map(
        (g) => `segmentation #${g.eventId}: ${g.type || `type 0x${g.typeId.toString(16)}`}${g.duration != null ? `, ${g.duration.toFixed(1)} s` : ''}${g.upid ? `, UPID ${g.upid}` : ''}`,
      ),
    ]
      .filter(Boolean)
      .join('\n');
</script>

<div class="cues">
  <div class="dim small">
    {#if cuePids.length === 0}
      No SCTE 35 PID (stream_type 0x86) in the PMTs.
    {:else}
      SCTE 35 on {cuePids.map(pidText).join(', ')}: {formatCount(s.cueCount)} message{s.cueCount === 1 ? '' : 's'} received{rows.length < s.cueCount
        ? ` (${formatCount(rows.length)} listed: splice_null heartbeats aren't)`
        : ''}.
    {/if}
  </div>
  {#if rows.length}
    <VirtualTable {rows} key={(c) => c.seq}>
      {#snippet head()}
        <tr><th>Received</th><th>PID</th><th></th><th class="num">Pre-roll</th><th class="num">Duration</th><th>Message</th></tr>
      {/snippet}
      {#snippet row(c, i)}
        {@const k = kind(c)}
        <tr class:alt={i % 2 === 1} title={details(c)}>
          <td class="mono">{formatTime(c.time)}</td>
          <td class="mono">{pidText(c.pid)}</td>
          <td class={k.cls}>{k.text}</td>
          <td class="num">{c.preRoll != null ? `${c.preRoll.toFixed(1)} s` : c.immediate ? 'now' : ''}</td>
          <td class="num">{c.duration != null ? `${c.duration.toFixed(1)} s` : ''}</td>
          <td class="fill">{c.summary}</td>
        </tr>
      {/snippet}
    </VirtualTable>
  {/if}
</div>

<style>
  .cues {
    display: flex;
    flex-direction: column;
    gap: 6px;
    min-height: 0;
    flex: 1;
  }

  .small {
    font-size: 12px;
  }
</style>
