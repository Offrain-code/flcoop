# flcoop-server

100% self-hosted WebSocket + HTTP relay for [flcoop](../README.md). Runs **one session (`01`)** per
server instance with no time limit, no cooldown, and no idle disconnect.

## What it does
- Orders every musical edit (`op`) and relays it to peers, with an in-memory ring buffer (1,000 ops /
  16 MB cap) for fast reconnect without reloading `.flp`.
- Arbitrates fine-grained **locks** (30 s TTL safety sweep) and **Unified Locked Zones**
  (`pl_range`, `pl_rect`, `pat` — enforced server-side with `zone_locked` / `zone_conflict` / `zone_limit`).
- Manages collaborative room state: global chat, timed/blind polls, sticky notes, checklist (`todos`),
  missing VST reports, activity history + Markdown export, one-time 6-char invites, host handover,
  checkpoints (`v01`, `v02`, ...), optional Sync Play relay, and optional disk persistence (`FLIM_PERSIST_DIR`).
- Stores sample files and gzipped `.flp` snapshots content-addressed by SHA-256 over HTTP (`/blob/<sha256>`,
  `/blobs/missing`), deleted automatically when the session ends.

## Security & Limits
- Salted `scrypt` session passwords + per-process HMAC-SHA256 `FLIM_PASSWORD` verification.
- Optional native TLS (`FLIM_TLS_CERT` + `FLIM_TLS_KEY`) and opt-in Cloudflare proxy IP trust (`FLIM_TRUST_PROXY=cloudflare`).
- 8 participants per session, 12 WebSockets per IP (`FLIM_MAX_CONNS_PER_IP`), 32 KB pre-session frame cap,
  8 wrong passwords per IP per 10 min, and 2-tier rate limiting (excess `cur` cursor updates are dropped silently).

## Environment Variables
| Variable | Default | Purpose |
|---|---|---|
| `PORT` | `8080` | Listen port |
| `FLIM_HOST` | `0.0.0.0` | Bind address (`127.0.0.1` in Local Host mode) |
| `FLIM_PASSWORD` | *(unset)* | Optional server password required to host a session |
| `FLIM_TLS_CERT` / `FLIM_TLS_KEY` | *(unset)* | Enable native HTTPS/WSS |
| `FLIM_TRUST_PROXY` | *(unset)* | Set `cloudflare` when running behind `cloudflared` on loopback |
| `FLIM_LEADER_GRACE_MS` | `45000` | Host disconnect grace period before auto-promoting the longest-connected peer |
| `FLIM_PERSIST_DIR` | *(unset)* | Optional folder to persist chat, history, notes, todos, checkpoints & `.flp.gz` across restarts |
| `FLIM_STRICT_VERSION` | `0` | Set `1` to refuse members whose client version differs from the host |
| `FLIM_BLOB_DIR` | `<tmp>/flcoop-blobs-<pid>` | Temporary per-session sample/blob directory |
| `FLIM_BLOB_SESSION_MAX` / `FLIM_BLOB_STORE_MAX` / `FLIM_BLOB_FILE_MAX` | `2500 MB` / `5 GB` / `2000 MB` | Disk caps for the blob store |

## Run Locally & Test
Requires Node.js 20+.
```bash
npm ci
npm run build
npm start          # http://localhost:8080/health -> flcoop-server ok
npm test           # builds TypeScript + runs full integration test suite
```

## Docker
```bash
docker build -t flcoop-server .
docker run -p 8080:8080 -e FLIM_PASSWORD=pick-a-password flcoop-server
```
