<script lang="ts">
  import { onMount } from 'svelte';
  import { store } from './lib/state.svelte.ts';
  import { formatCount } from './lib/format.ts';
  import ProbeList from './components/ProbeList.svelte';
  import Overview from './components/Overview.svelte';
  import Tr101290 from './components/Tr101290.svelte';
  import Alarms from './components/Alarms.svelte';
  import Pids from './components/Pids.svelte';
  import Bitrate from './components/Bitrate.svelte';
  import Captures from './components/Captures.svelte';
  import Video from './components/Video.svelte';
  import Audio from './components/Audio.svelte';
  import Cues from './components/Cues.svelte';

  type Tab = 'alarms' | 'video' | 'audio' | 'pids' | 'bitrate' | 'cues' | 'captures';
  const tabs: { id: Tab; label: string }[] = [
    { id: 'alarms', label: 'Alarms' },
    { id: 'video', label: 'Video' },
    { id: 'audio', label: 'Audio' },
    { id: 'pids', label: 'PIDs' },
    { id: 'bitrate', label: 'Bitrate' },
    { id: 'cues', label: 'SCTE-35' },
    { id: 'captures', label: 'Captures' },
  ];

  // The bottom panel's tab is remembered per browser (a convenience: works without storage too).
  function savedTab(): Tab {
    const fromUrl = new URLSearchParams(location.search).get('tab'); // ?tab=pids: for links
    if (tabs.some((x) => x.id === fromUrl)) return fromUrl as Tab;
    try {
      const t = localStorage.getItem('vidalizer.tab');
      if (tabs.some((x) => x.id === t)) return t as Tab;
    } catch {
      /* no storage */
    }
    return 'alarms';
  }
  let tab = $state<Tab>(savedTab());
  $effect(() => {
    try {
      localStorage.setItem('vidalizer.tab', tab);
    } catch {
      /* no storage */
    }
  });

  onMount(() => store.connect());

  // Reports are fetched, then saved: a failed plain link only says "couldn't download",
  // where this shows the server's reason (an older server without reports, a removed probe).
  let exportError = $state('');
  async function exportReport(e: MouseEvent, url: string) {
    e.preventDefault();
    exportError = '';
    try {
      const r = await fetch(url);
      if (!r.ok) {
        let why = `${r.status} ${r.statusText}`;
        try {
          why = (await r.json()).error ?? why;
        } catch {
          /* not JSON */
        }
        throw new Error(r.status === 404 && why.includes('endpoint') ? 'this server has no reports: restart it with the current build' : why);
      }
      const name = /filename="([^"]+)"/.exec(r.headers.get('Content-Disposition') ?? '')?.[1] ?? url.split('/').pop()!;
      const link = document.createElement('a');
      link.href = URL.createObjectURL(await r.blob());
      link.download = name;
      link.click();
      setTimeout(() => URL.revokeObjectURL(link.href), 10_000);
    } catch (err) {
      exportError = `Export failed: ${(err as Error).message}`;
    }
  }

  // A panel that throws shows this instead of taking the whole page down (a duplicate
  // key in one list once left the app stuck at "Loading").
  function report(error: unknown) {
    console.error('Panel failed:', error);
  }
</script>

