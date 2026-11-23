<script lang="ts">
  // Adding a probe: the source type (File, UDP/RTP, SRT) with its own fields and help,
  // like the desktop GUI's Input panel. The fields become the URL the server parses
  // (src/core/udp_input.h, srt_input.h); it's shown before adding, passphrase masked.
  import { onMount } from 'svelte';
  import { store } from '../lib/state.svelte.ts';
  import { filePath, srtUrl, udpUrl } from '../lib/sources.ts';

  type Kind = 'file' | 'udp' | 'srt';
  let kind = $state<Kind>('file');
  let name = $state('');
  let capture = $state(false);
  let error = $state('');
  let busy = $state(false);

  // File
  let path = $state('');
  let realtime = $state(true);

  // UDP / RTP
  let udpAddress = $state('239.1.1.1');
  let udpPort = $state(1234);
  let udpSource = $state('');
  let udpInterface = $state('');
  let udpEncap = $state<'auto' | 'udp' | 'rtp'>('auto');

  // SRT
  let srtMode = $state<'caller' | 'listener'>('caller');
  let srtHost = $state('');
  let srtPort = $state(9000);
  let srtAdapter = $state('');
  let srtStreamId = $state('');
  let srtPassphrase = $state('');
  let showPassphrase = $state(false);
  let srtKeyLength = $state<'' | '16' | '24' | '32'>('');
  let srtLatency = $state(120);

  let interfaces = $state<{ name: string; address: string }[]>([]);
  onMount(async () => {
    try {
      const r = await fetch('/api/interfaces');
      if (r.ok) interfaces = await r.json();
    } catch {
      /* the lists just stay at "system default" */
    }
  });

  const isMulticast = (a: string) => {
    const first = Number(a.split('.')[0]);
    return first >= 224 && first <= 239;
  };
  const validPort = (p: number) => Number.isInteger(p) && p >= 1 && p <= 65535;

  // The URL (or path) for the server; `mask` hides the passphrase for display.
  function source(mask: boolean): string {
    if (kind === 'file') return filePath(path);
    if (kind === 'udp')
      return udpUrl({ address: udpAddress, port: udpPort, source: udpSource, iface: udpInterface, encap: udpEncap });
    return srtUrl(
      {
        mode: srtMode,
        host: srtHost,
        port: srtPort,
        adapter: srtAdapter,
        streamId: srtStreamId,
        passphrase: srtPassphrase,
        keyLength: srtKeyLength,
        latencyMs: srtLatency,
      },
      mask,
    );
  }

  // What's missing or wrong, before asking the server.
  const problem = $derived.by(() => {
    if (kind === 'file') return path.trim() ? '' : 'Enter the path of a TS file on the server.';
    if (kind === 'udp') return validPort(udpPort) ? '' : 'Enter a port (1-65535).';
    if (!validPort(srtPort)) return 'Enter a port (1-65535).';
    if (srtMode === 'caller' && !srtHost.trim()) return 'Enter the host to call.';
    if (srtPassphrase && (srtPassphrase.length < 10 || srtPassphrase.length > 79))
      return 'An SRT passphrase is 10 to 79 characters.';
    return '';
  });

  async function add(e: SubmitEvent) {
    e.preventDefault();
    if (problem) return;
    error = '';
    busy = true;
    try {
      await store.addProbe({
        source: source(false),
        name: name.trim(),
        realtime: kind === 'file' ? realtime : false,
        capture,
      });
      path = '';
      name = '';
    } catch (err) {
      error = (err as Error).message;
    } finally {
      busy = false;
    }
  }
</script>

