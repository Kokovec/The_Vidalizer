<script lang="ts">
  // One audio PID's level meters: a bar per channel showing the peak (green, amber from
  // -18 dBFS, red from -6), a tick at the 2 s peak hold, and silence/clipping flags.
  import type { AudioPidInfo } from '../lib/types.ts';

  let { info, label = '', compact = false }: { info: AudioPidInfo; label?: string; compact?: boolean } = $props();

  const kMinDb = -60;
  const kSilentAfter = 2; // seconds below -60 dBFS before a channel is flagged
  const pos = (db: number) => Math.max(0, Math.min(100, ((db - kMinDb) / -kMinDb) * 100));

  // Channel names in FFmpeg's order for the common layouts.
  const names: Record<string, string[]> = {
    mono: ['M'],
    stereo: ['L', 'R'],
    '2.1': ['L', 'R', 'LFE'],
    '3.0': ['L', 'R', 'C'],
    quad: ['L', 'R', 'Ls', 'Rs'],
    '5.0': ['L', 'R', 'C', 'Ls', 'Rs'],
    '5.0(side)': ['L', 'R', 'C', 'Ls', 'Rs'],
    '5.1': ['L', 'R', 'C', 'LFE', 'Ls', 'Rs'],
    '5.1(side)': ['L', 'R', 'C', 'LFE', 'Ls', 'Rs'],
    '7.1': ['L', 'R', 'C', 'LFE', 'Lb', 'Rb', 'Ls', 'Rs'],
  };
  const channelName = (i: number) => names[info.layout]?.[i] ?? String(i + 1);
  const silent = $derived(info.levels.length > 0 && info.levels.every((l) => l.silentFor >= kSilentAfter));
  const silentFor = $derived(Math.min(...info.levels.map((l) => l.silentFor)));
  const fmt = (db: number) => (db <= -120 ? '−∞' : db.toFixed(1));
  const lufs = (v: number | null | undefined) => (v == null ? '—' : v.toFixed(1));
  const loud = $derived(info.loudness);
</script>

<div class="meter" class:compact>
  <div class="head">
    {#if label}<span class="label" title={label}>{label}</span>{/if}
    <span class="dim">{info.coding}{info.layout ? ` ${info.layout}` : ''}{info.sampleRate ? ` ${info.sampleRate / 1000} kHz` : ''}</span>
    {#if silent}<span class="amber">silent {silentFor.toFixed(0)} s</span>{/if}
    {#if info.clipped}<span class="red" title="Samples at full scale since the meters started">clip {info.clipped}</span>{/if}
    <!-- One error is normal: the decoder joins mid-stream, before the first whole frame. -->
    {#if info.decodeErrors > 1}<span class="amber">{info.decodeErrors} decode errors</span>{/if}
    {#if info.seconds === 0}<span class="dim">waiting for audio…</span>{/if}
    {#if loud && info.seconds > 0}
      <span
        class="loud mono"
        title="Loudness (EBU R128 / ITU-R BS.1770-4), LUFS: momentary (400 ms), short-term (3 s), integrated (gated, since the analysis started). — means silence."
        >{#if !compact}M {lufs(loud.momentary)} · {/if}S {lufs(loud.shortTerm)} · I {lufs(loud.integrated)} LUFS</span
      >
    {/if}
  </div>
  {#each info.levels as l, i (i)}
    <div class="row" title="peak {fmt(l.peak)} dBFS, RMS {fmt(l.rms)}, hold {fmt(l.hold)}{l.silentFor > 0 ? `, silent ${l.silentFor.toFixed(1)} s` : ''}">
      <span class="ch mono" class:amber={l.silentFor >= kSilentAfter}>{channelName(i)}</span>
      <div class="bar">
        <div class="cover" style="left: {pos(l.peak)}%"></div>
        <div class="rms" style="width: {pos(l.rms)}%"></div>
        {#if l.hold > kMinDb}<div class="hold" class:clip={l.hold >= 0} style="left: {pos(l.hold)}%"></div>{/if}
      </div>
      <span class="db mono" class:red={l.peak >= -0.1}>{fmt(l.peak)}</span>
    </div>
  {/each}
  {#if !compact && info.levels.length}
    <div class="scale mono dim">
      {#each [-60, -40, -20, -18, -6, 0] as db (db)}
        {#if db !== -18}<span style="left: {pos(db)}%">{db}</span>{/if}
      {/each}
    </div>
  {/if}
</div>

<style>
  .meter {
    display: flex;
    flex-direction: column;
    gap: 2px;
    font-size: 12px;
  }

  .head {
    display: flex;
    gap: 8px;
    align-items: baseline;
    flex-wrap: wrap;
  }

  .label {
    font-weight: 600;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
    max-width: 100%;
  }

  .row {
    display: grid;
    grid-template-columns: 28px 1fr 40px;
    align-items: center;
    gap: 6px;
  }

  .ch {
    color: var(--dim);
  }

  .db {
    text-align: right;
  }

  .bar {
    position: relative;
    height: 10px;
    border-radius: 2px;
    overflow: hidden;
    /* -60..0 dBFS: green to -18 (70%), amber to -6 (90%), red above */
    background: linear-gradient(to right, var(--green) 0%, var(--green) 69%, var(--amber) 71%, var(--amber) 89%, var(--red) 91%);
  }

  .compact .bar {
    height: 7px;
  }

  /* Hides the bar above the peak. */
  .cover {
    position: absolute;
    top: 0;
    bottom: 0;
    right: 0;
    background: var(--row-alt);
    transition: left 0.15s linear;
  }

  /* RMS: a lighter band along the bottom. */
  .rms {
    position: absolute;
    left: 0;
    bottom: 0;
    height: 3px;
    background: rgba(255, 255, 255, 0.55);
    transition: width 0.15s linear;
  }

  .hold {
    position: absolute;
    top: 0;
    bottom: 0;
    width: 2px;
    margin-left: -1px;
    background: var(--fg);
  }

  .hold.clip {
    background: var(--red);
  }

  .scale {
    position: relative;
    height: 14px;
    margin: 0 46px 0 34px;
    font-size: 10px;
  }

  .scale span {
    position: absolute;
    transform: translateX(-50%);
  }
</style>
