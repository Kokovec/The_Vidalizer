import { test } from 'node:test';
import assert from 'node:assert/strict';
import { BitrateHistory } from './bitrates.ts';

const sample = (time: number, pids: Record<string, number>) => ({
  seq: 0,
  time,
  total: Object.values(pids).reduce((a, b) => a + b, 0),
  pids,
});

test('columns stay aligned as PIDs come and go', () => {
  const h = new BitrateHistory();
  h.add(sample(1, { 256: 1000 }));
  h.add(sample(2, { 256: 1000, 257: 500 }));
  h.add(sample(3, { 257: 600 }));
  assert.deepEqual(h.times, [1, 2, 3]);
  assert.deepEqual(h.total, [1000, 1500, 600]);
  assert.deepEqual(h.pids.get(256), [1000, 1000, null]);
  assert.deepEqual(h.pids.get(257), [null, 500, 600]);
});

test('top PIDs by average', () => {
  const h = new BitrateHistory();
  h.add(sample(1, { 1: 10, 2: 300, 3: 20 }));
  h.add(sample(2, { 1: 10, 2: 300, 3: 20 }));
  assert.deepEqual(h.topPids(2), [2, 3]);
});

test('the oldest samples are dropped past the limit, and PIDs with nothing left', () => {
  const h = new BitrateHistory(2);
  h.add(sample(1, { 9: 5 }));
  h.add(sample(2, { 1: 10 }));
  h.add(sample(3, { 1: 10 }));
  assert.deepEqual(h.times, [2, 3]);
  assert.equal(h.pids.has(9), false);
  assert.deepEqual(h.pids.get(1), [10, 10]);
});
