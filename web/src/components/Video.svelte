<script lang="ts">
  // Live pictures from the server: it decodes the chosen video PID and streams JPEGs
  // (MJPEG) to an <img>. Decoding runs only while this is on screen: closing the tab
  // closes the stream. No audio yet.
  import { store } from '../lib/state.svelte.ts';
  import { formatCount, pidText } from '../lib/format.ts';
  import type { Snapshot } from '../lib/types.ts';

  let { snapshot: s }: { snapshot: Snapshot } = $props();

  let pid = $state(''); // '' = the first video stream
  let width = $state('960');
  let fps = $state('10');
  let attempt = $state(0); // bumped to reconnect after an error
  let failed = $state(false);

  // Video streams from the PMTs, with their program's service name. A PID can be in
  // several programs (Seven.ts shares one): keyed by program and PID.
  const videoStreams = $derived(
    s.programs.flatMap((p) =>
      (p.pmt?.streams ?? [])
        .filter((es) => es.video)
        .map((es) => ({ key: `${p.number}-${es.pid}`, pid: es.pid, label: `${pidText(es.pid)} ${es.video} — program ${p.number}${p.service ? ` "${p.service.name}"` : ''}` })),
    ),
  );

  const src = $derived(
    `/api/probes/${encodeURIComponent(store.selectedId ?? '')}/video.mjpg?width=${width}&fps=${fps}` +
      (pid ? `&pid=${pid}` : '') +
      `&run=${s.run}&n=${attempt}`,
  );

  // A new probe or run starts over with Auto.
  let lastProbe = '';
  $effect(() => {
    const key = `${store.selectedId}|${s.run}`;
    if (key !== lastProbe) {
      lastProbe = key;
      pid = '';
    }
  });

  function retry() {
    failed = true;
    setTimeout(() => {
      failed = false;
      attempt++;
    }, 2000);
  }

  const v = $derived(s.video);
</script>

<div class="video">
  <div class="bar">
    <select bind:value={pid} title="Video PID">
      <option value="">Auto (first video stream)</option>
      {#each videoStreams as vs (vs.key)}
        <option value={String(vs.pid)}>{vs.label}</option>
      {/each}
    </select>
    <select bind:value={width} title="Picture width">
      <option value="640">640 wide</option>
      <option value="960">960 wide</option>
      <option value="1280">1280 wide</option>
      <option value="0">full size</option>
    </select>
    <select bind:value={fps} title="Pictures per second (at most)">
      <option value="5">5 fps</option>
      <option value="10">10 fps</option>
      <option value="25">25 fps</option>
    </select>
    <span class="dim small">
      {#if v?.pid != null}
        {v.codec} {v.width}×{v.height}{v.interlaced ? ' interlaced' : ''}, {v.profile} — decoding {v.fps?.toFixed(1)} fps,
        {formatCount(v.frames ?? 0)} pictures{#if v.corruptFrames}, <span class="red">{formatCount(v.corruptFrames)} with concealed errors</span>{/if}{#if v.decodeErrors}, <span class="amber">{formatCount(v.decodeErrors)} decode errors</span>{/if}
      {:else if videoStreams.length === 0}
        No video stream in the PMTs{s.programs.length ? '' : ' (none received yet)'}.
      {:else}
        Waiting for the decoder…
      {/if}
    </span>
  </div>
  <div class="frame">
    {#if videoStreams.length > 0 && !failed}
      {#key src}
        <img {src} alt="Live video" onerror={retry} />
      {/key}
    {/if}
  </div>
  <div class="dim small">
    Pictures are decoded on the server and sent as JPEG; audio isn't played here yet.
    {#if s.state !== 'Running'}The analysis has {s.state.toLowerCase()}: this is its last picture.{/if}
  </div>
</div>

<style>
  .video {
    display: flex;
    flex-direction: column;
    gap: 6px;
    min-height: 0;
    flex: 1;
  }

  .bar {
    display: flex;
    align-items: center;
    gap: 8px;
    flex-wrap: wrap;
  }

  .frame {
    flex: 1;
    min-height: 0;
    display: flex;
    align-items: center;
    justify-content: center;
    background: #000;
    border-radius: 3px;
    overflow: hidden;
  }

  img {
    max-width: 100%;
    max-height: 100%;
    object-fit: contain;
  }

  .small {
    font-size: 12px;
  }
</style>
