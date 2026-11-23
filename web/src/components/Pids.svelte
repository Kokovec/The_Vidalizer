<script lang="ts">
  import { formatBitrate, formatCount, pidText } from '../lib/format.ts';
  import type { PidInfo, Snapshot } from '../lib/types.ts';
  import VirtualTable from './VirtualTable.svelte';

  let { snapshot: s }: { snapshot: Snapshot } = $props();

  type Column = 'pid' | 'description' | 'bitrate' | 'average' | 'share' | 'packets' | 'cc' | 'tei' | 'scrambled' | 'crc';
  let sortBy = $state<Column>('pid');
  let descending = $state(false);

  const running = $derived(s.state === 'Running');
  const average = (p: PidInfo) => (s.elapsed > 0 ? (p.packets * 188 * 8) / s.elapsed : 0);
  const share = (p: PidInfo) => (s.totalPackets > 0 ? p.packets / s.totalPackets : 0);

  const value: Record<Column, (p: PidInfo) => number | string> = {
    pid: (p) => p.pid,
    description: (p) => p.description,
    bitrate: (p) => p.bitrate,
    average,
    share,
    packets: (p) => p.packets,
    cc: (p) => p.ccErrors,
    tei: (p) => p.transportErrors,
    scrambled: (p) => p.scrambledPackets,
    crc: (p) => p.crcErrors,
  };

  const rows = $derived.by(() => {
    const get = value[sortBy];
    const sorted = s.pids.slice().sort((a, b) => {
      const x = get(a);
      const y = get(b);
      const c = typeof x === 'string' ? x.localeCompare(y as string) : (x as number) - (y as number);
      return c || a.pid - b.pid;
    });
    return descending ? sorted.reverse() : sorted;
  });

  function sort(c: Column) {
    if (sortBy === c) descending = !descending;
    else {
      sortBy = c;
      descending = c !== 'pid' && c !== 'description'; // numbers: biggest first
    }
  }

  const columns: { id: Column; label: string; num: boolean; title?: string }[] = [
    { id: 'pid', label: 'PID', num: false },
    { id: 'description', label: 'Content', num: false },
    { id: 'bitrate', label: 'Bitrate', num: true, title: 'Last second' },
    { id: 'average', label: 'Average', num: true, title: 'Over the whole analysis (bursty PIDs are often silent in any one second)' },
    { id: 'share', label: '%', num: true, title: 'Share of all packets' },
    { id: 'packets', label: 'Packets', num: true },
    { id: 'cc', label: 'CC', num: true, title: 'Continuity count errors (1.4)' },
    { id: 'tei', label: 'TEI', num: true, title: 'Packets with transport_error_indicator set (2.1)' },
    { id: 'scrambled', label: 'Scrambled', num: true },
    { id: 'crc', label: 'CRC', num: true, title: 'Sections with a bad CRC (2.2)' },
  ];
</script>

<div class="pids">
  <div class="dim small">{s.pids.length} PIDs; click a column to sort.</div>
  <VirtualTable {rows} key={(p) => p.pid}>
    {#snippet head()}
      <tr>
        {#each columns as c (c.id)}
          <th class:num={c.num} title={c.title}>
            <button class="sort" onclick={() => sort(c.id)}>
              {c.label}{sortBy === c.id ? (descending ? ' ▼' : ' ▲') : ''}
            </button>
          </th>
        {/each}
      </tr>
    {/snippet}
    {#snippet row(p, i)}
      <tr class:alt={i % 2 === 1}>
        <td class="mono">{pidText(p.pid)}</td>
        <td class="fill" title={p.description}>{p.description}</td>
        <td class="num">{running ? formatBitrate(p.bitrate) : ''}</td>
        <td class="num">{formatBitrate(average(p))}</td>
        <td class="num">{(share(p) * 100).toFixed(2)}</td>
        <td class="num">{formatCount(p.packets)}</td>
        <td class="num" class:red={p.ccErrors > 0}>{p.ccErrors ? formatCount(p.ccErrors) : ''}</td>
        <td class="num" class:red={p.transportErrors > 0}>{p.transportErrors ? formatCount(p.transportErrors) : ''}</td>
        <td class="num" class:amber={p.scrambledPackets > 0}>{p.scrambledPackets ? formatCount(p.scrambledPackets) : ''}</td>
        <td class="num" class:red={p.crcErrors > 0}>{p.crcErrors ? formatCount(p.crcErrors) : ''}</td>
      </tr>
    {/snippet}
  </VirtualTable>
</div>

<style>
  .pids {
    display: flex;
    flex-direction: column;
    gap: 6px;
    min-height: 0;
    flex: 1;
  }

  .small {
    font-size: 12px;
  }

  button.sort {
    all: unset;
    cursor: pointer;
    color: var(--dim);
  }

  button.sort:hover {
    color: var(--fg);
  }
</style>
