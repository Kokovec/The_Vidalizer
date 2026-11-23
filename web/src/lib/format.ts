// Display helpers, matching the desktop GUI's formats.

export function formatTime(seconds: number | null | undefined): string {
  if (seconds == null || !Number.isFinite(seconds)) return '';
  const ms = Math.max(0, Math.round(seconds * 1000));
  const h = Math.floor(ms / 3_600_000);
  const m = Math.floor(ms / 60_000) % 60;
  const s = Math.floor(ms / 1000) % 60;
  const pad = (n: number, w = 2) => String(n).padStart(w, '0');
  return `${pad(h)}:${pad(m)}:${pad(s)}.${pad(ms % 1000, 3)}`;
}

export function formatBitrate(bps: number): string {
  if (!Number.isFinite(bps) || bps <= 0) return '0 bit/s';
  if (bps >= 1e6) return `${(bps / 1e6).toFixed(3)} Mbit/s`;
  if (bps >= 1e3) return `${(bps / 1e3).toFixed(1)} kbit/s`;
  return `${bps.toFixed(0)} bit/s`;
}

export function pidText(pid: number | null | undefined): string {
  return pid == null ? '' : '0x' + pid.toString(16).toUpperCase().padStart(4, '0');
}

export function formatCount(n: number): string {
  return n.toLocaleString('en-US');
}
