<p align="center">
  <img src="assets/flcoop-logo.png" alt="flcoop" width="320" />
</p>

# flcoop

**Real-time multiplayer for FL Studio 2025.** Produce together over the internet while each person uses their own FL Studio window, zoom, and view — knobs, plugins, notes, patterns, mixer tracks, playlist clips, and samples stay in sync automatically.

`flcoop` is an independent, **100% self-hosted** fork of [`fckwader/flim`](https://github.com/fckwader/flim) with no central public server, **no time limits**, and **no cooldowns**.

> **Heads up:** `flcoop` is unofficial and not affiliated with Image-Line. It runs inside your local FL Studio process and never overwrites your original `.flp` files, but since it is experimental, save your projects often.

---

## Quick Start

### 1. Download and launch
1. Download **`flcoop-windows-x64.zip`** from the [latest release](../../releases/latest) and extract it to any folder.
2. Double-click **`flcoop.exe`**.
3. On first launch, choose your **FL Studio 2025 folder** (where `FL64.exe` lives) and pick your **display name**.
4. `flcoop` automatically sets up its built-in FL Studio MIDI bridge and opens FL Studio with the floating **flcoop HUD**.

> **Upgrading from `v26.12.x`?** Version numbers reset to semantic versioning (`v1.0.0`). Download `v1.0.0` manually once from Releases — all future updates (`v1.0.1`, `v1.1.0`, etc.) will update automatically.

### 2. Host a session (one click)
1. Click **Host** on the floating HUD and keep **Host Local** checked.
2. Choose how simultaneous note edits behave:
   - **Merge** *(recommended)* — combines edits from everyone automatically.
   - **Lock** — one person edits a channel's notes in a pattern at a time.
3. Click **Host**. `flcoop` starts your local server and opens a secure Cloudflare tunnel automatically, giving you a ready-to-share **session link + password** (or generate a **6-character one-time invite code** in the Room tab so friends don't need the password).

### 3. Join a session
1. Click **Connect** on the floating HUD.
2. Paste the host's **session link** (and password) — or just paste a **one-time invite code**.
3. Your FL Studio loads a safe copy of the host's project into `Documents\flcoop\` and syncs live.

---

## What's Included

### Floating HUD & Collaboration Tools
Toggle the floating HUD anytime with **`Ctrl+Alt+O`**, open the quick command palette with **`Ctrl+K`**, and drag the bar from any free space on top:

- **Room / Status:** live participant list with custom colors, real-time ping, lag indicator, reconnect catch-up, missing VST warnings, **Unified Locked Zones** (reserve Playlist bar ranges/blocks or Patterns), **Checkpoints** (`v01`, `v02`, ... with full project restore), **Room Checklist**, **Jump / Follow**, one-click **Resync**, one-time invite codes, and host controls (handover or kick).
- **Chat:** global room chat with author colors and timestamps.
- **History:** automatic timeline of joins, grouped edits, checkpoints, and project swaps, with one-click **Markdown** and **`.zip` project export**.
- **Config:** update your display name, pick your accent color, customize shortcuts, toggle **Sync Play** and **Live Jam**, and manage the local sample cache.
- **On-grid collaboration:**
  - `Ctrl+Alt+Click` — Visual ping on the Playlist or Piano Roll.
  - `Ctrl+Alt+T` — Ephemeral Cursor Chat bubble next to your mouse.
  - `Ctrl+Alt+N` — Semi-transparent Sticky Note pinned to the grid (hover to read or delete).
  - Live peer cursors and 1.5 s edit glow showing what collaborators just changed.

### Built-in Official FL Studio MIDI Bridge
`flcoop` injects an in-process virtual MIDI port (`flcoop Bridge`) and installs its companion Python MIDI script automatically — **no loopMIDI, no external drivers, no admin privileges**. This powers reliable transport/tempo sync (**Sync Play**), navigation jumps, hints, **Live Jam** (stream live notes from your hardware MIDI controller to peers without interfering with FL keyboard shortcuts), and a resilient fallback mode if you run a newer FL Studio build.

---

## What's Synced

| Synced | Not yet |
|---|---|
| Tempo, main volume, main pitch, shuffle | Samples stored compressed/encrypted inside plugins (e.g., Kontakt) |
| Optional **Sync Play** (shared play/pause/seek) & **Live Jam** (MIDI controller notes) | Showing another user's editor selection box |
| Channel volume, pan, mute/solo, mixer routing, add/delete/reorder, names & colors | |
| Every generator & effect plugin parameter + full plugin state (presets, wavetables) | |
| Mixer volume, pan, stereo separation, mute, routing/sends, FX slots, names & colors | |
| Notes in every pattern (CRDT Merge or Lock), pattern names, colors, length, insert/clone/delete/split | |
| Playlist clips, automation clips, track names & colors, markers & time signatures | |
| Audio samples (uploaded once per session, deduplicated by SHA-256, downloaded in background) | |
| Loading/swapping projects & restoring checkpoints | |
| Live peer cursors, active window presence, edit glow, pings, cursor chat & sticky notes | |

---

## Requirements & Supported FL Builds

- **Client:** Windows 10 or 11 (64-bit) + **FL Studio 2025**.
- **Server:** Already bundled in the release (`flcoop-server.exe`) for one-click Local Host, or run manually on any Windows/Linux/macOS machine with **Node.js 20+**.

| FL Studio Build (`Help → About`) | Status |
|---|---|
| **25.2.3.5171** | Primary build — full native sync + MIDI bridge |
| **25.1.6.4997** | Supported — full native sync + MIDI bridge |
| **Other FL 2025 builds** | Resilient MIDI-bridge fallback (safe mode; native memory hooks stay off) |

> Everyone in the same room should run the same FL Studio build so `.flp` projects and plugin states load cleanly.

---

## Self-Hosting a Dedicated Server (Optional)

If you prefer hosting on a VPS or LAN machine instead of using one-click **Host Local**:

```bash
git clone https://github.com/Offrain-code/Flcoop.git
cd Flcoop/server
npm ci
npm run build
npm start
```

Or with Docker:

```bash
docker build -t flcoop-server server
docker run -p 8080:8080 -e FLIM_PASSWORD=your-secret-password flcoop-server
```

- **LAN:** enter `ws://<your-LAN-IP>:8080` in the Host dialog.
- **Internet:** enable native TLS (`FLIM_TLS_CERT` + `FLIM_TLS_KEY`) or place the server behind a TLS reverse proxy (Cloudflare Tunnel, Caddy, nginx) and connect via `wss://`.
- See [`server/README.md`](server/README.md) for all environment variables, persistence (`FLIM_PERSIST_DIR`), and security options.

---

## Where flcoop Keeps Files

| Data | Location |
|---|---|
| Settings, display name, color, shortcuts, DPAPI-encrypted password | `%APPDATA%\flcoop\flcoop.ini` |
| Diagnostic log (attach to bug reports) | `%TEMP%\flcoop_engine.log` |
| Safe project copies, checkpoints & Markdown/`.zip` exports | `Documents\flcoop\Projetos\` |
| Downloaded sample cache (cleanable in the Config tab) | `Documents\flcoop\samples\` |

Run `flcoop.exe --setup` anytime to change your FL Studio folder or name.

---

## Security Highlights

- **Verified auto-updates:** `flcoop.exe` checks `SHA256SUMS.txt` and validates executables before applying updates (with automatic rollback on error).
- **Local Host isolation:** the bundled local server binds strictly to `127.0.0.1` on an ephemeral port with a random per-session password.
- **Strong room auth:** session passwords use salted `scrypt` hashing; server passwords use per-process HMAC-SHA256; client IDs use 128-bit cryptographic randomness (`BCryptGenRandom`).
- **Safe sample transfers:** remote network shares (`\\PC\share\...`) are never opened directly; samples are fetched over HTTP by content hash and uploads over 50 MB ask for confirmation first.

---

## Building from Source

Requires **Visual Studio 2022/2026 Build Tools** (*Desktop development with C++*), **Python 3**, and **Node.js 20+**.

```bat
:: Build client (outputs client\out\flcoop.exe and flcoop_engine.dll)
client\build.bat

:: Run MIDI bridge unit tests
python -B -m unittest discover -s client\tests -p "test_*.py" -v

:: Build & test server
cd server && npm ci && npm test
```

### Repository Layout

```text
client/                 Windows native client (C / C++ Dear ImGui DX11 / Python MIDI bridge)
  launcher/             flcoop.exe: setup dialog, SHA-256 auto-updater, MIDI script installer
  engine/               flcoop_engine.dll: FL sync engine, DX11 HUD, WinMM MIDI bridge,
                        Local Host + cloudflared manager, WinHTTP WebSocket & FL build tables
  common/               Config/DPAPI storage, dark dialogs, CRDT note merge, version & resource IDs
  scripts/              Build & dev scripts (gen_midi_script.py, gen_icon.py, restart_test.ps1)
  tests/                Automated unit tests for the MIDI bridge (run in CI) + offline harness
  tools/                Reverse-engineering (re/), live probe (probe/), two-FL E2E & stress (e2e/)
  third_party/imgui/    Dear ImGui (Win32 + DX11 backends)
server/                 Self-hosted Node.js + TypeScript relay (WebSocket + HTTP/HTTPS)
  src/                  server.ts, session.ts, zones.ts, persistence.ts, rate_limit.ts,
                        protocol.ts, blobs.ts, util.ts
  test/                 Integration & regression test suite (`npm test`)
```

---

## Troubleshooting

- **"Can't connect: server not found" / "nothing answers":** check the link and make sure the host's session or server is still running.
- **"Can't connect: secure connection failed":** for plain local/LAN servers, include `ws://` (for example `ws://192.168.1.20:8080`).
- **"Wrong session password" / "Session not found":** ask the host for a fresh session link or one-time invite code.
- **MIDI bridge not active:** check **Options → Enable MIDI output** in FL Studio and confirm `flcoop Bridge` is enabled under MIDI Settings, then restart via `flcoop.exe`.
- **Something didn't sync or FL crashed:** open an issue and attach `%TEMP%\flcoop_engine.log`.

---

## Credits

- **[fckwader/flim](https://github.com/fckwader/flim)** — original FL Studio multiplayer engine and server that `flcoop` forked from.
- **[cashflowbeatz](https://github.com/cashflowbeatz)** — CRDT note merging (`client/common/flim_notes_crdt.h`) powering Merge mode and direct sample transfer improvements.

---

*FL Studio is a trademark of Image-Line. This project contains no FL Studio code or files; it only connects to an FL Studio installation you already own.*
