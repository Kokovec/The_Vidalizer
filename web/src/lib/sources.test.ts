import { test } from 'node:test';
import assert from 'node:assert/strict';
import { filePath, srtUrl, udpUrl, type SrtFields } from './sources.ts';

test('UDP: group, SSM source, interface, encapsulation', () => {
  assert.equal(udpUrl({ address: '239.1.1.1', port: 1234, source: '', iface: '', encap: 'auto' }), 'udp://239.1.1.1:1234');
  assert.equal(
    udpUrl({ address: ' 232.1.1.1 ', port: 5000, source: '10.0.0.9', iface: '192.168.1.20', encap: 'rtp' }),
    'udp://10.0.0.9@232.1.1.1:5000?iface=192.168.1.20&encap=rtp',
  );
  assert.equal(udpUrl({ address: '', port: 1234, source: '', iface: '', encap: 'auto' }), 'udp://:1234'); // any
});

const srt: SrtFields = {
  mode: 'caller', host: '10.0.0.1', port: 9000, adapter: '', streamId: '', passphrase: '', keyLength: '', latencyMs: 120,
};

test('SRT caller and listener', () => {
  assert.equal(srtUrl(srt), 'srt://10.0.0.1:9000?mode=caller');
  assert.equal(srtUrl({ ...srt, mode: 'listener', host: '', streamId: 'ignored' }), 'srt://:9000?mode=listener');
  assert.equal(srtUrl({ ...srt, latencyMs: 400, adapter: '192.168.1.20' }), 'srt://10.0.0.1:9000?mode=caller&adapter=192.168.1.20&latency=400');
});

test('SRT stream ID and passphrase are percent-encoded; masked for showing', () => {
  const f = { ...srt, streamId: '#!::r=live/feed,m=request', passphrase: 'pa&ss word=1', keyLength: '32' as const };
  const url = srtUrl(f);
  assert.ok(url.includes('streamid=%23!%3A%3Ar%3Dlive%2Ffeed%2Cm%3Drequest'));
  assert.ok(url.includes('passphrase=pa%26ss%20word%3D1'));
  assert.ok(url.includes('pbkeylen=32'));
  const shown = srtUrl(f, true);
  assert.ok(shown.includes('passphrase=*****'));
  assert.ok(!shown.includes('pa%26ss'));
  assert.ok(!srtUrl({ ...srt, keyLength: '24' }).includes('pbkeylen')); // only with a passphrase
});

test('file paths lose pasted quotes', () => {
  assert.equal(filePath(' "C:\\a b\\f.ts" '), 'C:\\a b\\f.ts');
  assert.equal(filePath('plain.ts'), 'plain.ts');
});
