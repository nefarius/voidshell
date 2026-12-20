# API

VoidShell listens on two ports. Neither has authentication. Keep them on a trusted network.

## REST (`:7007`)

| Method | Path | Notes |
|---|---|---|
| GET | `/` , `/index.html` | Dashboard |
| GET | `/assets/icon?id=` , `/assets/pic?id=` | Title art. Missing `id` is HTTP 400 |
| GET | `/api/version` | `{"version":"V1.1","semver":"..."}`. `version` is frozen and deprecated at `V1.1`. `semver` is the canonical public version. `semver` is absent on upstream |
| GET | `/api/stats` | Temps, uptime, `active_game`, `running_app`, counts, frozen `version`, `semver`, `firmware` |
| GET | `/api/library` | `{"games":[{"id","name","type","version","region","exists"}]}` |
| GET | `/api/payloads` | `{"files":[{"name","enabled","delay"}]}` for `.elf` and `.bin` files in `/data/voidshell/payloads/` |
| GET | `/api/session` | `{"count":N,"installed":["TITLEID"]}` for titles installed this boot |
| GET | `/api/processes` | `{"processes":[{"pid","name"}]}` |
| GET | `/api/config_raw` | Raw `config.ini` |
| GET | `/api/logs` | Last 64 KB of `debug.log` |
| GET | `/api/images` | `[{"path","mount_point","backend","unit"}]` |
| POST | `/api/launch` | Body is a title ID. Queued; the reply does not confirm the launch |
| POST | `/api/rescan` | Sets the rescan flag and wakes the main loop |
| POST | `/api/pause` | Toggles the scanner |
| POST | `/api/repair` | Icon and metadata repair |
| POST | `/api/send_payload` | Body is a payload filename under `/data/voidshell/payloads/` |
| POST | `/api/save_ini` | Writes `config.ini` and reloads it |
| POST | `/api/notify` | On-console notification |
| GET, POST | `/api/logs/clear` | Truncates `debug.log` |
| POST | `/api/cache/save?name=` | Writes a PNG under `/data/voidshell/cache/` |
| POST | `/api/images/unmount` | Body is the source image path |
| POST | `/api/kill` | Body is a decimal pid. Requires `X-VoidShell-Request: 1`. That header is not authentication. Answers HTTP 200 with `{"status":"ok"}` or an error object |

`running_app` is `""` when nothing runs and `null` when the lookup failed. `firmware` is `NN.NN`.

PS5LM.Companion uses `/api/version`, `/api/stats`, `/api/library`, `POST /api/launch`, `POST /api/rescan`, `GET /api/processes`, and `POST /api/kill`.

## PKG helper (`:9200`)

| Method | Path | Notes |
|---|---|---|
| POST | `/upload?name=` | Raw PKG body. Filename must be a single path segment |
| GET | `/status` | Last install status line |
| GET | `/list` | `{"files":[{"name","path","size"}]}` |
| POST | `/install_existing` | Body is a path already on the console |
| POST | `/api/install_url` | Body is a URL |
| POST | `/delete` | Body is a `.pkg` path under a known scan directory |
| OPTIONS | any | CORS preflight |

## Files

- PID: `/data/voidshell/voidshell.pid` (written only after port 7007 is bound; a replacement copy stops the previous instance first)
- Config: `/data/voidshell/config.ini`
- Dashboard: `/data/voidshell/www/index.html`
- Logs: `/data/voidshell/logs/debug.log`
