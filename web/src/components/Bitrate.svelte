<script lang="ts">
  // Bitrate over time (uPlot): the total, or the busiest PIDs. uPlot draws on a canvas
  // and is updated in place (setData), outside Svelte's rendering.
  import uPlot from 'uplot';
  import 'uplot/dist/uPlot.min.css';
  import { onDestroy } from 'svelte';
  import { store } from '../lib/state.svelte.ts';
  import { formatBitrate, formatTime, pidText } from '../lib/format.ts';
  import type { Snapshot } from '../lib/types.ts';

  let { snapshot: s }: { snapshot: Snapshot } = $props();

  let perPid = $state(false);
  let el: HTMLDivElement;
  let plot: uPlot | null = null;
  let shownPids: number[] = [];

  const palette = ['#4b8bf5', '#4cc38a', '#f0b429', '#ff6161', '#b07cf5', '#36c5d6', '#f58b4b', '#9aa3ad'];
  const kTopPids = 8;

  function css(name: string) {
    return getComputedStyle(document.documentElement).getPropertyValue(name).trim();
  }

  function label(pid: number) {
    const d = s.pids.find((p) => p.pid === pid)?.description ?? '';
    return `${pidText(pid)} ${d}`.trim();
  }

  function build() {
    plot?.destroy();
    plot = null;
    if (!el) return;
    const h = store.bitrates;
    shownPids = perPid ? h.topPids(kTopPids) : [];
    const axis = { stroke: css('--dim'), grid: { stroke: css('--border'), width: 1 }, ticks: { stroke: css('--border') } };
    const series: uPlot.Series[] = [
      { label: 'Stream time', value: (_u, v) => (v == null ? '' : formatTime(v)) },
      perPid
        ? { show: false, label: 'Total' }
        : { label: 'Total', stroke: palette[0], width: 1.5, fill: palette[0] + '22', value: (_u, v) => (v == null ? '' : formatBitrate(v)) },
      ...shownPids.map((pid, i) => ({
        label: label(pid),
        stroke: palette[i % palette.length],
        width: 1.5,
        spanGaps: false,
        value: (_u: uPlot, v: number | null) => (v == null ? '' : formatBitrate(v)),
      })),
    ];
    plot = new uPlot(
      {
        width: el.clientWidth,
        height: Math.max(160, el.clientHeight - 40),
        scales: { x: { time: false } },
        series,
        axes: [
          { ...axis, values: (_u, ticks) => ticks.map((t) => formatTime(t).slice(0, 8)) },
          { ...axis, size: 80, values: (_u, ticks) => ticks.map((t) => formatBitrate(t)) },
        ],
        legend: { live: true },
        cursor: { drag: { x: true, y: false } },
      },
      data(),
      el,
    );
  }

  function data(): uPlot.AlignedData {
    const h = store.bitrates;
    return [h.times, h.total, ...shownPids.map((pid) => h.pids.get(pid) ?? [])] as uPlot.AlignedData;
  }

  // Rebuild when the mode changes or the history is replaced (another probe, a new
  // run); otherwise just new data.
  let builtFor = '';
  $effect(() => {
    void store.bitrateVersion; // new samples
    const key = `${store.selectedId}|${perPid}`;
    if (!plot || key !== builtFor || (perPid && shownPids.length < Math.min(kTopPids, store.bitrates.pids.size))) {
      builtFor = key;
      build();
    } else {
      plot.setData(data());
    }
  });

  // Follow the panel's size.
  $effect(() => {
    if (!el) return;
    const ro = new ResizeObserver(() => plot?.setSize({ width: el.clientWidth, height: Math.max(160, el.clientHeight - 40) }));
    ro.observe(el);
    return () => ro.disconnect();
  });

  onDestroy(() => plot?.destroy());
</script>

<div class="bitrate">
  <div class="bar">
    <label><input type="checkbox" bind:checked={perPid} /> per PID (the {kTopPids} busiest)</label>
    <span class="dim small">
      {store.bitrates.times.length} samples, one per second of stream time{store.bitrates.times.length >= 3600 ? ' (the last hour)' : ''}.
      Drag to zoom, double-click to reset.
    </span>
  </div>
  <div class="chart" bind:this={el}></div>
</div>

<style>
  .bitrate {
    display: flex;
    flex-direction: column;
    gap: 6px;
    min-height: 0;
    flex: 1;
  }

  .bar {
    display: flex;
    align-items: center;
    gap: 12px;
    flex-wrap: wrap;
  }

  .chart {
    flex: 1;
    min-height: 200px;
    overflow: hidden;
  }

  .small {
    font-size: 12px;
  }

  .chart :global(.u-legend) {
    color: var(--fg);
    font-size: 12px;
  }
</style>
