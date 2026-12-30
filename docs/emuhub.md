# KytyPS5 local integration, protocol 1

Build the `launcher` target. On Windows `launcher/kyty_hub.exe` sits next to
`kyty_launcher.exe` and shares the portable `Kyty.ini` and `KytyLibrary.sqlite`.
Open the portable launcher once to populate its library. Use the adapter locally
with trusted games only. There is no network listener.

Start one process per request. Write one compact UTF-8 JSON line on stdin
(up to 64 KiB) or pass a JSON file as the single argument. Read newline-delimited
JSON from stdout until EOF; stderr is reserved for diagnostics. Every event echoes
`v:1` and the caller's optional string `id`. Do not shell-interpolate paths.

```json
{"v":1,"id":"gpu","command":"capabilities"}
{"v":1,"id":"games","command":"library"}
{"v":1,"id":"check","command":"check","game":"G:/Games/Example","gpu":-1}
{"v":1,"id":"play","command":"launch","game":"G:/Games/Example","fullscreen":true}
{"v":1,"id":"test","command":"boot","game":"G:/Games/Example","seconds":30}
{"v":1,"id":"browse","command":"saves","title":"PPSA12345"}
{"v":1,"id":"copy","command":"backup","title":"PPSA12345"}
{"v":1,"id":"restore","command":"restore","title":"PPSA12345","snapshot":"ID from saves","confirm":true}
```

- `capabilities` lists commands, runtime directory and Vulkan adapters. `check`
  verifies the game path, boot executable, metadata and device requirements.
  Presentation support and actual game compatibility still require a run.
- `library` returns cached games with absolute paths and session totals in ms.
  `launch` uses emulator defaults plus optional `gpu` (auto = -1), `fullscreen`
  and `shaderValidation`. It does not import every GUI override. Keep the adapter
  alive until `finished`. `check` is followed by `started` (session, PID, log),
  `progress` about once per second and `finished` (outcome, exit code, elapsedMs,
  first presentation, fallback indicators, advice). A short process may finish
  before the first progress tick. `error` or `check` with `ok:false` stops launch.
  Exit status: 0 success, 2 invalid request/preflight or unavailable service,
  3 game failure or missing first presentation during a boot test.
- The adapter and launcher lock the runtime during play and save changes.
  Close manually started emulator processes before restoring. Snapshots under
  `_SaveBackups/<title>` include primary and guest slots and SHA-256 manifests.
  A pre-restore snapshot protects existing slots. Slots absent from a snapshot
  remain untouched. No automatic deletion; monitor disk space. `UNKNOWN`
  can be shared by titles lacking metadata.
- `boot` uses a temporary working directory, outside the live save tree.
  It stops only its own child after 1–600 seconds (default 30). A pass requires
  a successful Vulkan presentation (`presented`) and a guest flip (`guestFlip`)
  without an observed failure. This can still be a splash screen. A bounded stop
  is not a graceful exit.
  `_BootTests/history.jsonl` compares against the preceding result for the same
  game path, GPU selection, time limit, validation and fullscreen flags. Keep
  hardware and game versions consistent when comparing builds.

Run an explicit list with `python tools/boot_matrix.py PATH_TO_HUB PPSA12345 PPSA12346 --seconds 30`.
The matrix returns 1 on a failure, 2 for a pass-to-fail regression. No results
overwrite manual compatibility ratings. To run integration tests, build the
`hub_fixture` and `launcher_services_tests` targets, run the latter and then
`python tests/hub_smoke.py PATH_TO_HUB PATH_TO_FIXTURE` on a supported Vulkan host.
