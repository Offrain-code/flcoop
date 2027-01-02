# client/tools: reverse-engineering, probe and E2E test tools

Not part of the `flcoop` build (`build.bat` ignores this folder) and never shipped. These tools map
`FLEngine_x64.dll` addresses across FL Studio builds (`k_flBuilds` in `client/engine/flim_engine.c`)
and run live two-FL integration/stress tests.

Python 3 dependencies for RE tools: `python -m pip install --user capstone pefile numpy`.

## Layout

| Path | What |
|---|---|
| `re/flre.py` | Static analysis of `FLEngine_x64.dll` (`dis`, `near`, `resolve`, `callers`, `xrefs`, `meth`, `strs`). Override DLL path with `FLCOOP_FL_DLL`. |
| `re/sigscan.py` | Statically maps `k_flBuilds` addresses & struct offsets (`--offsets`) from one FL build to another. |
| `re/flp.py`, `re/tlv.py`, `re/paths.py`, `re/survey.py` | Parse FLP/`.fst` events, Image-Line TLV plugin chunks, and embedded sample paths. |
| `probe/probe.c`, `probe/build.bat` | **Dev-only** DLL injected into a local test FL (`\\.\pipe\flimprobe_<pid>`). |
| `probe/fl.py`, `probe/mk.py`, `probe/flbuild.py` | Probe Python client, `k_flBuilds` table loader, and two-FL session helpers reading `%TEMP%\flcoop_engine.log`. |
| `e2e/feature_test.py` | Automated two-FL sync test (`params mixer channels patterns song patmarks notedel layout fx reorder clips sample`). |
| `e2e/stress.py` | Two-person concurrent edit & drop stress test (outputs `stress_<label>.json`, gitignored). |
| `e2e/state_diff.py` | Diffs `.fst` channel state before/after an action in FL. |

*(Automated offline unit tests live in `client/tests/` and run in CI.)*

## Adding an FL Build
1. `python client/tools/re/sigscan.py <ref FLEngine_x64.dll> <new FLEngine_x64.dll> client/engine/flim_engine.c --json out.json`
2. `python client/tools/re/sigscan.py --offsets <ref> <new> client/engine/flim_engine.c`
3. Add the row to `k_flBuilds` (`client/engine/flim_engine.c`) and `FLIM_FL_BUILDS` (`client/common/flim_config.h`), then rebuild (`client/build.bat`).
4. Run `client/scripts/restart_test.ps1 -Minimized -FlDir "<FL folder>"`, then `python client/tools/e2e/feature_test.py`.
