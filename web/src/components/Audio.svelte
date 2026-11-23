<script lang="ts">
  // Level meters for every audio PID the server can decode. While this is shown, the
  // server decodes them (only levels come here, no sound).
  import { onDestroy, onMount } from 'svelte';
  import { store } from '../lib/state.svelte.ts';
  import { pidText } from '../lib/format.ts';
  import type { Snapshot } from '../lib/types.ts';
  import AudioMeter from './AudioMeter.svelte';

  let { snapshot: s }: { snapshot: Snapshot } = $props();

  onMount(() => store.audioShown(true));
  onDestroy(() => store.audioShown(false));

  // "0x0112 AAC (LATM) — 7 Melbourne, 7HD Melbourne": a PID's programs by service name.
  function label(pid: number): string {
    const owners: string[] = [];
    let description = '';
    for (const p of s.programs)
      for (const es of p.pmt?.streams ?? [])
        if (es.pid === pid) {
          description ||= es.description;
          owners.push(p.service?.name ? p.service.name : `program ${p.number}`);
        }
    const names = [...new Set(owners)]; // two programs can share a service name
    return `${pidText(pid)} ${description}${names.length ? ' — ' + names.join(', ') : ''}`;
  }

  // What the server's audio decoder handles (video/audio_decoder: canDecode).
  const decodable = new Set(['MPEG audio', 'AAC (ADTS)', 'AAC (LATM)', 'AC-3', 'E-AC-3']);
  const audioStreams = $derived(s.programs.flatMap((p) => (p.pmt?.streams ?? []).filter((es) => es.audio)));
  const notDecodable = $derived(audioStreams.filter((es) => !decodable.has(es.audio!)));
  const canMeter = $derived(audioStreams.some((es) => decodable.has(es.audio!)));
</script>

<div class="audio">
  {#if s.audio.pids.length === 0}
    <p class="dim">
      {s.programs.length === 0
        ? 'Waiting for the PMTs…'
        : canMeter
          ? 'Starting the meters…'
          : audioStreams.length
            ? 'No audio stream here can be decoded.'
            : 'No audio streams in the PMTs.'}
    </p>
  {/if}
  <div class="list">
    {#each s.audio.pids as a (a.pid)}
      <AudioMeter info={a} label={label(a.pid)} />
    {/each}
  </div>
  {#if notDecodable.length}
    <p class="dim small">
      Not metered (no decoder): {[...new Set(notDecodable.map((es) => `${pidText(es.pid)} ${es.audio}`))].join(', ')}.
    </p>
  {/if}
  <p class="dim small">
    Peak per channel (the bar), RMS (the light band), and the 2 s peak hold (the tick), in dBFS. A channel below −60 dBFS
    for 2 s is flagged silent; "clip" counts samples at full scale. Levels are measured on the server.
  </p>
</div>

<style>
  .audio {
    display: flex;
    flex-direction: column;
    gap: 8px;
    min-height: 0;
    flex: 1;
    overflow: auto;
  }

  .list {
    display: grid;
    grid-template-columns: repeat(auto-fill, minmax(360px, 1fr));
    gap: 14px 24px;
  }

  .small {
    font-size: 12px;
  }

  p {
    margin: 0;
  }
</style>
