// Client state: the WebSocket to vidalizer-server, the probe list, and the view of
// the selected probe (snapshot, alarm history, error runs, bitrate history, clips).
//
// Selecting a probe subscribes to it and loads its buffered history over REST; live
// events that arrive meanwhile wait, then join, dropping any the history already had
// (by seq). A new run (the probe was restarted) reloads the view.

import { BitrateHistory, type BitrateSample } from './bitrates.ts';
import { ErrorRuns, type ErrorRun } from './runs.ts';
import type {
  AlarmEvent,
  CaptureClip,
  CueEvent,
  ErrorEvent,
  EventsPage,
  IndicatorInfo,
  ProbeConfig,
  ProbeSummary,
  Snapshot,
} from './types.ts';

const kMaxAlarmHistory = 2000;
const kMaxCues = 1000;

interface Events {
  errors?: ErrorEvent[];
  alarms?: AlarmEvent[];
  bitrates?: BitrateSample[];
  clips?: CaptureClip[];
  cues?: CueEvent[];
}

interface EventsMessage extends Events {
  type: 'events';
  probe: string;
  run: number;
}

async function api<T>(path: string, init?: RequestInit): Promise<T> {
  const r = await fetch(path, init);
  if (!r.ok) {
    let message = `${r.status} ${r.statusText}`;
    try {
      message = (await r.json()).error ?? message;
    } catch {
      /* not JSON */
    }
    throw new Error(message);
  }
  return r.status === 204 ? (undefined as T) : ((await r.json()) as T);
}

class Store {
  connected = $state(false);
  version = $state('');
  indicators = $state.raw<IndicatorInfo[]>([]);
  probes = $state.raw<ProbeSummary[]>([]);

  selectedId = $state<string | null>(null);
  snapshot = $state.raw<Snapshot | null>(null);
  alarmHistory = $state.raw<AlarmEvent[]>([]); // oldest first
  errorRows = $state.raw<ErrorRun[]>([]); // oldest first
  errorTotal = $state(0);
  clips = $state.raw<CaptureClip[]>([]); // oldest first
  cues = $state.raw<CueEvent[]>([]); // oldest first
  // The bitrate history is mutated in place; bitrateVersion changes with it.
  readonly bitrates = new BitrateHistory();
  bitrateVersion = $state(0);
  loading = $state(false);
  lastError = $state('');

  private ws: WebSocket | null = null;
  private run = 0;
  private runs = new ErrorRuns();
  private lastErrorSeq = 0;
  private lastAlarmSeq = 0;
  private lastBitrateSeq = 0;
  private lastClipSeq = 0;
  private lastCueSeq = 0;
  private pending: EventsMessage[] | null = null; // queued while history loads
  private audioViews = 0; // panels showing audio meters (they ask the server to meter)

  get selected(): ProbeSummary | undefined {
    return this.probes.find((p) => p.id === this.selectedId);
  }

  indicatorIndex(id: string): number {
    return this.indicators.findIndex((i) => i.id === id);
  }

  indicatorName(id: string): string {
    return this.indicators.find((i) => i.id === id)?.name ?? '';
  }

  // ---- connection -----------------------------------------------------------
  connect() {
    const url = `${location.protocol === 'https:' ? 'wss' : 'ws'}://${location.host}/ws`;
    const ws = new WebSocket(url);
    this.ws = ws;
    ws.onopen = () => {
      this.connected = true;
      const id = this.selectedId ?? this.probeFromUrl();
      if (id) void this.select(id); // resubscribe, reload history
    };
    ws.onclose = () => {
      this.connected = false;
      this.ws = null;
      setTimeout(() => this.connect(), 1000);
    };
    ws.onmessage = (m) => this.onMessage(JSON.parse(m.data as string));
  }

  private send(msg: unknown) {
    if (this.ws?.readyState === WebSocket.OPEN) this.ws.send(JSON.stringify(msg));
  }

  private onMessage(msg: any) {
    switch (msg.type) {
      case 'hello':
        this.version = msg.version;
        this.indicators = msg.indicators;
        break;
      case 'probes':
        this.probes = msg.probes;
        if (this.selectedId && !this.probes.some((p) => p.id === this.selectedId)) this.clearView(null);
        break;
      case 'snapshot':
        if (msg.probe !== this.selectedId) break;
        if (msg.data.run !== this.run && !this.loading) {
          void this.select(msg.probe); // restarted: start the view over
          break;
        }
        this.snapshot = msg.data;
        break;
      case 'events':
        this.onEvents(msg as EventsMessage);
        break;
    }
  }

  private onEvents(msg: EventsMessage) {
    if (msg.probe !== this.selectedId) return;
    if (this.pending) {
      this.pending.push(msg);
      return;
    }
    if (msg.run !== this.run) {
      void this.select(msg.probe);
      return;
    }
    this.apply(msg);
  }

