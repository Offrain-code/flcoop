# Changelog

## v1.0.0

> **Upgrade Note:** Starting with `v1.0.0`, `flcoop` switches from date-based versions (`v26.12.x`) to semantic versioning (`MAJOR.MINOR.PATCH`). If you are upgrading from `v26.12.09` or earlier, download `flcoop-windows-x64.zip` manually once from GitHub Releases — automatic updates will work normally from `v1.0.0` onward.

### Official FL Studio MIDI Bridge & Live Jam
- **In-process virtual MIDI port (`flcoop Bridge`):** added WinMM forwarding hooks (`flim_midi_bridge.c`) and an official FL Studio Python MIDI script (`device_flcoop.py`) installed automatically by `flcoop.exe` with zero external drivers or admin rights.
- **Official API sync & navigation:** added support for transport/tempo (**Sync Play**), mixer/channel/plugin controls, pattern/window/playlist jumping, snap/zoom control, native FL hint messages, and a resilient MIDI-bridge fallback when running on newer FL Studio builds.
- **Live Jam without shortcut conflicts:** real-time MIDI note streaming now taps only real hardware MIDI controllers, removing the PC-keyboard hook that previously interfered with FL Studio shortcuts.

### Collaboration Features & Native FL 2025 HUD
- **Redesigned native HUD (`flim_imgui.cpp`):** solid FL Studio 2025 dark theme using `Segoe UI`, streamlined 4-tab layout (Room, Chat, History, Config), `Ctrl+K` quick command palette, and status toasts.
- **Unified Locked Zones (`zones.ts`, `session.ts`, `flim_engine.c`):** server-enforced reservations for Playlist bar ranges, track+bar blocks (`pl_rect`), and Patterns (`pat`), with automatic idle tracking and access requests.
- **Checkpoints, Checklist, Jump/Follow & Project Tools:** full checkpoint save and restore (`v01`, `v02`, ...) with `project_swap` broadcast to all peers, shared room checklist (`todos`), jump/follow peer navigation, one-click resync, missing VST alerts, optional disk persistence (`FLIM_PERSIST_DIR`), and safe `.zip` project export via Windows `tar.exe`.

### Audit, Security & Critical Fixes
- **100% self-hosted server (`server/`):** removed legacy public multi-slot / Fly.io code (`fly.toml`, `egress.ts`, cooldowns, and time limits).
- **Server hardening (`server/src/`):** fixed `zone.toggle_pat` validation, full `checkpoint.restore` flow, 32 KB pre-auth frame cap with rate limiting before `JSON.parse`, 16 MB `opRing` memory cap, async `gzip` and disk persistence without blocking the event loop, full error handling in `blobs.ts`, and strict TypeScript checks (`noUnusedLocals` / `noUnusedParameters`).
- **Client hardening (`client/`):** added `Lock`/`deque` thread safety in `device_flcoop.py`, fixed `hook_midiInOpen` registration race, added `project_swap` and `lock_state` handlers, replaced PowerShell zip export with `%SystemRoot%\System32\tar.exe`, unified username sanitization, honored `olderThanDays` during sample cache cleanup, and auto-generated the embedded MIDI script header at build time (`client/out/flim_midi_script_gen.h`).

### Project Structure, Modularization & CI/CD
- **Modularized server:** extracted `util.ts`, `zones.ts`, `persistence.ts`, and `rate_limit.ts`; hardened `server/Dockerfile` (`npm ci`, non-root `USER node`, `HEALTHCHECK`).
- **Modularized client:** split engine and launcher logic into dedicated translation units (`flim_updater.c`, `flim_midi_setup.c`, `flim_local_host.c`, `flim_midi_bridge.c`, `flim_net_ws.c`, `flim_fl_builds.h`), removed dead dialogs/code and duplicate icons, and reorganized `client/dev/` into `client/scripts/`, `client/tests/`, and `client/tools/` (`re/`, `probe/`, `e2e/`).
- **Unified CI & Releases:** `.github/workflows/ci.yml` and `.github/workflows/release.yml` run server integration tests, Python MIDI bridge unit tests (`client/tests/`), and build the client via `client\build.bat` with pinned packaging dependencies.

## v26.12.09

### Server Stability (`server/src/`)
- **Resilient blob store (`blobs.ts`):** handled `ReadStream` errors on `GET /blob/:hex` to prevent crashes, cleaned up orphaned `.tmp` files on aborted uploads, and moved accounting/eviction to async I/O.
- **Auth & invites (`server.ts`, `session.ts`):** switched password verification to async `crypto.scrypt`, consumed one-time invites only after confirmed join, explicitly rejected leader reconnects without a valid `resumeToken` (`bad_resume`), and issued member resume tokens for seamless reconnects.
- **Catch-up, claims & broadcasts (`session.ts`):** added monotonic `chatSeq`/`historySeq` counters so catch-up stays accurate past list caps, capped active claims at 64, and added dirty-flag tracking to avoid redundant `coop_state` broadcasts.
- **Regression tests (`blobs_test.js`, `reconnect_test.js`):** added automated coverage for concurrent/aborted blob transfers, invites, reconnects, catch-up, and claim limits.

