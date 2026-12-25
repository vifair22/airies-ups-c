# airies-ups Manual

Operations manual for `airies-ups`. Covers the system from sysadmin and operator perspectives — how it's structured, what it does at runtime, how to configure it, what every page of the web UI does, and where to look when something is wrong.

For driver internals, see [driver-api.md](driver-api.md). For build instructions, see the [README](README.md).

---

## 1. System overview

```
+--------------------------+         +----------------------------+
|  Raspberry Pi (one per)  |         |   Operator workstation     |
|                          |         |                            |
|  +-------------------+   |  HTTP   |   browser  ->  Web UI      |
|  | airies-upsd       |<--+---------+   ssh      ->  CLI / logs  |
|  |  - HTTP/JSON API  |   |         |                            |
|  |  - SQLite DB      |   |         +----------------------------+
|  |  - Monitor thread |   |
|  |  - Alert engine   |   |
|  |  - Shutdown orch. |   |
|  |  - Weather poller |   |
|  +---------+---------+   |
|            |             |
|     Modbus RTU / USB HID |
|            |             |
|         +--+--+          |
|         | UPS |          |
|         +-----+          |
+--------------------------+
```

One daemon per UPS. Each Pi owns its UPS exclusively over a serial USB cable (Modbus) or USB HID interface. The daemon binds the API on TCP port 8080 and a unix socket for the local CLI.

### Components inside the daemon

| Component | Source | Responsibility |
|-----------|--------|----------------|
| HTTP API | `src/api/` | libmicrohttpd; serves the embedded React bundle and the JSON API on TCP + unix socket |
| Monitor thread | `src/monitor/` | Two loops: slow loop polls the full UPS state at the configured cadence (default 5 s) for everything except power-state events; fast loop polls status + transfer reason at 200 ms and owns sub-second power events (on-battery, output-off, bypass, fault, overload). HID drivers have no fast loop, so the slow loop reports those events for them. Snapshot/config/retention work runs on the slow loop. |
| Alert engine | `src/alerts/` | Hysteresis-based threshold checks on each monitor poll; fires events only on state transitions |
| Shutdown orchestrator | `src/shutdown/` | Coordinates shutdown of dependent hosts when battery state warrants |
| Weather + HE mode | `src/weather/` | Optional storm-aware toggling of UPS High Efficiency mode |
| Driver registry | `src/ups/` | Vtable-based driver dispatch — see [driver-api.md](driver-api.md) |
| Config | `src/config/` | Bootstrap config from `config.yaml`; everything else lives in SQLite and is editable from the UI |

### Two binaries

| Binary | Role |
|--------|------|
| `airies-upsd` | Daemon. Long-running, owns the UPS, serves the API, manages SQLite. |
| `airies-ups`  | CLI. Talks to the daemon over its unix socket. Subcommands: `status`, `events`, `telemetry`, `cmd`. |

---

## 2. Supported hardware

| Family | Transport | Driver | Verified models | Notes |
|--------|-----------|--------|------------------|-------|
| APC Smart-UPS SRT (online double-conversion) | Modbus RTU over USB-serial | `src/ups/ups_srt.c` | SRT1000XLA (FW 16.5), SRT 2200 | Full feature set: bypass, deep test, frequency tolerance, outlet groups |
| APC Smart-UPS SMT (line-interactive) | Modbus RTU over USB-serial | `src/ups/ups_smt.c` | SMT1500RM2UC (FW 04.1, ModbusMapID 00.5) | No bypass; no Green Mode write over Modbus (empirically — see project notes) |
| APC Back-UPS / Smart-UPS HID | USB HID | `src/ups/ups_apc_hid.c` (+ `hid_pdc_core.c`) | Back-UPS ES 600M1 | APC vendor page (sensitivity, lights/beeper test, batt repl date); deep runtime calibration intentionally omitted (firmware rejects it) |
| CyberPower PowerPanel HID | USB HID | `src/ups/ups_cyberpower_hid.c` (+ `hid_pdc_core.c`) | CP1500PFCLCD | Standard HID PDC only; no vendor extensions in this driver yet |

