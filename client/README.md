# flcoop client

`flcoop.exe` (launcher + SHA-256 auto-updater + FL Studio MIDI script setup) and
`flcoop_engine.dll` (injected sync engine + DX11 Dear ImGui HUD + official Python MIDI bridge).
See the [main README](../README.md) for usage and features.

## Build
Requires Visual Studio 2022/2026 Build Tools (Desktop development with C++) and Python 3.
```bat
build.bat
```
`build.bat` regenerates `out\flim_midi_script_gen.h` from `launcher\device_flcoop.py`, compiles
Dear ImGui + the HUD + the engine DLL, and outputs `out\flcoop.exe` and `out\flcoop_engine.dll`.
Keep both binaries (and `flcoop-server.exe` for Local Host) in the same folder.

## Directory Layout
| Path | What |
|---|---|
| `launcher/` | `flcoop.exe`: setup dialog, SHA-256 GitHub Releases updater, FL MIDI bridge script installer (`device_flcoop.py`) |
| `engine/` | `flcoop_engine.dll`: FL Studio state sync, locks, zones, samples, WinHTTP WebSocket, DX11 Dear ImGui HUD, Local Host manager, WinMM MIDI bridge |
| `common/` | `%APPDATA%\flcoop\flcoop.ini` config + DPAPI secrets, dark dialog helpers, note CRDT (`flim_notes_crdt.h`), version & resource IDs |
| `third_party/imgui/` | Dear ImGui (Win32 + DX11 backends) |
| `scripts/` | Build & dev helpers: `gen_midi_script.py` (with `--check`), `gen_icon.py`, `restart_test.ps1` |
| `tests/` | Automated unit tests (`test_device_flcoop.py`, run in CI) + `harness/` |
| `tools/` | Reverse-engineering (`re/`), live-FL probe (`probe/`), and two-FL E2E/stress tools (`e2e/`), see [tools/README.md](tools/README.md) |
| `out/` | Gitignored build output (`flcoop.exe`, `flcoop_engine.dll`, generated `flim_midi_script_gen.h`) |

## Running Client Unit Tests
```bash
python -B -m unittest discover -s client/tests -p "test_*.py" -v
```

## FL Build Dependency
Native memory offsets live in `k_flBuilds` inside `engine/flim_fl_builds.h` (`25.2.3.5171` and
`25.1.6.4997`). On unsupported FL builds, `flcoop` falls back to its resilient MIDI-bridge mode
rather than risking invalid memory reads.