### Native Client & Engine (`client/`)
- **Memory & WebSocket safety:** added a 64 MB WebSocket receive cap with automatic buffer shrinking after large frames and `NULL` checks on critical allocations.
- **Sync & race fixes:** serialized `handle_msg()` with FIFO replay, improved `do_projload()` failure recovery, fixed TOCTOU in `add_slot()`, guarded `g_peersJson`, and sent `bye` synchronously on disconnect.
- **Launcher & Local Host:** validated DLL injection thread exit codes, reused `cloudflared.exe` under `%APPDATA%\flcoop\`, and isolated child server environment variables (`CREATE_UNICODE_ENVIRONMENT`).
- **Optimizations & cleanup:** reduced `notes_merge_remote()` glow calculation to `O(na + nb)`, closed thread handles cleanly, and prevented deadlocks during `DLL_PROCESS_DETACH`.

### DX11 Dear ImGui HUD (`flim_imgui.cpp`)
- Added generation-based caching for `OvState` and `peersJson`, automatic recovery from `DXGI_ERROR_DEVICE_REMOVED`/`RESET`, full UTF-16 emoji support, and exports under `%APPDATA%\flcoop\exports\`.
- Added 2-step confirmation for host handover/kick, offline chat guard, dynamic 2–4 option polls, export toast notifications, and duplicate shortcut validation.

### Packaging & Auto-Updater
- Published `flcoop-windows-x64.zip` containing `flcoop.exe`, `flcoop_engine.dll`, `flcoop-server.exe`, and `SHA256SUMS.txt`.
- Updated the auto-updater to extract `.zip` releases, verify SHA-256 checksums and PE headers, and perform atomic binary swaps with rollback on failure.

## v26.12.08.4

### Distribution
- Added the single-bundle `flcoop-windows-x64.zip` release package (`flcoop.exe`, `flcoop_engine.dll`, and `flcoop-server.exe`).

## v26.12.08.3

### Visual Identity (`flcoop`)
- Replaced the startup splash (`client/engine/splash.png`) and multi-resolution app icon (`client/launcher/flim.ico`) with the `flcoop` dragon-fruit emblem.
- Added the repository banner logo (`assets/flcoop-logo.png`).

## v26.12.08.2

### Rebrand to `flcoop`
- Renamed binaries to `flcoop.exe`, `flcoop_engine.dll`, and `flcoop-server.exe` to avoid collisions with upstream `flim`.
- Moved configuration to `%APPDATA%\flcoop\flcoop.ini`, logs to `%TEMP%\flcoop_engine.log`, and pointed the auto-updater to `Offrain-code/flcoop`.

## v26.12.08.1

### Monochrome HUD Redesign & Fixes
- Redesigned the HUD with a monochrome dark palette (`Segoe UI`), full top-bar dragging (`HTCAPTION`), 2 clear states (collapsed/expanded), HSV wheel color picker, live poll countdown timer, hover-delete `×` on Sticky Notes, and automatic chat input refocus.

## v26.12.08

### Floating DX11 HUD, Collaboration Tools & Local Host
- Added the standalone Dear ImGui DX11 floating HUD (`WS_POPUP`) and dark Win32 dialogs with collaborative tabs (Status, Chat, Polls, History, Personalize, Shortcuts).
- Added visual pings, ephemeral cursor chat, Sticky Notes, claims with contention queue, missing VST alerts, host handover/kick, and 6-character one-time invite codes.
- Added embedded Local Host + Cloudflare Quick Tunnel manager (`flim_local_host`), native TLS support, opt-in proxy IP trust (`FLIM_TRUST_PROXY`), salted `scrypt` room passwords, HMAC owner keys, and `BCryptGenRandom` client IDs.

## v26.12.07

### Performance & Sync
- **Server (`server/`):** enabled `TCP_NODELAY`, disabled `perMessageDeflate`, used single-pass JSON serialization in `Session.broadcast()`, removed synchronous JSON logging from the op hot path, and added `server/test/latency_bench.js`.
- **Client (`client/engine/flim_engine.c`):** tightened polling, settle, and lock-release timers for lower perceived sync latency.

### Auto-Updater & Releases
- Added built-in GitHub Releases auto-updater (`flim_updater`) with PE validation, atomic swap, and rollback, plus automated Windows build and GitHub Release publishing on `v*` tags.
