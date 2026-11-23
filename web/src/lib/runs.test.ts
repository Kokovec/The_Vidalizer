import { test } from 'node:test';
import assert from 'node:assert/strict';
import { ErrorRuns } from './runs.ts';
import type { AlarmEvent, ErrorEvent } from './types.ts';

const err = (time: number, indicator = '2.3a', pid: number | null = 0x64, detail = 'x'): ErrorEvent => ({
  seq: 0, time, indicator, pid, detail,
});
const cleared = (time: number, indicator = '2.3a', pid: number | null = 0x64): AlarmEvent => ({
  seq: 0, transition: 'cleared', indicator, pid, time, raisedAt: 0, lastError: 0, errors: 0, detail: '',
});

test('repeats of one indicator + PID are one row', () => {
  const r = new ErrorRuns();
  for (let t = 0; t < 10; t++) r.addError(err(t * 0.07, '2.3a', 0x64, `interval ${t}`));
  assert.equal(r.rows.length, 1);
  assert.equal(r.rows[0].count, 10);
  assert.equal(r.rows[0].first, 0);
  assert.equal(r.rows[0].detail, 'interval 9');
  assert.equal(r.total, 10);
});

test('interleaved PIDs keep separate rows', () => {
  const r = new ErrorRuns();
  r.addError(err(0, '2.3a', 0x100));
  r.addError(err(0.05, '2.3a', 0x200));
  r.addError(err(0.1, '2.3a', 0x100));
  assert.equal(r.rows.length, 2);
  assert.equal(r.rows[0].count, 2);
});

test('a clear ends the run; the next error starts a new row', () => {
  const r = new ErrorRuns();
  r.addError(err(1, '1.4', 0x31));
  r.addAlarm(cleared(2, '1.4', 0x31));
  assert.equal(r.rows[0].closedAt, 2);
  r.addError(err(5, '1.4', 0x31));
  assert.equal(r.rows.length, 2);
  assert.equal(r.rows[1].closedAt, null);
});

test('an error from before the clear still joins its run', () => {
  const r = new ErrorRuns();
  r.addError(err(1, '1.4', 0x31));
  r.addAlarm(cleared(2, '1.4', 0x31));
  r.addError(err(1.5, '1.4', 0x31)); // delivered late
  assert.equal(r.rows.length, 1);
  assert.equal(r.rows[0].count, 2);
});

test('a whole history merged by time keeps the runs apart', () => {
  // PES.1 at 50.9 s and 56.1 s, its alarm cleared at 51.9 s between them.
  const r = new ErrorRuns();
  r.addEvents([err(50.9, 'PES.1', 0x81), err(56.1, 'PES.1', 0x81)], [cleared(51.9, 'PES.1', 0x81)]);
  assert.equal(r.rows.length, 2);
  assert.equal(r.rows[0].count, 1);
  assert.equal(r.rows[0].closedAt, 51.9);
  assert.equal(r.rows[1].closedAt, null);
});

test('an error at the same time as a clear belongs to the closing run', () => {
  const r = new ErrorRuns();
  r.addEvents([err(1, '1.4', 1), err(2, '1.4', 1)], [cleared(2, '1.4', 1)]);
  assert.equal(r.rows.length, 1);
  assert.equal(r.rows[0].count, 2);
});

test('rows are replaced, not mutated', () => {
  const r = new ErrorRuns();
  r.addError(err(0));
  const before = r.rows[0];
  r.addError(err(1));
  assert.notEqual(r.rows[0], before);
  assert.equal(before.count, 1);
});

test('the oldest rows are dropped past the limit', () => {
  const r = new ErrorRuns(3);
  for (let i = 0; i < 5; i++) {
    r.addError(err(i, '1.4', i));
    r.addAlarm(cleared(i + 0.5, '1.4', i));
  }
  assert.equal(r.rows.length, 3);
  assert.equal(r.rows[0].pid, 2);
  assert.equal(r.total, 3);
  r.addError(err(4.2, '1.4', 4)); // still joins its (kept) run
  assert.equal(r.rows[2].count, 2);
});
