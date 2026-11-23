// Bitrate history: one sample per second of stream time (from the server), kept as
// aligned columns for the graph: times, total, and per PID (null before a PID first
// appears, or in samples without it).

export interface BitrateSample {
  seq: number;
  time: number; // seconds of stream time
  total: number; // bit/s
  pids: Record<string, number>; // PID (decimal) -> bit/s
}

export class BitrateHistory {
  times: number[] = [];
  total: number[] = [];
  pids = new Map<number, (number | null)[]>();
  private readonly max: number;

  constructor(max = 3600) {
    this.max = max;
  }

  add(s: BitrateSample): void {
    const n = this.times.length;
    this.times.push(s.time);
    this.total.push(s.total);
    const seen = new Set<number>();
    for (const [key, rate] of Object.entries(s.pids)) {
      const pid = Number(key);
      seen.add(pid);
      let col = this.pids.get(pid);
      if (!col) {
        col = new Array<number | null>(n).fill(null);
        this.pids.set(pid, col);
      }
      col.push(rate);
    }
    for (const [pid, col] of this.pids) if (!seen.has(pid)) col.push(null);
    if (this.times.length > this.max) this.trim(this.times.length - this.max);
  }

  clear(): void {
    this.times = [];
    this.total = [];
    this.pids.clear();
  }

  // PIDs by their average over the history, highest first.
  topPids(limit: number): number[] {
    const avg = (col: (number | null)[]) => col.reduce<number>((a, v) => a + (v ?? 0), 0) / Math.max(1, col.length);
    return [...this.pids.entries()]
      .map(([pid, col]) => ({ pid, avg: avg(col) }))
      .sort((a, b) => b.avg - a.avg)
      .slice(0, limit)
      .map((x) => x.pid);
  }

  private trim(drop: number) {
    this.times.splice(0, drop);
    this.total.splice(0, drop);
    for (const [pid, col] of this.pids) {
      col.splice(0, drop);
      if (col.every((v) => v === null)) this.pids.delete(pid);
    }
  }
}
