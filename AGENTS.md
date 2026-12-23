# Project rules

This is Matthew's personal home audio project. Keep solutions small, understandable,
and useful for this setup. Do not add infrastructure for hypothetical deployments.

- **Never use WSL.** Build Windows code on Windows. All Linux builds, tests, and
  investigation run on the Raspberry Pi over SSH. Do not introduce a WSL fallback.
- **Backward compatibility is never required.** Change APIs, protocols, configuration,
  and tooling directly when needed. Do not maintain old switches, schemas, aliases,
  or compatibility layers. Update both endpoints together when necessary. Restoring
  a saved version does not require mixed-version interoperability.
- Maintain one user-facing CLI, `./mpcna.ps1`, backed by the `mpcna` package. Add
  commands to that package instead of adding one-off management scripts.
- Use explicit saved versions: `build` prepares a numbered version, `versions`
  lists them newest first, and `deploy N` installs exactly N without building.
  Numbers are permanent. There is no rollback command or implicit version choice;
  automatic restoration after a failed installation is still required.
- Preserve working playback. Builds and ordinary tests must not restart the regular
  Pi service, open its HDMI device, change renderer registration, or control the
  user's MPC-BE. Activation checks for busy playback before replacing anything.
- Linux installation uses an interactive SSH terminal for sudo. Never collect,
  store, log, or pipe a sudo password. Ordinary SSH operations are unprivileged.
- Keep the audio thread's fixed buffers, allocation discipline, scheduling, byte
  accounting, and synchronization intact. Changes to these need focused validation.
- Use modern C++20 where appropriate. Format all tracked C/C++ sources, including
  vendored BaseClasses, with the root `.clang-format`; use `./mpcna.ps1 format`.
  Preserve copyright notices and provenance. Reference checkouts and build output
  are excluded.
- Keep the five generated WAV fixtures under `tests/media/` in Git LFS. The two
  M2TS clips are downloaded locally for integrity tests. Never commit them.
  Preserve size and SHA-256 checks for all seven fixtures. Do not replace real
  hardware acceptance with simulated-output results or infer AVR lock from CRCs.
- Use the README for the current workflow and docs/ for detailed historical evidence.
- For Denon Telnet commands and protocol timing, consult
  `H:\Documents\Life\Misc Instructions\Denon AVR-X4800H\*.xlsx`.
