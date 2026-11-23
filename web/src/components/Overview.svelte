<script lang="ts">
  import type { Snapshot } from '../lib/types.ts';
  import { store } from '../lib/state.svelte.ts';
  import { formatBitrate, formatCount, formatTime, pidText } from '../lib/format.ts';

  let { snapshot: s }: { snapshot: Snapshot } = $props();

  const average = $derived(s.elapsed > 0 ? (s.totalPackets * 188 * 8) / s.elapsed : 0);
  const running = $derived(s.state === 'Running');
  const progress = $derived(s.sourceSize > 0 ? Math.min(1, s.bytesRead / s.sourceSize) : null);
</script>

<section class="panel">
  <h2>Overview</h2>
  <div class="panel-body">
    <table class="kv">
      <tbody>
        <tr><td>State</td><td class={s.state === 'Failed' ? 'red' : ''}>
          {s.state}{' '}<span class="dim">(run {s.run})</span>{#if progress !== null && running}{' '}<span class="dim">({(progress * 100).toFixed(0)}% read)</span>{/if}
        </td></tr>
        {#if s.state === 'Failed' && store.selected?.startError}
          <tr><td>Error</td><td class="red wrap">{store.selected.startError}</td></tr>
        {/if}
        <tr><td>Source</td><td class="wrap">{s.source || store.selected?.config.source}</td></tr>
        <tr><td>Sync</td><td class={s.inSync ? 'green' : 'red'}>
          {s.inSync ? `in sync, ${s.packetSize}-byte packets` : 'no sync'}
        </td></tr>
        {#if s.tsid !== null}<tr><td>TS id</td><td class="mono">{s.tsid}</td></tr>{/if}
        <tr><td>Bitrate</td><td class="mono">{running ? formatBitrate(s.bitrate) : '—'}</td></tr>
        <tr><td>Average</td><td class="mono">{formatBitrate(average)}</td></tr>
        <tr><td>Duration</td><td class="mono">{formatTime(s.elapsed)}</td></tr>
        <tr><td>Packets</td><td class="mono">{formatCount(s.totalPackets)}</td></tr>
        <tr><td>Time base</td><td class={s.timeBase ? '' : 'amber'}>{s.timeBase || 'none'}</td></tr>
        <tr><td>SI standard</td><td>{s.siStandard}{#if s.siEvidence}{' '}<span class="dim">({s.siEvidence})</span>{/if}</td></tr>
        {#if s.dvbNetwork}<tr><td>Network</td><td>"{s.dvbNetwork.name}" <span class="dim">(id {s.dvbNetwork.networkId})</span></td></tr>{/if}
        {#if s.network}
          <tr><td>Sender</td><td class="mono">{s.network.sender || 'waiting for data…'}</td></tr>
          <tr><td>Datagrams</td><td class="mono">
            {formatCount(s.network.datagrams)} <span class="dim">({s.network.encapsulation}, {s.network.tsPacketsPerDatagram} TS each)</span>
          </td></tr>
          <tr><td>Max gap</td><td class="mono">
            {(s.network.maxGapRecent * 1000).toFixed(1)} ms <span class="dim">(last 1 s; {(s.network.maxGap * 1000).toFixed(1)} ms overall)</span>
          </td></tr>
          {#if s.network.rtp}
            <tr><td>RTP lost</td><td class="mono {s.network.rtp.lost ? 'red' : ''}">{formatCount(s.network.rtp.lost)}</td></tr>
          {/if}
        {/if}
        {#if s.srt}
          <tr><td>SRT</td><td>{s.srt.mode}, {s.srt.state}{#if s.srt.peer}{' '}<span class="dim">({s.srt.peer})</span>{/if}</td></tr>
          <tr><td>SRT loss</td><td class="mono">
            lost {formatCount(s.srt.packetsLost)}, retransmitted {formatCount(s.srt.packetsRetransmitted)},
            <span class={s.srt.packetsDropped ? 'red' : ''}>dropped {formatCount(s.srt.packetsDropped)}</span>
          </td></tr>
          <tr><td>RTT / latency</td><td class="mono">{s.srt.rttMs.toFixed(1)} ms / {s.srt.latencyMs} ms</td></tr>
          {#if s.srt.lastError}<tr><td>Last error</td><td class="amber">{s.srt.lastError}</td></tr>{/if}
        {/if}
      </tbody>
    </table>

    <h3>Programs ({s.programs.length})</h3>
    {#each s.programs as p (p.number)}
      <div class="program">
        <div>
          <strong>Program {p.number}</strong>
          {#if p.service}
            "{p.service.name}"{#if p.service.provider}{' '}<span class="dim">({p.service.provider})</span>{/if}
            {#if p.service.typeName}<span class="dim">{p.service.typeName}</span>{/if}
          {/if}
        </div>
        {#if p.pmt}
          <div class="dim small mono">PMT {pidText(p.pmtPid)} v{p.pmt.version} &nbsp; PCR {pidText(p.pmt.pcrPid)}</div>
          <table>
            <tbody>
              {#each p.pmt.streams as es (es.pid)}
                <tr>
                  <td class="mono">{pidText(es.pid)}</td>
                  <td class="mono dim">0x{es.streamType.toString(16).toUpperCase().padStart(2, '0')}</td>
                  <td>{es.description}</td>
                </tr>
              {/each}
            </tbody>
          </table>
        {:else}
          <div class="dim small">PMT {pidText(p.pmtPid)} not received yet</div>
        {/if}
      </div>
    {/each}
  </div>
</section>

<style>
  .kv td:first-child {
    color: var(--dim);
    width: 1%;
  }

  .wrap {
    white-space: normal;
    word-break: break-all;
  }

  h3 {
    margin: 12px 0 4px;
    font-size: 13px;
    font-weight: 600;
    color: var(--dim);
  }

  .program {
    margin: 6px 0 10px;
  }

  .small {
    font-size: 12px;
  }
</style>