Hardware reference material lives under `docs/`:

- `docs/reference/apc-smt-modbus.md` — SMT register map, bit definitions, firmware quirks
- `docs/reference/apc-srt-modbus.md` — SRT register map and quirks
- `docs/vendor/apc/` — original APC datasheets and Application Note 176
- `docs/vendor/usb-if/` — USB-IF HID Power Device class specification

---

## 3. Deployment topology

One daemon per UPS, one host (typically a Raspberry Pi) per daemon. Each host owns its UPS exclusively over USB-serial (Modbus RTU) or USB HID.

Daemons are independent. There is no inter-daemon coordination — orchestrated shutdown is between an `airies-upsd` and the hosts it shuts down (its dependents), not between daemons. Multiple UPSes mean multiple daemons, each with its own dependent inventory.

Web UI per-host: `http://<hostname>:8080`.

---

## 4. Configuration

There are two layers.

### 4.1 Bootstrap — `config.yaml`

Read once at daemon startup, before SQLite is opened. Just enough to find the database, bind the HTTP server, and (optionally) describe the UPS connection. Everything else is in the DB.

Path on a `.deb`-installed host: `/var/lib/airies-ups/config.yaml`. Docker installs see the same path inside the container; map it via the `airies-ups-state` volume.

Modbus RTU example:

```yaml
db:
  path: app.db
ups:
  conn_type: serial
  device: /dev/ttyUSB0
  baud: 9600
  slave_id: 1
http:
  port: 8080
  socket: /tmp/airies-ups.sock
pushover:
  token:
  user:
```

USB HID example:

```yaml
db:
  path: app.db
ups:
  conn_type: usb
  usb_vid: "051d"
  usb_pid: "0002"
http:
  port: 8080
  socket: /tmp/airies-ups.sock
```

The `ups:` block can be omitted on first install — the setup wizard fills it in from the web UI.

### 4.2 Runtime — SQLite

`app.db` lives next to `config.yaml` (`/var/lib/airies-ups/app.db` on `.deb` installs). All runtime configuration is here, editable from the web UI:

| Concern | Page | What you set |
|---------|------|--------------|
| App-wide | `/config/app` | Poll interval, telemetry interval, retention windows, alert thresholds, log level |
| UPS registers | `/config/ups` | Driver-exposed config registers (output voltage, transfer points, sensitivity, outlet groups, etc.) |
| Shutdown | `/config/shutdown` | Dependent host inventory, shutdown groups, trigger thresholds |
| Weather | `/config/weather` | Location, provider credentials, HE mode policy |

Schema lives in `migrations/*.sql`. Migrations are embedded into the binary at build time and run automatically at startup.

---

## 5. First-run setup wizard

On a fresh install (`setup.first_run_continue` not yet set) the web UI redirects every request to the wizard until it completes:

1. **Admin password** — sets the credential checked by `/api/auth/login`.
2. **UPS connection** — auto-detects serial ports / USB devices via `/api/setup/ports`, lets you test (`/api/setup/test`) before committing.
3. **Pushover (optional)** — token + user key for alert routing.
4. **Done** — flips the first-run flag, redirects to the dashboard.

After the wizard, the same connection settings persist in `config.yaml` (so they survive a full DB wipe) and runtime settings live in the DB.

---

## 6. Web UI tour

