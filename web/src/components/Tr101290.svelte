<script lang="ts">
  import { store } from '../lib/state.svelte.ts';
  import { formatCount, formatTime } from '../lib/format.ts';
  import type { Snapshot } from '../lib/types.ts';

  let { snapshot: s }: { snapshot: Snapshot } = $props();

  const groups = [
    { priority: 1, title: 'Priority 1' },
    { priority: 2, title: 'Priority 2' },
    { priority: 3, title: 'Priority 3 (DVB SI)' },
    { priority: 4, title: 'PES checks (not TR 101 290)' },
    { priority: 5, title: 'Content checks (decoded pictures and sound)' },
  ];

  const active = $derived(new Set(s.activeAlarms.map((a) => a.indicator)));
  const anyPcr = $derived(s.pids.some((p) => p.pcr));
  const pcrMeasured = $derived(s.pids.some((p) => p.pcr?.accuracyNs != null));

  // As the desktop GUI: red = alarm active, amber = errors earlier, green = none,
  // grey = not applicable (Priority 3 on a non-DVB stream, 2.4 without a constant rate).
  function row(index: number) {
    const info = store.indicators[index];
    const stats = s.indicators[index] ?? { count: 0, last: null };
    let color = active.has(info.id) ? 'red' : stats.count ? 'amber' : 'green';
    let note = '';
    if (info.priority === 3 && !s.priority3Active && !stats.count) {
      color = 'grey';
    } else if (info.priority === 5 && !s.content?.active && !stats.count) {
      color = 'grey';
      note = 'not checked';
    } else if (info.id === '2.4' && !stats.count && !pcrMeasured) {
      color = 'grey';
      note = anyPcr ? 'n/a (VBR)' : 'n/a (no PCR)';
    }
    return { info, stats, color, note };
  }
</script>

<section class="panel">
  <h2>TR 101 290</h2>
  <div class="panel-body">
    {#each groups as g (g.priority)}
      <h3>{g.title}</h3>
      {#if g.priority === 3 && !s.priority3Active}
        <p class="dim small">
          {s.priority3 === 'off'
            ? 'Not checked: Priority 3 is off.'
            : `Not checked: the stream ${s.siStandard === 'not yet known' ? 'may not be' : 'is not'} DVB (${s.siStandard}${s.siEvidence ? ', ' + s.siEvidence : ''}).`}
        </p>
      {/if}
      {#if g.priority === 5 && !s.content?.active}
        <p class="dim small">
          Not checked: {s.content?.note || 'off'}.{s.content?.note === "the file isn't read in real time"
            ? ' Tick "real time" and restart to check it.'
            : ''}
        </p>
      {/if}
      <table>
        <thead>
          <tr><th></th><th>Id</th><th>Indicator</th><th class="num">Errors</th><th class="num">Last error</th></tr>
        </thead>
        <tbody>
          {#each store.indicators as ind, i (ind.id)}
            {#if ind.priority === g.priority}
              {@const r = row(i)}
              <tr>
                <td><span class="dot {r.color}"></span></td>
                <td class="mono">{r.info.id}</td>
                <td>{r.info.name}</td>
                <td class="num {r.color === 'red' ? 'red' : r.color === 'amber' ? 'amber' : r.color === 'grey' ? 'dim' : ''}">
                  {r.note || formatCount(r.stats.count)}
                </td>
                <td class="num">{formatTime(r.stats.last)}</td>
              </tr>
            {/if}
          {/each}
        </tbody>
      </table>
    {/each}
    <p class="legend dim small">
      <span class="dot red"></span> alarm active &nbsp; <span class="dot amber"></span> errors earlier &nbsp;
      <span class="dot green"></span> no errors &nbsp; <span class="dot grey"></span> not applicable
    </p>
  </div>
</section>

<style>
  h3 {
    margin: 10px 0 2px;
    font-size: 13px;
    font-weight: 600;
    color: var(--dim);
  }

  h3:first-child {
    margin-top: 0;
  }

  td:first-child {
    width: 1%;
  }

  td:nth-child(2) {
    width: 1%;
  }

  p {
    margin: 2px 0 4px;
  }

  .small {
    font-size: 12px;
  }

  .legend {
    margin-top: 10px;
  }
</style>
