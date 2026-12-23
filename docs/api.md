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
| POST | `/api/launch` | Body is a title ID. Without `wait`, the title is queued and the reply does not confirm the launch. `?wait=1` (or `wait=true`) launches and waits until that title is the running big app. Optional `timeout_ms` defaults to 10000 and is clamped to 500–30000 |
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

### `POST /api/launch`

The body is a title ID (`PPSA99575`). Leading and trailing whitespace is ignored. An empty or non-alphanumeric ID is HTTP 400.

Without `wait`, or with `wait=0` / `wait=false`, VoidShell queues the title for the main loop and replies `200 {"status":"ok"}`. That reply means the request was accepted, not that the title started.

`POST /api/launch?wait=1` launches the title and waits until `GET /api/stats` `running_app` matches it, case-insensitively. `timeout_ms` is optional. A second `wait=1` request while one is already waiting is HTTP 409. Older builds ignore the query string and still reply `200 {"status":"ok"}` with no `confirmed` field.

| HTTP | Body |
|---|---|
| 200 | `{"status":"ok","confirmed":true,"already_running":false,"title_id":"PPSA99575","app_id":1234,"running_app":"PPSA99575","elapsed_ms":420}` |
| 200 | Same shape with `"already_running":true` and `"app_id":0` when the SDK launch failed because that title was already running |
| 400 | `{"status":"error","confirmed":false,"error":"invalid title id"}` or `"invalid query parameter"` |
| 409 | `{"status":"error","confirmed":false,"error":"launch already in progress"}` |
| 500 | `{"status":"error","confirmed":false,"error":"launch failed","title_id":"...","code":"0x........","running_app":...}` |
| 503 | Same error shape with `"error":"no foreground user"`, `"foreground user lookup failed"`, or `"shutting down"` |
| 504 | `{"status":"timeout","confirmed":false,"launched":true,"error":"timed out waiting for app to start","title_id":"...","app_id":1234,"running_app":...,"elapsed_ms":10000}` |

On the error and timeout replies, `running_app` uses the same `""` / `null` / title-ID values as `/api/stats`.

PS5LM.Companion uses `/api/version`, `/api/stats`, `/api/library`, `POST /api/launch`, `POST /api/rescan`, `GET /api/processes`, and `POST /api/kill`. `POST /api/launch?wait=1` is available for callers that need the launch result.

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