| Page | Route | What it shows |
|------|-------|---------------|
| Dashboard | `/` | Live status: input/output volts, load %, battery %, runtime, mode (online/battery/bypass), alerts. Power-flow diagram showing where energy is moving. |
| Events | `/events` | Time-ordered event log: alerts, mode changes, command executions, errors. Filterable by severity. |
| Commands | `/commands` | Operator command panel: self-test, deep test, outlet group control, beeper, reboot. Driver-declared commands only — the page hides commands the driver doesn't expose. |
| About | `/about` | Identity (model, serial, firmware), driver name, capability set, raw register dump for debugging. |
| UPS Registers | `/config/ups` | Driver-exposed config registers. Spec-driven; the UI builds itself from the driver's `config_regs[]` list. |
| App Settings | `/config/app` | Poll cadence, telemetry retention, alert thresholds, log level. |
| Shutdown | `/config/shutdown` | Dependent host inventory and shutdown groups. |
| Weather | `/config/weather` | Provider config, HE-mode policy, current forecast. |
| Setup | `/setup` | First-run wizard (auto-redirected to). |
| Login | `/login` | Auth screen. Token persisted in `localStorage`. |

Page sources are at `frontend/src/pages/<Name>.tsx` with co-located `.test.tsx` Vitest specs.

---

## 7. CLI

```bash
airies-ups status              # one-shot status: model, mode, load, battery, runtime
airies-ups events [-n N]       # tail the event log
airies-ups telemetry [-n N]    # tail telemetry snapshots
airies-ups cmd <name> [args]   # send a driver command (same as the Commands page)
```

The CLI talks to the daemon over `/tmp/airies-ups.sock`. Run it on the Pi (or via SSH).

---

## 8. Alert engine

State-transition alerts only — the engine fires once per state edge, never spams on every poll. Tracked conditions (`src/alerts/alerts.h`):

| Condition | Threshold source | Severity |
|-----------|------------------|----------|
| Overload | UPS status flag | error |
| Fault | UPS status flag | critical |
| Battery replace required | UPS status flag | warning |
| Input voltage high / low | `transfer_high/low` from UPS registers, with `voltage_warn_offset` deadband | warning |
| Load high | `load_high_pct` from app config | warning |
| Battery low | Charge below `battery_low_pct` (app config) while online and not charging. Clears once charge is 5 points above the threshold. | warning |
| Error register transitions | UPS general / power / battery error registers | warning |

Notifications route through the configured channel (currently Pushover; in-app event log always populated). On daemon startup the alert state is seeded from the most recent persisted snapshot so previously-active conditions don't re-fire.

---

## 9. Monitor and telemetry

The monitor runs two loops with different responsibilities:

**Slow loop** (default 5 s, configurable via `monitor.poll_interval`):

1. `read_status` + `read_dynamic` from the driver
2. Snapshot evaluated by the alert engine (voltage thresholds, load, battery low, error registers)
3. Snapshot evaluated by the shutdown orchestrator
4. Detects HE-mode and self-test transitions
5. Persists `ups_status_snapshot` on change; runs daily config-register snapshot and `xfer_history` retention sweep

**Fast loop** (200 ms, Modbus drivers only — SMT/SRT):

1. Reads the status register and transfer-reason register every tick
2. Detects sub-second transitions on `ON_BATTERY`, `OUTPUT_OFF`, `BYPASS`, `FAULT`, `FAULT_STATE`, `OVERLOAD` and journals them immediately
3. Records every register-2 transition to `xfer_history` (7-day retention) so brief mains glitches that resolve before the slow loop lands still leave a forensic trail

HID drivers don't expose a separate fast read path, so the slow loop reports power events for them at its own cadence: a transfer shorter than one poll can be missed. A Back-UPS running its own scheduled self-test reports discharging with AC still present, which is not reported as an outage. The 50 ms Modbus pacing wrapper (`src/ups/ups_modbus.{h,c}`) enforces a minimum gap between consecutive bus operations so the SMT management plane doesn't crash under combined slow + fast traffic.

---

## 10. Shutdown orchestration

Configured via `/config/shutdown`. You define:

- **Dependent hosts** — IP / hostname, SSH user, shutdown command.
- **Groups** — collections of hosts that shut down together.
- **Triggers** — battery percentage and runtime thresholds at which each group fires.

