<script lang="ts">
  import { store } from '../lib/state.svelte.ts';
  import { formatCount, formatTime, pidText } from '../lib/format.ts';
  import type { Snapshot } from '../lib/types.ts';
  import VirtualTable from './VirtualTable.svelte';

  let { snapshot: s }: { snapshot: Snapshot } = $props();

  let tab = $state<'errors' | 'history'>('errors');
  let filter = $state(''); // indicator id, or '' for all

  // Newest first.
  const errorRows = $derived.by(() => {
    const rows = filter ? store.errorRows.filter((r) => r.indicator === filter) : store.errorRows;
    return rows.slice().reverse();
  });
  const historyRows = $derived.by(() => {
    const rows = filter ? store.alarmHistory.filter((a) => a.indicator === filter) : store.alarmHistory;
    return rows.slice().reverse();
  });
  const withErrors = $derived(store.indicators.filter((_, i) => (s.indicators[i]?.count ?? 0) > 0));
</script>

<div class="alarms">
  <div class="active">
    <span class="dim">Active ({s.activeAlarms.length})</span>
    {#each s.activeAlarms as a (a.indicator + '|' + a.pid)}
      <div class="red mono line" title={a.detail}>
        {a.indicator} {store.indicatorName(a.indicator)} {pidText(a.pid)}
        <span class="dim">since {formatTime(a.raisedAt)}, {formatCount(a.errors)} errors</span>
        {a.detail}
      </div>
    {/each}
  </div>

  <div class="bar">
    <button class:on={tab === 'errors'} onclick={() => (tab = 'errors')}>All errors ({formatCount(store.errorTotal)})</button>
    <button class:on={tab === 'history'} onclick={() => (tab = 'history')}>
      Alarm history ({formatCount(store.alarmHistory.length)})
    </button>
    <select bind:value={filter}>
      <option value="">All indicators</option>
      {#each withErrors as ind (ind.id)}
        <option value={ind.id}>{ind.id} {ind.name}</option>
      {/each}
    </select>
    <span class="dim small" title="One row per run of errors on an indicator and PID, until that alarm clears; red while it's active.">
      newest first{tab === 'errors' ? `, one row per run (${formatCount(errorRows.length)})` : ''}
    </span>
    {#if store.loading}<span class="dim small">loading history…</span>{/if}
  </div>

  {#if tab === 'errors'}
    <VirtualTable rows={errorRows} key={(r) => r.key}>
      {#snippet head()}
        <tr><th>First</th><th>Last</th><th class="num">Count</th><th>Indicator</th><th>PID</th><th>Detail (latest)</th></tr>
      {/snippet}
      {#snippet row(r, i)}
        <tr class:alt={i % 2 === 1} class:red={r.closedAt === null}>
          <td class="mono">{formatTime(r.first)}</td>
          <td class="mono">{r.count > 1 ? formatTime(r.last) : ''}</td>
          <td class="num">{formatCount(r.count)}</td>
          <td>{r.indicator} {store.indicatorName(r.indicator)}</td>
          <td class="mono">{pidText(r.pid)}</td>
          <td class="fill" title={r.detail}>{r.detail}</td>
        </tr>
      {/snippet}
    </VirtualTable>
  {:else}
    <VirtualTable rows={historyRows} key={(a) => a.seq}>
      {#snippet head()}
        <tr><th>Time</th><th>Event</th><th>Indicator</th><th>PID</th><th>Detail</th></tr>
      {/snippet}
      {#snippet row(a, i)}
        {@const detail =
          a.transition === 'raised'
            ? a.detail
            : `${formatCount(a.errors)} error${a.errors === 1 ? '' : 's'} over ${(a.time - a.raisedAt).toFixed(3)} s`}
        <tr class:alt={i % 2 === 1}>
          <td class="mono">{formatTime(a.time)}</td>
          <td class={a.transition === 'raised' ? 'red' : 'green'}>{a.transition === 'raised' ? 'RAISE' : 'CLEAR'}</td>
          <td>{a.indicator} {store.indicatorName(a.indicator)}</td>
          <td class="mono">{pidText(a.pid)}</td>
          <td class="fill" title={detail}>{detail}</td>
        </tr>
      {/snippet}
    </VirtualTable>
  {/if}
</div>

<style>
  .alarms {
    display: flex;
    flex-direction: column;
    gap: 6px;
    min-height: 0;
    flex: 1;
  }

  .active {
    max-height: 30%;
    overflow: auto;
    flex-shrink: 0;
  }

  .line {
    white-space: nowrap;
    overflow: hidden;
    text-overflow: ellipsis;
  }

  .bar {
    display: flex;
    align-items: center;
    gap: 6px;
    flex-wrap: wrap;
  }

  .bar button.on {
    background: var(--accent);
    border-color: var(--accent);
    color: #fff;
  }

  .small {
    font-size: 12px;
  }
</style>
