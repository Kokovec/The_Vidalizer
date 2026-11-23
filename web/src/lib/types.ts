// The JSON the server sends (src/server/json.cpp, probes.cpp). Times are seconds of
// stream time; PIDs are numbers.

export interface IndicatorInfo {
  id: string; // "1.1"
  name: string; // "TS_sync_loss"
  priority: number; // 1-3, 4 = PES checks
}

export interface ProbeConfig {
  name: string;
  source: string;
  realtime: boolean;
  priority3: 'auto' | 'on' | 'off';
  capture: boolean;
  captureDir: string;
  autostart: boolean;
}

export type SessionState = 'Idle' | 'Running' | 'Finished' | 'Stopped' | 'Failed';

export interface ProbeSummary {
  id: string;
  config: ProbeConfig;
  run: number;
  startedAt: number; // wall clock of the latest start, ms since 1970 (0: never started)
  state: SessionState;
  startError: string;
  inSync: boolean;
  bitrate: number;
  elapsed: number;
  totalPackets: number;
  activeAlarms: number;
  worstActivePriority: number; // 0 = none
  errorsByPriority: [number, number, number, number];
  siStandard: string;
}

export interface ActiveAlarm {
  indicator: string;
  pid: number | null;
  raisedAt: number;
  lastError: number;
  errors: number;
  detail: string;
}

export interface PidInfo {
  pid: number;
  description: string;
  packets: number;
  ccErrors: number;
  transportErrors: number;
  scrambledPackets: number;
  crcErrors: number;
  firstSeen: number;
  lastSeen: number;
  bitrate: number;
  pcr?: { count: number; maxInterval: number; accuracyNs: number | null; constantRate: boolean };
}

export interface StreamInfo {
  pid: number;
  streamType: number;
  streamTypeName: string;
  description: string;
  audio?: string;
  video?: string; // codec name, when the server can decode it for the video view
}

export interface ProgramInfo {
  number: number;
  pmtPid: number;
  service?: { name: string; provider: string; type: number | null; typeName: string };
  pmt?: { version: number; pcrPid: number; streams: StreamInfo[] };
}

export interface UdpInfo {
  localPort: number;
  sender: string;
  encapsulation: string;
  datagrams: number;
  bytes: number;
  tsPacketsPerDatagram: number;
  nonTsDatagrams: number;
  lastArrival: number;
  maxGap: number;
  maxGapRecent: number;
  rtp?: { packets: number; lost: number; duplicates: number; outOfOrder: number; resets: number };
}

export interface SrtInfo {
  mode: string;
  state: string;
  peer: string;
  connections: number;
  lastError: string;
  encrypted: boolean;
  keyState: string;
  packetsReceived: number;
  packetsLost: number;
  packetsRetransmitted: number;
  packetsDropped: number;
  rttMs: number;
  latencyMs: number;
  receiveBufferMs: number;
  maxGapRecent: number;
}

export interface Snapshot {
  id: string;
  run: number;
  state: SessionState;
  source: string;
  bytesRead: number;
  sourceSize: number;
  now: number;
  elapsed: number;
  inSync: boolean;
  packetSize: number;
  totalPackets: number;
  bitrate: number;
  clockPid: number | null;
  tsid: number | null;
  timeBase: string;
  siStandard: string;
  siEvidence: string;
  priority3: string;
  priority3Active: boolean;
  indicators: { count: number; last: number | null }[]; // in IndicatorInfo order
  activeAlarms: ActiveAlarm[];
  pids: PidInfo[];
  programs: ProgramInfo[];
  network: UdpInfo | null;
  srt: SrtInfo | null;
  dvbNetwork: { networkId: number; name: string } | null;
  capture: { enabled: boolean; recording: boolean; clips: number; heldOff: number };
  video: VideoInfo;
  audio: AudioInfo;
}

// Audio meters (while someone shows them): every decodable audio PID.
export interface AudioInfo {
  watchers: number;
  pids: AudioPidInfo[];
}

export interface AudioPidInfo {
  pid: number;
  coding: string;
  sampleRate: number;
  channels: number;
  layout: string; // "stereo", "5.1(side)", ...
  profile: string;
  bitrate: number;
  decodeErrors: number;
  clipped: number; // samples at full scale, since the meters started
  seconds: number; // audio measured
  levels: { peak: number; rms: number; hold: number; silentFor: number }[]; // dBFS, per channel
}

export interface VideoInfo {
  viewers: number;
  wantedPid: number | null;
  pid: number | null; // decoding (only while someone watches)
  codec?: string;
  profile?: string;
  width?: number;
  height?: number;
  interlaced?: boolean;
  fps?: number;
  frames?: number;
  corruptFrames?: number;
  decodeErrors?: number;
  lastError?: string;
}

export interface ErrorEvent {
  seq: number;
  time: number;
  indicator: string;
  pid: number | null;
  detail: string;
}

export interface AlarmEvent {
  seq: number;
  transition: 'raised' | 'cleared';
  indicator: string;
  pid: number | null;
  time: number;
  raisedAt: number;
  lastError: number;
  errors: number;
  detail: string;
}

export interface CaptureClip {
  seq: number;
  path: string;
  error: string; // set if the file couldn't be written
  trigger: number; // stream time of the alarm that started it
  start: number;
  end: number;
  startsAtKeyFrame: boolean;
  packets: number;
  bytes: number;
  complete: boolean; // false if the input ended during the post-roll
  alarms: AlarmEvent[]; // the trigger, then other raises during the clip
}

export interface EventsPage<T> {
  run: number;
  events: T[];
  next: number;
}