<form onsubmit={add}>
  <h3>Add a probe</h3>
  <div class="kinds" role="tablist">
    <button type="button" role="tab" class:on={kind === 'file'} aria-selected={kind === 'file'} onclick={() => (kind = 'file')}>File</button>
    <button type="button" role="tab" class:on={kind === 'udp'} aria-selected={kind === 'udp'} onclick={() => (kind = 'udp')}>UDP / RTP</button>
    <button type="button" role="tab" class:on={kind === 'srt'} aria-selected={kind === 'srt'} onclick={() => (kind = 'srt')}>SRT</button>
  </div>

  {#if kind === 'file'}
    <label>Path <input bind:value={path} placeholder="C:\captures\stream.ts" /></label>
    <label class="check"><input type="checkbox" bind:checked={realtime} /> real time</label>
    <p class="help">
      A transport stream file on the <strong>server's</strong> disk (188- or 204-byte packets).
      {realtime
        ? 'Read at its own pace (by its PCR): video, audio meters and alarms play out as they would live.'
        : 'Read as fast as possible: the whole analysis is done in seconds.'}
    </p>
  {:else if kind === 'udp'}
    <div class="row">
      <label class="grow">Address <input bind:value={udpAddress} placeholder="any" /></label>
      <label class="port">Port <input type="number" min="1" max="65535" bind:value={udpPort} /></label>
    </div>
    <label>Source <input bind:value={udpSource} placeholder="optional: SSM sender address" /></label>
    <label
      >Interface
      <select bind:value={udpInterface}>
        <option value="">System default</option>
        {#each interfaces as i (i.address)}<option value={i.address}>{i.name} ({i.address})</option>{/each}
      </select>
    </label>
    <label
      >Encapsulation
      <select bind:value={udpEncap}>
        <option value="auto">Auto-detect (UDP or RTP)</option>
        <option value="udp">UDP (TS directly)</option>
        <option value="rtp">RTP</option>
      </select>
    </label>
    <p class="help">
      {#if !udpAddress.trim()}
        Receives on port {udpPort} on every interface (unicast).
      {:else if isMulticast(udpAddress.trim())}
        Joins multicast group {udpAddress.trim()}{udpSource.trim() ? ` from ${udpSource.trim()} only (SSM)` : ''} on
        {udpInterface || 'the default interface'}; other receivers can share it.
      {:else}
        Receives unicast sent to {udpAddress.trim()}:{udpPort} (an address of the server).
      {/if}
      The first time on a real interface, Windows Firewall may ask the server's machine to allow it.
    </p>
  {:else}
    <div class="seg">
      <button type="button" class:on={srtMode === 'caller'} onclick={() => (srtMode = 'caller')}>Caller</button>
      <button type="button" class:on={srtMode === 'listener'} onclick={() => (srtMode = 'listener')}>Listener</button>
    </div>
    <div class="row">
      <label class="grow"
        >{srtMode === 'caller' ? 'Host' : 'Bind address'}
        <input bind:value={srtHost} placeholder={srtMode === 'caller' ? 'remote host or IP' : 'any'} /></label
      >
      <label class="port">Port <input type="number" min="1" max="65535" bind:value={srtPort} /></label>
    </div>
    <label
      >{srtMode === 'caller' ? 'Adapter' : 'Interface'}
      <select bind:value={srtAdapter}>
        <option value="">Default</option>
        {#each interfaces as i (i.address)}<option value={i.address}>{i.name} ({i.address})</option>{/each}
      </select>
    </label>
    {#if srtMode === 'caller'}
      <label>Stream ID <input bind:value={srtStreamId} placeholder="optional" /></label>
    {/if}
    <label
      >Passphrase
      <span class="row">
        <input class="grow" type={showPassphrase ? 'text' : 'password'} bind:value={srtPassphrase} placeholder="none: unencrypted" autocomplete="off" />
        <button type="button" onclick={() => (showPassphrase = !showPassphrase)}>{showPassphrase ? 'hide' : 'show'}</button>
      </span>
    </label>
    <div class="row">
      <label class="grow"
        >Key length
        <select bind:value={srtKeyLength} disabled={!srtPassphrase}>
          <option value="">Default (16, or the sender's)</option>
          <option value="16">AES-128</option>
          <option value="24">AES-192</option>
          <option value="32">AES-256</option>
        </select>
      </label>
      <label class="port">Latency ms <input type="number" min="20" max="8000" bind:value={srtLatency} /></label>
    </div>
    <p class="help">
      {#if srtMode === 'caller'}
        Connects to an SRT listener at {srtHost.trim() || '…'}:{srtPort}, and reconnects every second if it drops.
      {:else}
        Waits for a caller on port {srtPort}{srtHost.trim() ? ` at ${srtHost.trim()}` : ''}; one caller at a time.
      {/if}
      Latency is in milliseconds (ffmpeg's srt:// latency is in microseconds). The passphrase is never shown or logged.
    </p>
  {/if}

  <label>Name <input bind:value={name} placeholder="optional" /></label>
  <label class="check" title="Write TS clips around Priority 1 and 2 alarms (on the server)">
    <input type="checkbox" bind:checked={capture} /> capture clips
  </label>
  {#if kind !== 'file' || path.trim()}
    <div class="url mono" title="What the server will be given">{source(true)}</div>
  {/if}
  <div class="actions">
    <span class="small {error ? 'red' : 'dim'}">{error || problem}</span>
    <button disabled={busy || !!problem}>Add</button>
  </div>
</form>

<style>
  form {
    display: flex;
    flex-direction: column;
    gap: 6px;
    padding: 12px;
    border-top: 1px solid var(--border);
    margin-top: 8px;
  }

  h3 {
    margin: 0;
    font-size: 13px;
    font-weight: 600;
    color: var(--dim);
  }

  label {
    display: flex;
    flex-direction: column;
    gap: 2px;
    font-size: 12px;
    color: var(--dim);
    min-width: 0;
  }

  label input,
  label select {
    color: var(--fg);
    width: 100%;
  }

  label.check {
    flex-direction: row;
    align-items: center;
    gap: 6px;
    color: var(--fg);
  }

  label.check input {
    width: auto;
  }

  .row {
    display: flex;
    gap: 6px;
    align-items: flex-end;
    flex-direction: row;
  }

  .grow {
    flex: 1;
    min-width: 0;
  }

  .port {
    width: 84px;
    flex-shrink: 0;
  }

  .kinds,
  .seg {
    display: flex;
    gap: 2px;
  }

  .kinds button,
  .seg button {
    flex: 1;
  }

  .kinds button.on,
  .seg button.on {
    background: var(--accent);
    border-color: var(--accent);
    color: #fff;
  }

  .help {
    margin: 0;
    font-size: 12px;
    color: var(--dim);
  }

  .url {
    font-size: 11px;
    color: var(--dim);
    word-break: break-all;
    background: var(--row-alt);
    padding: 3px 6px;
    border-radius: 3px;
  }

  .actions {
    display: flex;
    align-items: center;
    gap: 8px;
  }

  .actions button {
    margin-left: auto;
  }

  .small {
    font-size: 12px;
  }
</style>
