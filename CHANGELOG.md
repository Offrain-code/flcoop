# Changelog

## v26.12.07

### Performance & Sync
- **Server (`server/`):** enabled `TCP_NODELAY` (`req.socket.setNoDelay(true)`) and disabled `perMessageDeflate` on WebSocket connections.
- **Server (`server/`):** single-pass JSON serialization in `Session.broadcast()` (avoids re-serializing per peer) and removed synchronous `JSON.stringify` logging from the op hot path (use `FLIM_DEBUG=1` for verbose op logs).
- **Server (`server/`):** added local relay latency benchmark (`server/test/latency_bench.js`, p50 `0.279ms` / p99 `0.847ms` across 3 peers).
- **Client (`client/engine/flim_engine.c`):** tightened polling, settle, and lock-release timers for lower perceived sync latency:
  - `POLL_MS`: `30ms` -> `16ms` (~60 Hz)
  - `PARAM_SEND_MS`: `60ms` -> `25ms`
  - `NOTES_SCAN_MS` / `NOTES_SETTLE_MS`: `100ms / 250ms` -> `32ms / 100ms`
  - `CLIPS_SETTLE_MS`: `700ms` -> `550ms`
  - `META_SCAN_MS` / `META_SETTLE_MS`: `150ms / 300ms` -> `60ms / 140ms`
  - `LOCK_IDLE_MS` / `ULOCK_IDLE_MS`: `600ms / 1000ms` -> `350ms / 500ms`

### Auto-Updater & Releases
- **Launcher (`client/launcher/flim.exe`):** added built-in GitHub Releases auto-updater (`flim_updater.h`) using WinHTTP. Checks `Offrain-code/flim` before launching FL Studio, validates PE binaries, performs atomic swap with rollback, and relaunches automatically.
- **CI (`.github/workflows/release.yml`):** automated Windows build (`flim.exe` + `flim_engine.dll`) and GitHub Release publishing on `v*` tags.
