# Deployment from Windows

Use `mpcna.ps1` for all build/install/test operations. Windows builds use the native
Visual Studio solution; Linux builds run on the Raspberry Pi over SSH. No WSL.

## Saved version numbers and the original baseline

The first `build` archives the installed renderer and settings and copies the
installed Pi binary, original unit, and drop-ins into a baseline release. This
changes release metadata only, not registration, service configuration, or playback.
The baseline's managed unit changes only ExecStart to the saved binary through the
stable current link; the original unit is retained too. Unknown original source
metadata is recorded as unknown rather than guessed.

Each new release stores the x64 renderer, x86 MediaMonkey DLL, their testers and
settings locally, and Pi artifacts in the service
user's home. Source archives omit media payloads and ignored reference/build trees.
The Pi checks the upload hash, compiles natively, runs CTest, then stages a checked
binary and unit. No build-only operation runs sudo.

```powershell
.\mpcna.ps1 build
.\mpcna.ps1 versions
.\mpcna.ps1 deploy 4
.\mpcna.ps1 deploy 1
```

The numbers above are examples; choose from your own list. `build` saves a version
and prints its install command. `deploy N` requires a positive saved number and
never builds. `versions` is sorted newest first; numbers remain stable when new
builds appear or artifacts are removed. The original baseline is identified clearly.
Detailed identities remain in manifests and `--verbose` output, not normal commands.
Listing needs no connection to the Pi.

Activation of changed components requires a console. OpenSSH allocates a terminal for sudo, which reads
the password directly. SSH authentication still uses the configured private key
and known-host checks. The CLI never takes a password argument or writes passwords.

## Activation

Close MPC-BE and MediaMonkey. The CLI checks both players and the Pi session before
switching and checks again immediately before activation, including Windows-only
changes. `--allow-interruption` explicitly overrides the Pi idle check but never
the player-close requirement.
The Pi is activated first, so cancelling its password prompt cannot change Windows
registration. The Windows filter is registered under HKCU; the Pi's systemd unit
runs as the configured user with audio-group access, FIFO40/memlock resource limits,
and only the capability needed to bind HTTP port 80. Existing drop-ins are retained.

The receiver must answer its dashboard health check with the intended release ID
within 30 seconds. A failed check restores the previous service. Windows registration
is validated using the saved renderer test executable. The MediaMonkey DLL is
installed in the registered x86 MediaMonkey Plugins directory and validated using
the saved x86 load/ABI tester. Its directory and permissions are checked before
activation. Failed paired installation restores the endpoints already touched,
including the exact pre-change plugin or its absence and pre-change settings.
Neither health check opens HDMI or plays synthetic audio.

Only a DLL whose hash appears in a saved release is treated as managed; a conflicting
unrecognized `out_mpcna.dll` is not overwritten or removed. Deploying a saved version
without the plugin restores its absence. The pre-change plugin checkpoint is retained
if recovery is incomplete. Windows uninstall removes the managed DLL as well as the
renderer registration; saved releases remain unchanged.

Local management and Pi activation have process locks. Small JSON records track
selected versions and unfinished operations. If SSH disappears during an
activation, inspect `status`: an incomplete restoration is not presented as success.
Run `versions`, choose a saved number, and explicitly `deploy N` for all components
affected by the interruption. Successful checks clear the interrupted operation.
A failed recovery retains the original pre-change checkpoint for restoration.
There is no rollback command: selecting an older number uses exactly the same
installation path as selecting a newer one. Repeating `deploy N` keeps N selected
and skips healthy, unchanged components. Saved versions are never garbage collected
automatically. Unknown numbers, missing artifacts, and incomplete target selections
are rejected before changing either endpoint.

`uninstall --target windows|pi|all` removes active registration/service installation;
release artifacts remain available. It also respects the busy-playback check.

## Maintenance checks

Do intentional network outages, receiver power cycles, HDMI reconnects, and service
restarts only during a chosen maintenance session. Capture dashboard events and
statistics before/after. The existing session pins headless/HDMI selection; reopen
the movie after plugging in HDMI. Runtime recovery-policy changes are separate
from this tooling work.

## Tooling validation — November 14, 2026

- Native Windows Release build, renderer loading, packet reconstruction, and
  unresponsive-peer cancellation checks passed after formatting.
- Native Raspberry Pi Release build and all nine CTest suites passed. Management
  failure cases cover registration failure, health-check failure, incomplete
  rollback, sudo cancellation, noninteractive activation, hashes, and busy playback.
- The isolated integrity run `20261114T142008239834Z` passed all 13 software-output
  cases, including PCM, real TrueHD/Atmos, DTS-HD MA, controls, and outages. Report:
  `build/integrity/runs/20261114T142008239834Z/report.json`. This is not hardware
  acceptance, and its report retains `hardware_verified: false`.
- All 110 tracked C/C++ files pass the copied FractalShark style with Visual Studio
  clang-format 22.1.3. Dependency-sensitive include order is preserved explicitly.
- The working Windows/Pi installation was archived before staging. The regular
  service and renderer registration were left selected. Interactive sudo activation
  and an actual service-switch/restore cycle still need a user terminal; no live
  privileged installation was performed during this work.
