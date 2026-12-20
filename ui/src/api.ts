const API_BASE = '';
export const PKG_PORT = 9200;
export const PKG_HOST = `http://${window.location.hostname}:${PKG_PORT}`;
/** Frozen legacy API version. Display prefers stats.semver. */
export const APP_VERSION = 'V1.1';

async function request(input: string, init?: RequestInit): Promise<Response> {
  const r = await fetch(input, init);
  if (!r.ok) throw new Error(`HTTP ${r.status} for ${input}`);
  return r;
}

export interface Stats {
  cpu: number;
  soc: number;
  active_game: string;
  /** Running big app regardless of focus: '' when nothing runs, null when the lookup failed. Absent on upstream VoidShell. */
  running_app?: string | null;
  fan_active: boolean;
  total: number;
  ps5: number;
  ps4: number;
  session_count: number;
  /** Frozen legacy field. Prefer semver for display. */
  version: string;
  /** Canonical public SemVer. Absent on older or upstream builds. */
  semver?: string;
  sys_uptime: string;
}

export interface Game {
  id: string;
  name: string;
  version?: string;
  exists?: boolean | string;
}

export interface MountedImage {
  path: string;
  mount_point: string;
  backend: 'lvd' | 'md';
  unit: number;
}

export interface PkgFile {
  name: string;
  path: string;
  size: string;
}

export interface Payload {
  name: string;
  size?: string;
}

export interface SessionData {
  count: number;
  installed: string[];
}

export const api = {
  stats: (signal?: AbortSignal) =>
    request(`${API_BASE}/api/stats`, { signal }).then(r => r.json() as Promise<Stats>),

  library: () =>
    request(`${API_BASE}/api/library`).then(r => r.json()).then((d: { games: Game[] }) => d.games || []),

  launch: (id: string) =>
    request(`${API_BASE}/api/launch`, { method: 'POST', body: id }),

  rescan: () =>
    request(`${API_BASE}/api/rescan`, { method: 'POST' }),

  repair: () =>
    request(`${API_BASE}/api/repair`, { method: 'POST' }),

  pause: () =>
    request(`${API_BASE}/api/pause`, { method: 'POST' }),

  configRaw: () =>
    request(`${API_BASE}/api/config_raw`).then(r => r.text()),

  saveIni: (body: string) =>
    request(`${API_BASE}/api/save_ini`, { method: 'POST', body }),

  logs: () =>
    request(`${API_BASE}/api/logs`).then(r => r.text()),

  clearLogs: () =>
    request(`${API_BASE}/api/logs/clear`, { method: 'POST' }),

  payloads: () =>
    request(`${API_BASE}/api/payloads`).then(r => r.json()).then((d: { files: Payload[] }) => d.files || []),

  sendPayload: (name: string) =>
    request(`${API_BASE}/api/send_payload`, { method: 'POST', body: name })
      .then(r => r.json() as Promise<{ status: string }>),

  images: () =>
    request(`${API_BASE}/api/images`).then(r => r.json() as Promise<MountedImage[]>),

  unmountImage: (path: string) =>
    request(`${API_BASE}/api/images/unmount`, { method: 'POST', body: path })
      .then(r => r.json() as Promise<{ status: string }>),

  session: () =>
    request(`${API_BASE}/api/session`).then(r => r.json() as Promise<SessionData>),

  pkg: {
    list: () =>
      request(`${PKG_HOST}/list`, { mode: 'cors' }).then(r => r.json()).then((d: { files: PkgFile[] }) => d.files || []),

    status: () =>
      request(`${PKG_HOST}/status`, { mode: 'cors' }).then(r => r.text()),

    installUrl: (url: string) =>
      request(`${PKG_HOST}/api/install_url`, { method: 'POST', body: url, mode: 'cors' })
        .then(r => r.json() as Promise<{ status: string; msg?: string }>),

    installExisting: (path: string) =>
      request(`${PKG_HOST}/install_existing`, { method: 'POST', body: path, mode: 'cors' }),

    delete: (path: string) =>
      request(`${PKG_HOST}/delete`, { method: 'POST', body: path, mode: 'cors' }),
  },
};
