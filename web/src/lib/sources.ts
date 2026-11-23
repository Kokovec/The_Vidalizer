// Probe sources from the add form's fields: the URLs the server parses
// (src/core/udp_input.h parseUdpUrl, src/core/srt_input.h parseSrtUrl).

export interface UdpFields {
  address: string; // multicast group, or a local unicast address; empty = any
  port: number;
  source: string; // SSM sender; empty = any
  iface: string; // local interface address; empty = system default
  encap: 'auto' | 'udp' | 'rtp';
}

export interface SrtFields {
  mode: 'caller' | 'listener';
  host: string; // caller: remote host; listener: local address to bind, empty = any
  port: number;
  adapter: string; // local interface address; empty = default
  streamId: string; // caller only
  passphrase: string; // empty = unencrypted
  keyLength: '' | '16' | '24' | '32';
  latencyMs: number;
}

export function udpUrl(f: UdpFields): string {
  const q = new URLSearchParams();
  if (f.iface) q.set('iface', f.iface);
  if (f.encap !== 'auto') q.set('encap', f.encap);
  const src = f.source.trim();
  const query = q.toString();
  return `udp://${src ? src + '@' : ''}${f.address.trim()}:${f.port}${query ? '?' + query : ''}`;
}

// `mask`: the passphrase as "*****", for showing.
export function srtUrl(f: SrtFields, mask = false): string {
  const q: string[] = [`mode=${f.mode}`];
  if (f.adapter) q.push(`adapter=${encodeURIComponent(f.adapter)}`);
  if (f.mode === 'caller' && f.streamId) q.push(`streamid=${encodeURIComponent(f.streamId)}`);
  if (f.passphrase) q.push(`passphrase=${mask ? '*****' : encodeURIComponent(f.passphrase)}`);
  if (f.passphrase && f.keyLength) q.push(`pbkeylen=${f.keyLength}`);
  if (f.latencyMs !== 120) q.push(`latency=${f.latencyMs}`);
  return `srt://${f.host.trim()}:${f.port}?${q.join('&')}`;
}

// A pasted path loses its quotes (Windows "Copy as path"); the server strips them too.
export function filePath(path: string): string {
  return path.trim().replace(/^(["'])(.*)\1$/, '$2');
}
