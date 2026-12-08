<p align="center">
  <img src="assets/flcoop-logo.png" alt="flcoop" width="320" />
</p>

# flcoop

**Real-time multiplayer for FL Studio 2025.** Two or more people each run their own FL Studio, with their
own windows, zoom and selection, while the song itself (knobs, plugins, channels, notes, playlist, mixer,
samples) is kept in sync over the internet. It works a bit like [Drawpile](https://drawpile.net/), but for FL.

> 🚧 **Still missing features.** A few things don't sync yet, such as samples inside Kontakt and
> other people's selection. See [What's synced](#whats-synced) for the full list.

> ⚠️ **Unofficial and experimental.** flcoop is not made by, affiliated with or endorsed by Image-Line.
> It works by running extra code inside FL Studio's process, and it only supports **specific FL builds**
> (see [Requirements](#requirements)). It can crash FL, so save often. flcoop never overwrites your
> original `.flp` files (see [Sessions](#sessions)).

---

## Self-Hosted Only (Local Host + Automatic Tunnel)

**`flcoop`** (**`Offrain-code/flcoop`**, independent fork based on `fckwader/flim`) is **100% self-hosted** — there is no public server, **no 15-minute time limit**, and **no cooldown**.

1. Both participants need **FL Studio 2025, build 25.2.3.5171** (Help > About) on Windows 10/11. Different
   build? See [Other FL Studio builds](#other-fl-studio-builds).
2. Download the binaries (`flcoop.exe`, `flcoop_engine.dll`, `flcoop-server.exe`) from the [latest release](../../releases/latest)
   into the same folder and run **`flcoop.exe`**. On first launch, it checks for updates (verified via `SHA256SUMS.txt`)
   and asks for your FL Studio folder and display name.
3. **One-click Local Host:** click **Host** in the floating HUD and leave **Host Local** checked. `flcoop`
   automatically starts `flcoop-server` bound to `127.0.0.1` on a free ephemeral port with a random server password,
   opens an encrypted Cloudflare tunnel (`cloudflared`, downloaded automatically if absent), and gives you a
   ready-to-share **`https://...` session link** + password — or generate a **one-time 6-character invite code**
   in the `STATUS` tab so guests can join without typing the room password.
4. **Guests join:** click **Connect**, paste the link (or short invite code), and click **Connect**. Your FL
   loads a safe copy of the host's project and syncs in real time.

Want to run a dedicated server on a VPS or LAN machine instead? See [Server](#server) below.

---

## Floating HUD (C++ + Dear ImGui DX11) & Coop Tools

`flcoop` renders a monochrome, draggable, collapsible floating HUD (ImKit 4.2.0-inspired Modern UI) in its own
DX11 `WS_POPUP` window (zero hooks into FL Studio's renderer). Toggle between the compact bar and the full
5-tab panel anytime with **`Ctrl+Alt+O`** or the **`Expandir` / `Recolher`** button, and drag it by any free
area on the top bar:

- **`STATUS`:** live participant cards with colored initials, real-time ping, lag nudge (`>150 ms`),
  reconnect catch-up summary, missing VST alerts (`E6`), active Claims (`U7`), Sticky Notes list (with a
  `Mostrar pins` toggle), one-time short invites (`S11`), and host controls (`Passar host` / `Remover`, `S10`).
- **`CHAT`:** global room chat with timestamps, author-colored bubbles, and automatic input refocus after `Enter`.
- **`VOTACAO`:** quick timed polls (`30/45/60s` or manual) with live 1-second countdown, clickable horizontal
  progress bars, and optional blind voting (`S2`); results are logged automatically into `HISTORICO`.
- **`HISTORICO`:** automatic read-only session timeline (joins/leaves, grouped edits, project swaps, poll
  results) with Markdown export (`Exportar Markdown`).
- **`CONFIG`:** change your display name, pick any color on a large HSV hue wheel + triangle picker (synced to
  all peers and saved in `flcoop.ini`), and view/remap (`A–Z`) the shortcuts:
  - `Ctrl+Alt+O` — Expand / collapse HUD
  - `Ctrl+Alt+Clique` — Visual ping on the Playlist or Piano Roll grid
  - `Ctrl+Alt+T` — Ephemeral Cursor Chat bubble (~5.5 s)
  - `Ctrl+Alt+K` — Claim current Pattern / 4-bar block (with automatic contention queue)
  - `Ctrl+Alt+N` — Semi-transparent Sticky Note pin anchored on the grid (expands on hover with direct `×` delete)

---

## Security Hardening

- **Auto-updater integrity:** `flcoop.exe` verifies downloaded binaries against `SHA256SUMS.txt` from GitHub
  Releases before swapping files (with automatic rollback on failure).
- **Local Host isolation:** integrated local server binds strictly to `127.0.0.1` on an ephemeral free port
  with a random per-session `FLIM_PASSWORD`, and sets `FLIM_TRUST_PROXY=cloudflare` only for its own tunnel.
- **Native TLS support:** `flcoop-server` supports direct HTTPS/WSS when `FLIM_TLS_CERT` and `FLIM_TLS_KEY` are
  configured, and logs a warning on startup if bound to a non-loopback address without TLS or a trusted proxy.
- **Anti-spoofing `clientIp`:** proxy headers (`fly-client-ip`, `cf-connecting-ip`) are ignored by default and
  require explicit opt-in via `FLIM_TRUST_PROXY=fly|cloudflare` from a loopback/private proxy socket.
- **Salted `scrypt` passwords & HMAC owner key:** room passwords are hashed with `crypto.scryptSync` + a
  random 16-byte per-session salt (`timingSafeEqual`); `OWNER_KEY` uses per-process HMAC-SHA256.
- **Cryptographic client IDs:** client IDs are generated with 128-bit `BCryptGenRandom` (`fl-<32hex>`) instead
  of `rand()`.
- **Leader grace period:** 20-second reconnect window protected by a 256-bit `resume` token rotated on handover.

---

## How it works

```
 you                                    server                           friend
┌──────────────────────────┐        ┌────────────────┐        ┌──────────────────────────┐
│ flcoop.exe starts FL and │   ws   │ flcoop-server  │   ws   │ flcoop.exe starts FL and │
│ loads flcoop_engine.dll  │◄──────►│ orders edits   │◄──────►│ loads flcoop_engine.dll  │
│ into it                  │        │ hands out      │        │ into it                  │
│  - notices your edits    │        │ edit locks     │        │  - applies your edits    │
│  - applies theirs        │        │ (Node.js)      │        │  - sends theirs          │
└──────────────────────────┘        └────────────────┘        └──────────────────────────┘
```

- **`flcoop.exe`** (the launcher) starts your normal FL Studio and loads the flcoop engine into it. Nothing in
  your FL Studio installation is modified on disk.
- **`flcoop_engine.dll`** (the engine) runs inside FL. It watches for local edits, sends them to the server,
  and applies everyone else's edits through FL's own internal functions, so FL's UI stays consistent.
  It renders the floating **flcoop HUD** with **Connect** and **Host** controls.
- **`flcoop-server`** is a small WebSocket relay. It puts edits in one order for everyone and gives out locks,
  so two people can't edit the same pattern or knob at the same moment. One person (or a server
  somewhere) runs it, and everyone connects to it.

### What's synced
| Synced | Not yet |
|---|---|
| Tempo, main volume, main pitch, shuffle | Samples inside plugins that store them compressed or encrypted (Kontakt, ...) |
| Channel volume / pan / on-off / mixer routing | Showing other people's selection inside an editor |
| Every plugin parameter (generators and effects) | |
| Full plugin state (presets, wavetables, ...) | |
| Mixer volume / pan / stereo separation / mute | |
| Mixer track names, colors and routing (sends on/off and send levels) | |
| Adding, deleting and reordering channels; channel names and colors | |
| Adding, replacing and removing mixer effects | |
| Notes in every pattern; pattern names, colors and length (so new patterns too) | |
| Inserting, cloning, deleting and splitting patterns (later patterns move along) | |
| Playlist clips; playlist track names and colors | |
| Playlist markers (including time signature markers); the project's time signature | |
| Time signatures of single patterns (pattern menu) and piano roll markers | |
| Automation clips | |
| Sample files used by channels, audio clips and plugins like FPC (see [Samples](#samples)) | |
| Opening or loading a project (the leader's project is sent to everyone) | |
| Which window everyone is working in, and where their mouse is in the piano roll and playlist (see [Who's where](#whos-where)) | |

**Locks:** while you turn a knob, edit one instrument's notes in a pattern or edit a playlist track,
that part is yours. Locks are small, so two people rarely collide: every knob (including every plugin
parameter) is locked on its own, a pattern's notes per channel (you on the kick, your friend on the hats
of the same pattern is fine), and the playlist per track. A whole plugin is only locked while its preset
or state changes. If someone else touches your part at the same time, their change is undone and FL's
hint bar shows *"Channel 2 in pattern 3 is being edited by Alex"*. Locks are released shortly after you
stop (about 0.6 s for a knob, 1 s for notes and playlist tracks).
Names, colors, routing, markers and the time signature have no locks; if two people change the same
one at the same moment, the leader's change wins.

**Lock or Merge for notes:** whoever hosts picks how notes behave when two people edit the *same*
instrument in the same pattern at once (the **(i)** next to the choice in the Host dialog explains it):
- **Merge** (default): both people's notes are kept and combined, nothing is undone. Merge is
  [cashflowbeatz](https://github.com/cashflowbeatz)'s note merging (a CRDT, `client/common/flim_notes_crdt.h`).
- **Lock**: one person at a time, as above.

**Fast changes:** when you scroll a knob or the tempo quickly (130 → 131 → … → 140), flim sends the
latest value instead of every step, and the receiving side skips steps that are already outdated.

### Who's where
The status next to the Connect button shows the window each other person last clicked or typed in,
e.g. `Connected to flim.example.com · leader · 2 people · Alex: Piano roll - Kick · Pattern 3`.
Hover over it to see everyone in FL's hint bar.

When someone's mouse is over the piano roll or the playlist, you see a small arrow with their name at
the same spot in yours (the same note and bar, whatever your zoom or scroll), as long as you are looking
at the same pattern or arrangement. The arrows can't be clicked and never get in your way.

**What others just changed glows in their color** and fades out over 1.5 seconds: notes they added or
changed in the piano roll, clips in the playlist, and for knobs the window the knob is in (the plugin or
effect window if it's open, otherwise the channel rack or the mixer). Exact knobs can't be outlined:
FL draws its mixer and channel rack as one picture, and plugin windows are a closed box to FL.

---

## Requirements

- **Client:** Windows 10 or 11 (64-bit) and **FL Studio 2025, build 25.2.3.5171** (Help → About).
  Have a different build? See [Other FL Studio builds](#other-fl-studio-builds).
- **Server:** any machine with Node.js 20 or newer (Windows, Linux or macOS) that everyone can reach.

---

## Quick start

### Client
1. Download `flcoop.exe`, `flcoop_engine.dll`, and `flcoop-server.exe` from [Releases](../../releases) into the
   same folder.
2. Double-click **`flcoop.exe`**. The first time, it asks for:
   - your **FL Studio 2025 folder** (the one that contains `FL64.exe`, usually
     `C:\Program Files (x86)\Image-Line\FL Studio 2025`). It is checked right away.
   - a **name** that the others will see (letters, digits, spaces, `- _ .`, up to 24 characters).
3. FL Studio opens with the floating **flcoop HUD** (draggable by the top bar, collapsible, and expandable via
   `Ctrl+Alt+O` or `Expandir`).
4. **To start a session**, click **Host** (with **Host Local** enabled for automatic local server +
   Cloudflare tunnel, or enter your own self-hosted server address), pick **Merge** or **Lock** for notes,
   and click **Host**. Send the generated session link + password (or a 6-char one-time invite code from
   the `STATUS` tab) to your collaborators.
5. **To join**, click **Connect**, paste the session link (or short invite code) and password if needed.
6. Make music together. Click **Disconnect** to leave.

### Server
For automatic hosting on your own PC, you don't need to run anything manually — just keep `flcoop-server.exe`
next to `flcoop.exe` and use **Host Local**. To run a dedicated server manually:
```bash
git clone https://github.com/Offrain-code/flcoop.git
cd flcoop/server
npm install
npm run build
npm start
```
The server listens on port **8080**. Whoever hosts enters its address in the Host dialog:
- **Same network:** `ws://<your-LAN-IP>:8080`, e.g. `ws://192.168.1.20:8080`.
- **Over the internet (recommended):** enable native TLS (`FLIM_TLS_CERT` + `FLIM_TLS_KEY`) or place the
  server behind a TLS reverse proxy (Cloudflare Tunnel, Caddy, nginx) with `FLIM_TRUST_PROXY` and connect
  over `wss://`.
- **Just testing on one PC:** `localhost:8080`.

---

## Using flcoop

### Sessions
- Every self-hosted server holds **one session (`01`)** with **no time limit** and **no cooldown**.
- Whoever **hosts** a session is its **leader** (and can hand over leadership to another member or remove
  a member from the `STATUS` tab).
- Anyone who joins later is a **member** and gets the leader's current project. It is saved as a copy, e.g.
  `Documents\flim\MySong_flim_1012_2130.flp`, and opened automatically.
- When the leader opens another project, it is sent to everyone. Your original `.flp` files are never
  saved over: flim always works on `*_flim_MMDD_hhmm.flp` copies.
- If the leader disconnects briefly, a **20-second grace period** keeps the session alive so the leader can
  automatically reclaim leadership via `resume` token. If the leader leaves permanently, the session ends and
  members keep their copy of the project.

### Samples
The samples your channels, audio clips and sample-based plugins use are sent along automatically,
both when the leader's project is sent and when someone loads a new sample during the session.
- Each file is uploaded to the server **once per session**; the others download only the files they don't already
  have, into `Documents\flim\samples\`, and their copy of the project points at those files.
- While that happens, the toolbar status shows *"Uploading samples: 12.3 / 40.0 MB"* (or *Downloading*).
  Your other edits wait until the upload is done, so they arrive in the right order.
- **If more than 50 MB would have to be uploaded at once, flim asks first** and shows the exact amount,
  e.g. *"Sending them uploads 60.6 MB (63,504,132 bytes). Send them now?"*. **No** leaves those samples
  out (they will be missing for the others) and flim won't ask about them again until FL restarts.
- Samples in FL's factory content are never sent: every FL installation has them.
- Samples on someone else's network share (`\\PC\share\...`) are always downloaded like the rest:
  your flim never connects to a network location named by another person.
- Samples inside plugin states are found too: in FPC (and other newer Image-Line plugins that store
  them the same way), and as plain file paths in any other plugin's state. For the latter, the
  receiving copy points at a link to the downloaded file under `Documents\flim\samples\`, named to
  keep the plugin's data valid. Plugins that compress or encrypt their state (Kontakt, ...) aren't covered.

### Server addresses
| You type | Means |
|---|---|
| `localhost:8080` | a server on your own PC (plain `ws://`) |
| `ws://192.168.1.20:8080` | a server elsewhere on your LAN |
| `ws://203.0.113.7:8080` | a server over the internet, unencrypted |
| `wss://flim.example.com` | a server behind HTTPS (encrypted, port 443) |
| `flim.example.com` | same thing: a bare host name means `wss://`, port 443 |

### Rooms (by cashflowbeatz)
**Rooms is entirely [cashflowbeatz](https://github.com/cashflowbeatz)'s work**: the flimrooms app, its
design, its relay and the flim engine it runs are all his. flim only adds the **Rooms** button that opens it.

flimrooms is a separate Windows app: create or join a room with your name and an 8-digit code. It
starts its own FL Studio with its own flim and connects through cashflowbeatz's relay (on Cloudflare),
so the projects and samples of Rooms sessions go through his server, not yours.
Rooms sessions and Host / Connect sessions don't mix.

Since flimrooms 0.2.25, samples can go **directly between the people in a room** (an encrypted
peer-to-peer connection) instead of being downloaded from his server. Each new sample is still
uploaded to his server once, as a backup for late joiners and networks where a direct connection
fails. Everyone in the room needs 0.2.25 for this. Closing the flimrooms window keeps it running in
the background while its FL Studio is open (so it can keep sending files); open it again to get the
window back.

- Download `flim-rooms-<version>-win64.exe` from the [latest release](../../releases/latest) (a
  separate download from `flim-client-win64.zip`). It's a portable app: no installer.
- Put it in a `rooms` folder next to `flim.exe`, next to `flim.exe` itself, or leave it in your
  Downloads folder, and the **Rooms** button finds it. Otherwise the button asks where it is (once) or
  takes you to the download.
- Rooms is experimental. Questions and bugs about it go to cashflowbeatz.

### Changing your settings
Run `flim.exe --setup` to change your FL folder or name. You can also change your name in the
Connect and Host dialogs.

### Where flim keeps things
| What | Where |
|---|---|
| Settings (FL folder, name, last session link and host server, password if "Remember" is ticked) | `%APPDATA%\flim\flim.ini`. Passwords are encrypted for your Windows user (DPAPI). |
| Log (attach it to bug reports) | `%TEMP%\flim_engine.log` |
| Project copies received from the leader | `Documents\flim\` |
| Samples received from others (safe to delete when no session is running) | `Documents\flim\samples\` |

---

## Server details

See [`server/README.md`](server/README.md) for the protocol and options.

- **Session:** self-hosted mode holds one session (`01`), with no time limit and no cooldown. Whoever hosts
  picks its password (hashed with salted `scrypt`); joining needs the session link + password or a one-time
  6-character invite code.
- **Server password:** set `FLIM_PASSWORD` and only someone who knows it can host (Ctrl+click
  **Host** to enter it). Without it, anyone who knows the address can host. Wrong passwords are
  rejected after a second; 8 wrong ones from one IP in 10 minutes block that IP for the rest of the
  10 minutes.
- **Limits:** 8 people per session, 12 connections per IP, and a cap on messages per second per
  connection.
- **Port & host:** listens on `0.0.0.0:8080` by default; set `PORT` and `FLIM_HOST` (e.g. `127.0.0.1`) to
  override.
- **Encryption & Proxy IP trust:** set `FLIM_TLS_CERT` and `FLIM_TLS_KEY` for native `https`/`wss`, or run
  behind a TLS reverse proxy (Cloudflare Tunnel, Caddy, nginx) and set `FLIM_TRUST_PROXY=cloudflare` or
  `FLIM_TRUST_PROXY=fly` so rate-limiting reads the real client IP without accepting forged headers.
  The proxy must pass HTTP requests too (sample files use `/blob/...` on the same port) and allow large
  request bodies.
- **Sample store:** sample files are kept on the server's disk under their SHA-256, in a folder per
  session under `FLIM_BLOB_DIR` (default: the system temp folder), deleted when the session ends.
  `FLIM_BLOB_SESSION_MAX` caps one session (default 2500 MB; its least recently used files go first),
  `FLIM_BLOB_STORE_MAX` all of them together (default 5 GB; uploads are refused above it) and
  `FLIM_BLOB_FILE_MAX` a single file (default 2000 MB).
- **Docker:** a `Dockerfile` is included:
  ```bash
  docker build -t flcoop-server server
  docker run -p 8080:8080 -e FLIM_PASSWORD=pick-a-password flcoop-server
  ```
- **Health check:** `GET /health` answers `flcoop-server ok`.
- Sessions live in memory only. Restarting the server ends all sessions; run a single instance.

---

## Building the client from source

Requires **Visual Studio 2022 Build Tools** (the "Desktop development with C++" workload).
```bat
cd client
build.bat
```
`build.bat` writes `flcoop.exe` and `flcoop_engine.dll` to `client\out\`. If your Build Tools are not in the
default location, change `VCVARS` at the top of `build.bat`. The engine combines C (`flim_engine.c`) with
C++ + Dear ImGui DX11 (`flim_imgui.cpp`), linked statically against Windows system libraries (`winhttp`,
`d3d11`, `dxgi`, `bcrypt`).

### Developer shortcuts
These environment variables are read by the engine and skip the Connect / Host dialogs:

| Variable | Effect |
|---|---|
| `FLIM_AUTOCONNECT=<session link>` | join at startup (with `FLIM_PASSWORD=<session password>`) |
| `FLIM_HOST=1` | `FLIM_AUTOCONNECT` is a server address to host on instead (`FLIM_OWNER_KEY=<key>`: the server's password, or the owner key = slot `00` on a public server) |
| `FLIM_NAME=<name>` | override the name from `flcoop.ini` (e.g. to run two FLs on one PC) |
| `FLIM_SAMPLE_NOLOCAL=1` | never use a local copy of a received sample, always download it (to test sample transfer on one PC) |

`client\restart_test.ps1 [-Url localhost:8080] [-OwnerKey <server password>] [-Slot 01] [-Password test]`
closes all FL instances, rebuilds, and starts two of them: "A" hosts, "B" joins session `-Slot`.
Handy for testing sync on one machine with a local server (`npm start` in `server/`).

---

## Repository layout
```
client/                 the FL side (C / C++ + Dear ImGui DX11, Win32)
  launcher/flim.c       flcoop.exe: SHA-256 auto-updater, setup window, starts FL, loads the engine
  engine/flim_engine.c  the engine: edit detection, applying edits, locks, pattern ops, sample transfer,
                        networking, 60 FPS grid overlays (cursors, pings, cursor chat, sticky notes)
  engine/flim_imgui.cpp floating monochrome DX11 Dear ImGui HUD (STATUS, CHAT, VOTACAO, HISTORICO,
                        CONFIG)
  engine/flim_local_host.h integrated local server + automatic cloudflared tunnel manager
  common/               settings (flcoop.ini), dark Win32 dialogs, version & resource IDs;
                        flim_notes_crdt.h = note merging, by cashflowbeatz
  third_party/imgui/    Dear ImGui (Win32 + DX11 backends)
  build.bat             build script (MSVC)
  restart_test.ps1      dev loop: rebuild and start two connected FLs
  dev/                  reverse-engineering and test tools (not built or shipped)
server/                 flcoop-server (Node.js + TypeScript, WebSocket + HTTP/HTTPS)
  src/                  server.ts (TLS, proxy IP trust, limits), session.ts (ordering, locks, salted scrypt,
                        coop state: chat, polls, history, claims, sticky notes, invites, handover/kick),
                        protocol.ts, blobs.ts (sample file store)
  test/                 slots_test.js, coop_test.js, latency_bench.js
  Dockerfile            container image
```

## Troubleshooting
- **"This FL Studio is version X. flcoop supports these builds: ..."**: your FL build isn't supported yet.
  See [Other FL Studio builds](#other-fl-studio-builds).
- **"Can't connect: server not found"** or **"nothing answers at that address"**: check the address, that
  the server is running, and (over the internet) that the port is forwarded.
- **"Can't connect: secure connection failed"**: you typed a bare host name or `wss://`, but the server
  speaks plain WebSocket. Use `ws://host:8080`.
- **"Can't connect: not a flim server (HTTP …)"**: something answered at that address, but it isn't
  flim-server.
- **"Wrong session password"** / **"Session not found"**: ask the host for the link and password again;
  the session may have ended (host left, or 5 minutes without activity).
- **"All sessions are in use"**: the server's session(s) are taken. Try again later.
- **"Server password needed"**: the server has `FLIM_PASSWORD` set. Ctrl+click **Host** and enter it.
- **"Everyone in a session needs the same FL Studio build"**: the host's FL build differs from yours.
  See [Other FL Studio builds](#other-fl-studio-builds).
- **Something didn't sync or FL crashed**: please open an issue and attach `%TEMP%\flcoop_engine.log`.

---

## Other FL Studio builds

flim calls FL Studio's internal functions, and where those sit inside FL changes with every FL
update. So flim keeps a table for each FL build it knows. Check yours under **Help → About**.

| Build | Status |
|---|---|
| **25.2.3.5171** | The main build. Everything is tested on it. |
| **25.1.6.4997** | Works: the automated feature test passes, as on 25.2.3.5171 (knobs, mixer, channels and their order, plugins, patterns and pattern operations, notes, playlist clips, markers, time signatures, sample transfer). |

**Everyone in a session needs the same build.** FL Studio can't safely load projects and plugin
states from a newer FL, and both travel in a session. So if the host's build differs from yours,
flim doesn't load the host's project: it tells you and leaves the session.

**Your build isn't listed?** `flcoop.exe` tells you when it starts. If you start FL anyway, flcoop stays
off and FL runs as usual: nothing breaks, it just doesn't sync. What you can do:
1. **Ask for it:** [open an issue](../../issues) with your exact build number (Help → About). Adding
   a build means mapping flim's table onto it and testing it, which is mostly automated.
2. **Add it yourself:** the tools in `client/dev/` map the table from 25.2.3.5171 onto another build
   and test the result. See "Adding an FL build" in [client/dev/README.md](client/dev/README.md).
3. **Use 25.2.3.5171** if you have it installed.

---

## Credits

- **[cashflowbeatz](https://github.com/cashflowbeatz)**: **Rooms** (the flimrooms app, its relay and
  its flim engine, all his) and the **note merging** behind the host's *Merge* option
  (`client/common/flim_notes_crdt.h`, used unchanged). Both come from his
  [pull request #1](../../pull/1). His [pull request #2](../../pull/2) brought flimrooms 0.2.24 and
  0.2.25 (direct sample transfers) and two fixes we applied to flim's own engine: edits that change
  notes in 8 or more patterns at once are no longer dropped, and samples on another person's network
  share are downloaded instead of opened. Thank you!

---

*FL Studio is a trademark of Image-Line. This project contains no FL Studio code or files. It only talks
to an FL Studio installation that you already have.*