  // Errors and alarms are merged in time order (an error before an alarm at the same
  // time), so a clear ends its run before later errors arrive. A whole history at once
  // would otherwise put every later error into the first run.
  private apply({ errors = [], alarms = [], bitrates = [], clips = [], cues = [] }: Events) {
    const newCues = cues.filter((c) => c.seq > this.lastCueSeq);
    if (newCues.length) {
      this.lastCueSeq = newCues[newCues.length - 1].seq;
      const all = this.cues.concat(newCues);
      this.cues = all.length > kMaxCues ? all.slice(all.length - kMaxCues) : all;
    }
    const newSamples = bitrates.filter((b) => b.seq > this.lastBitrateSeq);
    for (const b of newSamples) this.bitrates.add(b);
    if (newSamples.length) {
      this.lastBitrateSeq = newSamples[newSamples.length - 1].seq;
      this.bitrateVersion++;
    }
    const newClips = clips.filter((c) => c.seq > this.lastClipSeq);
    if (newClips.length) {
      this.lastClipSeq = newClips[newClips.length - 1].seq;
      this.clips = this.clips.concat(newClips);
    }

    const newErrors = errors.filter((e) => e.seq > this.lastErrorSeq);
    const newAlarms = alarms.filter((a) => a.seq > this.lastAlarmSeq);
    if (newErrors.length) this.lastErrorSeq = newErrors[newErrors.length - 1].seq;
    if (newAlarms.length) this.lastAlarmSeq = newAlarms[newAlarms.length - 1].seq;
    this.runs.addEvents(newErrors, newAlarms);
    const changed = newErrors.length > 0 || newAlarms.length > 0;
    if (newAlarms.length) {
      const all = this.alarmHistory.concat(newAlarms);
      this.alarmHistory = all.length > kMaxAlarmHistory ? all.slice(all.length - kMaxAlarmHistory) : all;
    }
    if (changed) {
      this.errorRows = this.runs.rows.slice();
      this.errorTotal = this.runs.total;
    }
  }

  private clearView(id: string | null) {
    this.selectedId = id;
    this.snapshot = null;
    this.alarmHistory = [];
    this.runs = new ErrorRuns();
    this.errorRows = [];
    this.errorTotal = 0;
    this.lastErrorSeq = 0;
    this.lastAlarmSeq = 0;
    this.lastBitrateSeq = 0;
    this.lastClipSeq = 0;
    this.clips = [];
    this.lastCueSeq = 0;
    this.cues = [];
    this.bitrates.clear();
    this.bitrateVersion++;
    this.run = 0;
  }

  // ---- selection ------------------------------------------------------------
  // The selection is in the URL (#probe=ID), so links and reloads keep it.
  probeFromUrl(): string | null {
    return new URLSearchParams(location.hash.slice(1)).get('probe') ?? new URLSearchParams(location.search).get('probe');
  }

  async select(id: string) {
    if (this.probeFromUrl() !== id) history.replaceState(null, '', `#probe=${encodeURIComponent(id)}`);
    this.clearView(id);
    this.loading = true;
    this.pending = [];
    this.send({ subscribe: [id] });
    this.syncAudio();
    try {
      const [snapshot, errors, alarms, bitrates, clips, cues] = await Promise.all([
        api<Snapshot>(`/api/probes/${id}/snapshot`),
        api<EventsPage<ErrorEvent>>(`/api/probes/${id}/errors?since=0&limit=20000`),
        api<EventsPage<AlarmEvent>>(`/api/probes/${id}/alarms?since=0&limit=${kMaxAlarmHistory}`),
        api<EventsPage<BitrateSample>>(`/api/probes/${id}/bitrates?since=0&limit=3600`),
        api<EventsPage<CaptureClip>>(`/api/probes/${id}/clips?since=0&limit=200`),
        api<EventsPage<CueEvent>>(`/api/probes/${id}/cues?since=0&limit=${kMaxCues}`),
      ]);
      if (this.selectedId !== id) return;
      this.run = snapshot.run;
      this.snapshot = snapshot;
      const current = <T,>(page: EventsPage<T>) => (page.run === this.run ? page.events : []);
      this.apply({
        errors: current(errors),
        alarms: current(alarms),
        bitrates: current(bitrates),
        clips: current(clips),
        cues: current(cues),
      });
      const queued = this.pending ?? [];
      this.pending = null;
      for (const m of queued) if (m.run === this.run) this.apply(m);
    } catch (e) {
      this.lastError = (e as Error).message;
      this.pending = null;
    } finally {
      if (this.selectedId === id) this.loading = false;
    }
  }

  // ---- audio meters ---------------------------------------------------------
  // A panel showing meters calls audioShown(true) when it appears and (false) when it
  // goes; while any is shown, the server meters the selected probe's audio.
  audioShown(on: boolean) {
    this.audioViews = Math.max(0, this.audioViews + (on ? 1 : -1));
    this.syncAudio();
  }

  private syncAudio() {
    this.send({ audio: this.audioViews > 0 ? this.selectedId : null });
  }

  // ---- probe control --------------------------------------------------------
  async addProbe(config: Partial<ProbeConfig> & { source: string }) {
    const p = await api<ProbeSummary>('/api/probes', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(config),
    });
    this.probes = [...this.probes.filter((x) => x.id !== p.id), p];
    void this.select(p.id);
  }

  // `changes`: settings for this and later runs, e.g. { realtime: true }.
  async startProbe(id: string, changes?: Partial<Omit<ProbeConfig, 'source'>>) {
    await api(`/api/probes/${id}/start`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: changes ? JSON.stringify(changes) : undefined,
    });
    if (id === this.selectedId) void this.select(id);
  }

  async stopProbe(id: string) {
    await api(`/api/probes/${id}/stop`, { method: 'POST' });
  }

  async removeProbe(id: string) {
    await api(`/api/probes/${id}`, { method: 'DELETE' });
    this.probes = this.probes.filter((p) => p.id !== id);
    if (id === this.selectedId) {
      this.clearView(null);
      history.replaceState(null, '', location.pathname);
    }
  }
}

export const store = new Store();
