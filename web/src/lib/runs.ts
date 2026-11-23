// "All errors" as runs, as in the desktop GUI: errors of one indicator + PID join one
// row (first/last time, count, latest detail) until that alarm clears; the next error
// starts a new row. Rows are replaced, never mutated, so a UI holding the array as
// immutable state sees every change.

import type { AlarmEvent, ErrorEvent } from './types.ts';

export interface ErrorRun {
  key: number; // unique per row
  first: number;
  last: number;
  indicator: string;
  pid: number | null;
  detail: string;
  count: number;
  closedAt: number | null; // the alarm cleared at this time
}

export class ErrorRuns {
  rows: ErrorRun[] = [];
  total = 0; // errors in rows
  private open = new Map<string, number>(); // indicator|pid -> row key
  private index = new Map<number, number>(); // row key -> position in rows
  private nextKey = 1;
  private readonly maxRows: number;

  constructor(maxRows = 50_000) {
    this.maxRows = maxRows; // (no parameter property: Node's type stripping can't run those)
  }

  private static runKey(indicator: string, pid: number | null) {
    return `${indicator}|${pid ?? -1}`;
  }

  addError(e: ErrorEvent): void {
    this.total++;
    const k = ErrorRuns.runKey(e.indicator, e.pid);
    const key = this.open.get(k);
    const pos = key === undefined ? undefined : this.index.get(key);
    if (pos !== undefined) {
      const row = this.rows[pos];
      if (row.closedAt === null || e.time <= row.closedAt) {
        this.rows[pos] = { ...row, last: Math.max(row.last, e.time), detail: e.detail, count: row.count + 1 };
        return;
      }
    }
    const row: ErrorRun = {
      key: this.nextKey++,
      first: e.time,
      last: e.time,
      indicator: e.indicator,
      pid: e.pid,
      detail: e.detail,
      count: 1,
      closedAt: null,
    };
    this.open.set(k, row.key);
    this.index.set(row.key, this.rows.length);
    this.rows.push(row);
    if (this.rows.length > this.maxRows) this.trim();
  }

  // Errors and alarms (each in time order) merged by time, an error before an alarm at
  // the same time: a clear then ends its run before later errors come. Applying a whole
  // history as all errors, then all alarms, would put every later error in the first run.
  addEvents(errors: ErrorEvent[], alarms: AlarmEvent[]): void {
    let i = 0;
    let j = 0;
    while (i < errors.length || j < alarms.length) {
      if (j >= alarms.length || (i < errors.length && errors[i].time <= alarms[j].time)) this.addError(errors[i++]);
      else this.addAlarm(alarms[j++]);
    }
  }

  // A cleared alarm closes its run.
  addAlarm(a: AlarmEvent): void {
    if (a.transition !== 'cleared') return;
    const key = this.open.get(ErrorRuns.runKey(a.indicator, a.pid));
    const pos = key === undefined ? undefined : this.index.get(key);
    if (pos === undefined) return;
    const row = this.rows[pos];
    if (row.closedAt === null) this.rows[pos] = { ...row, closedAt: a.time };
  }

  private trim() {
    const drop = this.rows.length - this.maxRows;
    for (const r of this.rows.slice(0, drop)) {
      this.total -= r.count;
      this.index.delete(r.key);
    }
    this.rows = this.rows.slice(drop);
    this.index.clear();
    this.rows.forEach((r, i) => this.index.set(r.key, i));
  }
}