When the monitor poll meets a trigger, the orchestrator SSHes to each host in the group and runs its shutdown command. Groups fire in dependency order. The daemon does not shut down its own Pi by default — that's a separate group you can configure if desired.

Schema versions: `004_shutdown.sql` (initial) → `010_shutdown_v2.sql` (current group / target model).

---

## 11. Weather and HE mode

Optional. With a configured location and provider:

- The weather poller fetches the forecast on a schedule.
- If a storm matching the configured criteria is in the window, HE mode is disabled (so the UPS isn't sitting in line-interactive efficiency mode when transfer odds are elevated).
- HE mode is restored once conditions have stayed clear for the Clear Hold time (`clear_hold_min`, default 60 minutes, 0 to restore at once). Severe weather returning during the hold restarts it.
- If NWS cannot be reached, the last decision stands. An active override is never lifted on missing data.
- An active override is remembered across daemon restarts. The hold starts over after a restart.

If you change the control register or disable weather monitoring while an override is active, set the register back by hand under UPS settings.

Status visible at `/config/weather` (current forecast, last poll, current decision). Override available via `/api/weather/simulate` for testing.

---

## 12. Logs and diagnostics

### Where the logs go

```bash
ssh <admin>@<host> "journalctl -u airies-ups -f"          # follow
ssh <admin>@<host> "journalctl -u airies-ups -n 100"      # last 100 lines
ssh <admin>@<host> "journalctl -u airies-ups --since '1 hour ago'"
```

Log level is set in app config (`/config/app`) and applies to both the daemon's stdout (which systemd captures) and `journalctl`.

### Service control

```bash
ssh <admin>@<host> "systemctl status airies-ups"
ssh <admin>@<host> "sudo systemctl restart airies-ups"
ssh <admin>@<host> "sudo systemctl stop airies-ups"
```

Unit definition: `airies-ups.service` at the repo root (`Restart=on-failure`, `RestartSec=5`).

### Database access

```bash
ssh <admin>@<host> "sudo -u airies-ups sqlite3 /var/lib/airies-ups/app.db"
```

Useful tables: `events`, `telemetry`, `app_config`, `ups_config`, `shutdown_groups`, `shutdown_targets`, `weather_state`.

---

## 13. Troubleshooting

### Service crash-loops on start

```
journalctl -u airies-ups -n 50
```

Common causes: wrong `device` path in `config.yaml`; port 8080 already bound by a stale process; missing `config.yaml`. The daemon binds the listen socket with `SO_REUSEADDR` so a `systemctl restart` does not race the kernel's TIME_WAIT cleanup.

### UPS not connecting (Modbus / serial)

- Confirm the device path: `ls -l /dev/ttyUSB*`.
- Confirm the `airies-ups` system user is in the `dialout` group: `id airies-ups`. (The `.deb`'s `postinst` joins it automatically; only re-check if you've installed by hand or hit a permission error.)
- Confirm slave ID and baud match the UPS-side configuration.

### UPS not connecting (USB HID)

- Confirm the device is on the bus: `lsusb` (APC VID `051d`, CyberPower VID `0764`).
- Confirm hidraw is accessible by `airies-ups`: `ls -l /dev/hidraw*`.
- The `.deb` ships `99-airies-ups-ftdi.rules` (also in the repo root) and joins `airies-ups` to `plugdev`. If you're running outside the `.deb` (Docker, hand-built), copy the rule to `/etc/udev/rules.d/` on the host, then `sudo udevadm control --reload-rules && sudo udevadm trigger`.

### Modbus reads erratic right after a config write

Expected — APC firmware needs a 200 ms quiet window after rapid-fire writes to the 1024–1073 block. The driver layer enforces this via `post_command_settle()` in `src/ups/ups.c`. If you see this from a custom write path, route it through the same helper. See `docs/reference/apc-smt-modbus.md` "Rapid-fire config register writes".

### Alerts re-firing every restart

Means the alert-state seed from the last persisted snapshot didn't load. Check that the most recent telemetry snapshot exists in `telemetry_*` tables; the seed reads from there.

### Frontend changes not visible after deploy

The frontend bundle is **embedded into the daemon binary at compile time**. A frontend-only edit will not show up after a `systemctl restart` — you have to rebuild and re-install the daemon (re-run the `.deb` install, or rebuild the Docker image).

### Port 8080 already in use locally

Stale `airies-upsd` from a previous dev session.

```bash
ss -tlnp | grep 8080
pkill -f airies-upsd
```

---

## 14. Authentication and sessions

Single-admin auth, opaque random tokens, persisted in the SQLite `sessions` table. Two transports:

- **Cookie** — what the web UI uses. On `/api/auth/login` success the daemon returns `Set-Cookie: auth=<token>; HttpOnly; SameSite=Strict; Path=/; Max-Age=…`. The browser sends it automatically on every subsequent request, including `EventSource` SSE streams (which can't carry custom headers). `HttpOnly` means JS can't read the cookie — XSS can't exfiltrate the credential.
- **Authorization header** — `Authorization: Bearer <token>` for CLI, `curl`, scripts, future API tokens. The login response also includes the token in its JSON body for non-browser clients to grab.

The auth middleware (`auth_check`) reads either, header first; cookie is the fallback. Unix-socket requests bypass auth entirely (CLI is trusted by virtue of the socket's filesystem permissions).

### Session lifetime

- **Sliding 90-day window**. Every successful validation bumps `expires_at = now + 90 days`. Use the UI weekly, never re-login. Don't touch it for 90 days, expire.
- Driven by `kind='session'` rows. `kind='api_token'` rows (future, named long-lived tokens for integrations) do **not** slide — their expiry is set at issue time and held until explicit revocation or natural expiry.
- `last_used_at` is touched on every validation for both kinds, for observability and future idle-timeout policies.

### HTTPS / `auth.cookie_secure`

The daemon ships HTTP-only today. The `Secure` cookie flag (set in `app_config.h:auth.cookie_secure`, default `0`) is gated on this — browsers reject `Secure` cookies over plain HTTP, so leaving the flag off is correct for the default deployment. Flip to `1` when serving via HTTPS or behind an HTTPS reverse proxy. HTTPS support is planned as a separate change.

### Logout / revocation

- `POST /api/auth/logout` — revokes the current session DB row and emits a `Set-Cookie` clear. The "Logout" button in the UI sidebar calls this.
- Revocation is a hard `DELETE` for now; the schema carries `revoked_at` for a future switch to soft-delete when audit retention becomes a requirement.

### Schema (after migration 016)

```sql
sessions(token PK, user_id, kind, name, scopes,
         created_at, last_used_at, expires_at, revoked_at)
```

The non-token columns are forward-compat hooks: `user_id` for multi-admin, `kind` for the `session`/`api_token` split, `name` + `scopes` for named API tokens with limited scope, `revoked_at` for audit-retention-friendly revocation.

---

## 15. Live event stream (SSE)

The daemon exposes a single Server-Sent Events endpoint at **`GET /api/events/stream`** that multiplexes two channels onto one connection:

- **`event: monitor`** — state-change events as they fire (alerts, on-battery / bypass / fault transitions, self-test results). Same payload shape as the journal `/api/events` endpoint, minus the timestamp (clients synthesize one on receipt).
- **`event: state`** — full UPS snapshot at the slow-loop cadence (default 5 s). Same JSON shape as `/api/status`. Lets dashboards drop their poll-every-N-seconds pattern entirely.

### Auth

Cookie-only. `EventSource` automatically sends the `auth` HttpOnly cookie set by `/api/auth/login` (see §14), and the existing `auth_check` middleware gates the stream the same way it gates every other route. There is no ticket endpoint, no `?token=…` query param. Browsers can't attach `Authorization` headers to `EventSource`, so the cookie is the only auth path — mirrored intentionally so server-side checks don't fork between SSE and regular routes.

### Push-on-connect

The broadcaster caches the most recent `state` frame. When a new client connects, that cached frame is delivered **before** any further events — no "blank dashboard until the next 5 s tick" gap. The cache is updated atomically every time the slow loop emits a new state, so the gap is bounded by one slow-loop period.

`monitor` events are not cached. The `/api/events` journal endpoint is the source of truth for historical replay; the live stream is for "what's happening right now."

### Heartbeat

Default 30 s. If no real frame fires within the interval, the broadcaster sends the SSE comment line `:heartbeat\n\n`. This keeps idle connections alive past common proxy timeouts and gives clients a positive liveness signal even when the UPS is reporting nothing new. Comment lines are ignored by `EventSource` so the application code never sees them.

### Concurrency cap

8 simultaneous subscribers (`SSE_MAX_SUBSCRIBERS` in `src/api/sse.h`). The 9th connection gets a real **`503 Service Unavailable`** with body `{"error":"sse capacity exceeded"}` — not a dropped TCP connection. Browsers `EventSource` auto-reconnects on 503, so the cap doubles as natural backpressure.

The cap is generous for a single-admin UPS daemon (typical: one open dashboard tab). Raise `SSE_MAX_SUBSCRIBERS` if you have a real reason; each subscriber holds a 256-frame ring buffer (~1 MB worst case).

### Reconnect semantics

`EventSource` reconnects automatically on transient errors (server restart, network blip, idle timeout). The auth cookie rides on each reconnect with no client work. The frontend hook (`useEventStream`) re-establishes its event listeners on every connection without re-subscribing globally.

`Last-Event-ID` is **not** honored. Replay of the live stream is not supported by design — `/api/events` already serves the historical journal, and the live stream is meant for "right now." A reconnecting client gets the cached state immediately and continues from there.

### Frontend usage

```tsx
import { useEventStream } from '@/hooks/useEventStream'

useEventStream<{ state: UpsStatus; monitor: MonitorEvent }>('/api/events/stream', {
  state:   (snapshot) => setLive(snapshot),
  monitor: (event)    => setEvents(prev => [event, ...prev].slice(0, 200)),
})
```

The hook installs listeners per event type, parses `data` as JSON, drops malformed payloads silently. Handlers can change between renders without reconnecting (refs under the hood). Unmount closes the connection cleanly.

### Where it lives

| Looking for | Path |
|-------------|------|
| Broadcaster + subscriber primitives | `src/api/sse.{h,c}` |
| Streaming-route plumbing | `src/api/server.c` (`api_server_route_streaming`, `send_streaming_response`) |
| Wiring (broadcaster + monitor + route) | `src/daemon/main.c`, `src/api/routes/routes.c` |
| State-tick serializer | `api_state_emit` in `src/api/routes/routes.c` (reuses `build_status_into_resp`) |
| Frontend hook | `frontend/src/hooks/useEventStream.ts` |
| Backend tests (unit + integration) | `tests/test_sse.c` |

---

## 16. Where to find what

| Looking for | Path |
|-------------|------|
| API route handler | `src/api/routes/*.c` |
| Driver implementation | `src/ups/ups_<family>.c` |
| Driver contract | [driver-api.md](driver-api.md), `src/ups/ups_driver.h`, `src/ups/ups.h` |
| SQL schema | `migrations/NNN_*.sql` (embedded at build) |
| Web UI page | `frontend/src/pages/<Name>.tsx` |
| Web UI component | `frontend/src/components/<Name>.tsx` |
| Bootstrap config schema | `src/config/app_config.h` |
| Service unit | `airies-ups.service` |
| udev rule | `99-airies-ups-ftdi.rules` |
| CI pipeline | `.gitlab-ci.yml` |
| Local dev workflow | [README.md](README.md) §Development |
| Hardware reference | `docs/reference/apc-{smt,srt}-modbus.md`, `docs/vendor/` |