{#snippet broken(error: unknown, reset: () => void)}
  <div class="panel failed">
    <p class="red">This panel failed: {(error as Error)?.message ?? String(error)}</p>
    <button onclick={reset}>Try again</button>
  </div>
{/snippet}

<div class="layout">
  <header>
    <span class="title">The Vidalizer</span>
    <span class="dim">{store.version ? `server ${store.version}` : ''}</span>
    <span class="conn {store.connected ? 'green' : 'red'}">
      {store.connected ? 'connected' : 'reconnecting…'}
    </span>
  </header>

  <aside>
    <ProbeList />
  </aside>

  <main>
    {#if store.selectedId && store.snapshot}
      {@const base = `/api/probes/${encodeURIComponent(store.selectedId)}/report`}
      <div class="toolbar">
        <span class="dim">Export report (text, as it stands now):</span>
        <a href="{base}/stream.txt" onclick={(e) => exportReport(e, `${base}/stream.txt`)}>Stream info</a>
        <a href="{base}/tr101290.txt" onclick={(e) => exportReport(e, `${base}/tr101290.txt`)}>TR 101 290</a>
        <a href="{base}/alarms.txt" onclick={(e) => exportReport(e, `${base}/alarms.txt`)}>Alarms</a>
        {#if exportError}<span class="red">{exportError}</span>{/if}
      </div>
      <div class="grid">
        <div class="overview">
          <svelte:boundary onerror={report}><Overview snapshot={store.snapshot} />{#snippet failed(e, reset)}{@render broken(e, reset)}{/snippet}</svelte:boundary>
        </div>
        <div class="tr">
          <svelte:boundary onerror={report}><Tr101290 snapshot={store.snapshot} />{#snippet failed(e, reset)}{@render broken(e, reset)}{/snippet}</svelte:boundary>
        </div>
        <section class="panel bottom">
          <nav>
            {#each tabs as t (t.id)}
              <button class:on={tab === t.id} onclick={() => (tab = t.id)}>
                {t.label}
                {#if t.id === 'alarms' && store.snapshot.activeAlarms.length}
                  <span class="badge">{store.snapshot.activeAlarms.length}</span>
                {:else if t.id === 'pids'}
                  <span class="count">{store.snapshot.pids.length}</span>
                {:else if t.id === 'cues' && store.cues.length}
                  <span class="count">{formatCount(store.cues.length)}</span>
                {:else if t.id === 'captures' && store.clips.length}
                  <span class="count">{formatCount(store.clips.length)}</span>
                {/if}
              </button>
            {/each}
          </nav>
          <div class="panel-body tab-body">
            <svelte:boundary onerror={report}>
            {#snippet failed(e, reset)}{@render broken(e, reset)}{/snippet}
            {#if tab === 'alarms'}
              <Alarms snapshot={store.snapshot} />
            {:else if tab === 'video'}
              <Video snapshot={store.snapshot} />
            {:else if tab === 'audio'}
              <Audio snapshot={store.snapshot} />
            {:else if tab === 'pids'}
              <Pids snapshot={store.snapshot} />
            {:else if tab === 'bitrate'}
              <Bitrate snapshot={store.snapshot} />
            {:else if tab === 'cues'}
              <Cues snapshot={store.snapshot} />
            {:else}
              <Captures snapshot={store.snapshot} />
            {/if}
            </svelte:boundary>
          </div>
        </section>
      </div>
    {:else if store.selectedId}
      <p class="empty dim">Loading…</p>
    {:else}
      <p class="empty dim">Select a probe, or add one.</p>
    {/if}
  </main>
</div>

<style>
  .layout {
    display: grid;
    grid-template-columns: minmax(260px, 320px) 1fr;
    grid-template-rows: auto 1fr;
    height: 100%;
  }

  header {
    grid-column: 1 / -1;
    display: flex;
    align-items: baseline;
    gap: 12px;
    padding: 6px 12px;
    border-bottom: 1px solid var(--border);
    background: var(--panel);
  }

  .title {
    font-weight: 600;
    font-size: 15px;
  }

  .conn {
    margin-left: auto;
  }

  aside {
    border-right: 1px solid var(--border);
    min-height: 0;
    overflow: auto;
  }

  main {
    min-height: 0;
    min-width: 0;
    padding: 8px;
    overflow: hidden;
    display: flex;
    flex-direction: column;
    gap: 6px;
  }

  .toolbar {
    display: flex;
    gap: 14px;
    align-items: baseline;
    flex-wrap: wrap;
    font-size: 12px;
  }

  .toolbar a {
    color: var(--accent);
    text-decoration: none;
  }

  .toolbar a:hover {
    text-decoration: underline;
  }

  .grid {
    display: grid;
    grid-template-columns: minmax(320px, 1fr) minmax(420px, 1.3fr);
    grid-template-rows: minmax(0, 1fr) minmax(0, 1fr);
    gap: 8px;
    flex: 1;
    min-height: 0;
  }

  .grid > div {
    min-height: 0;
    min-width: 0;
    display: flex;
  }

  .grid > div > :global(.panel) {
    flex: 1;
  }

  .bottom {
    grid-column: 1 / -1;
  }

  nav {
    display: flex;
    gap: 2px;
    padding: 4px 6px 0;
    background: var(--panel-head);
    border-bottom: 1px solid var(--border);
    border-radius: 4px 4px 0 0;
  }

  nav button {
    border: 1px solid transparent;
    border-bottom: none;
    border-radius: 3px 3px 0 0;
    background: none;
    padding: 4px 12px;
    color: var(--dim);
  }

  nav button.on {
    background: var(--panel);
    border-color: var(--border);
    color: var(--fg);
    margin-bottom: -1px;
  }

  .badge {
    background: var(--red);
    color: #fff;
    border-radius: 8px;
    padding: 0 6px;
    font-size: 11px;
    margin-left: 4px;
  }

  .count {
    color: var(--dim);
    font-size: 11px;
    margin-left: 4px;
  }

  .tab-body {
    flex: 1;
    display: flex;
    flex-direction: column;
    overflow: hidden;
  }

  .empty {
    padding: 24px;
  }

  .failed {
    padding: 12px;
    flex: 1;
  }

  @media (max-width: 900px) {
    .layout {
      grid-template-columns: 1fr;
      grid-template-rows: auto auto 1fr;
    }
    aside {
      border-right: none;
      border-bottom: 1px solid var(--border);
      max-height: 40vh;
    }
    .grid {
      grid-template-columns: 1fr;
      grid-template-rows: auto;
      height: auto;
    }
    .grid > div,
    .bottom {
      min-height: 420px;
    }
    main {
      overflow: auto;
    }
  }
</style>
