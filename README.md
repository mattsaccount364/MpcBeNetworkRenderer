# MPC Network Audio

**Send movie audio from MPC-BE to a Raspberry Pi over Ethernet while keeping
video on your PC's usual display.** The Pi sits beside your home theater
receiver (AVR) and feeds it audio over a short HDMI cable.

```text
MPC-BE on Windows ─┬─ video ───────────────► TV, projector or monitor
                   └─ audio over Ethernet ─► Raspberry Pi ── HDMI ──► AVR
```

## Why split the picture and sound?

Maybe your PC drives a projector directly and the receiver sits across the
room. Or your TV handles the picture beautifully but won't pass the original
Dolby TrueHD/Atmos or DTS-HD soundtrack back to the receiver. If you already
have Ethernet near the receiver, the Pi gives the audio a way around the TV
without running another long HDMI cable. Your video renderer, resolution and
refresh rate stay the same.

Select **MPC Network Audio Renderer** in MPC-BE and open a movie as usual.
The PC reads the movie. The Pi needs no access to your media library.
You can pause, seek and resume from the player, and the AVR handles volume
when you pass through an encoded soundtrack.

- **The picture follows the sound.** The Pi reports how much audio it has
  actually played. MPC-BE uses that timing to pace the picture as the two
  machines' clocks drift apart. A fixed delay introduced by the display or
  AVR may still need adjustment in MPC-BE.
- **The Pi buffers audio ahead.** Playback and seeks normally start with two
  seconds queued. The buffer can keep audio playing through a short network
  interruption while the player reconnects.

The Windows components are an x64 DirectShow renderer for MPC-BE and an x86
output plugin for **MediaMonkey 5** music playback. Only the selected player
sends audio. MediaMonkey supplies mono or stereo PCM. MPC-BE can send up to
eight channels of PCM or pass through packaged Dolby and DTS audio unchanged.
Neither path requires transcoding, a custom MPC-BE build, FFmpeg or mpv.

**Tested at home** with MPC-BE 1.9.2 x64, a Raspberry Pi 5 (8 GB), gigabit
Ethernet and a Denon AVR-X4800H. On November 14, 2026, four 20-minute Dolby
Digital Plus episodes and a two-hour TrueHD/Atmos movie played without observed
drops. Pause-time AVR lock, DTS-HD MA recognition on hardware, PCM speaker
routing, measured A/V drift and playback in MediaMonkey still need separate
[hardware checks](docs/validation.md).

## What you need

| Component | Requirements |
| --- | --- |
| Windows PC | 64-bit Windows and MPC-BE x64 for movies. The current Windows deployment also requires a registered **32-bit MediaMonkey 5** installation with a writable `Plugins` directory because it installs both outputs together. |
| Raspberry Pi | Pi 5 running 64-bit Raspberry Pi OS or Debian, with systemd, ALSA and the vc4 HDMI driver. Connect HDMI0 (nearest USB-C power) to the AVR. |
| Display and receiver | The display must be able to show the PC's picture while the AVR selects the Pi's HDMI input. The Pi needs an active HDMI display mode and readable receiver capabilities (EDID/ELD). The AVR must support the formats you pass through. |
| Network | A trusted wired LAN. Use SSH for management and TCP port 48200 for audio and control. The dashboard uses HTTP port 80 by default. Neither the audio service nor the dashboard provides authentication or encryption. Keep both ports private. |

The Denon dashboard controls are optional. If your video also passes through
the AVR, check that your equipment can select video and audio independently.
The software cannot combine two HDMI inputs inside the receiver.

### Build and installation tools

- **Windows** — x64 PowerShell, Python 3.11+ (`py -3`), Git with Git LFS,
  OpenSSH (`ssh` and `scp`), Visual Studio 2026 with MSVC v145 for x64 and x86,
  the Windows SDK and Visual Studio's CMake tools. Install LLVM/clang-format
  for `doctor` and `format`. The native solution is `MpcNetworkAudio.sln`,
  Release | x64.
- **Pi** — `g++` with C++20 support, CMake 3.25+, Ninja, Python 3.12+ and
  ALSA development headers. Use a service account with audio group access,
  SSH key login and permission to use interactive sudo for installation.
  Linux builds and tests run directly on the Pi over SSH. Windows builds
  run on Windows. WSL is never used.

## First setup

Edit the connection details **before building**. The checked-in
[`mpcna.json`](mpcna.json) describes the original home setup. Create an
ignored `mpcna.local.json` in the repository root with your own Pi address,
account, home directory and SSH key path. For example, this configuration
disables Denon control and follows the HDMI capabilities reported by the AVR.

```json
{
  "pi_host": "192.168.1.42",
  "pi_user": "matthew",
  "pi_home": "/home/matthew",
  "identity": "~/.ssh/id_rsa",
  "denon_host": "",
  "hdmi_dtshd_capable": false
}
```

Check that you can log in over SSH from Windows with that key and have
verified the Pi's host key. The CLI uses noninteractive SSH for builds and
checks known hosts. From an x64 PowerShell terminal in this repository, run
`doctor` to check the tools, then build and list saved versions.

```powershell
.\mpcna.ps1 doctor
.\mpcna.ps1 build
.\mpcna.ps1 versions
```

Close both players and deploy the number printed by your build. For example,
if you saved version 4, run the following commands and then
[select the output in your player](#player-setup-and-dashboard).

```powershell
.\mpcna.ps1 deploy 4
.\mpcna.ps1 status
```

`build` tests and saves a **permanently numbered version** without changing
playback. It prints the install command. `versions` lists saved versions newest
first, including the original working baseline and recorded Windows/Pi selections.
Numbers never change or get reused, and listing works with the Pi offline.

`deploy N` installs exactly saved version N; it never builds. A number is required.
Both machines are the default; use `--target windows`, `--target pi`, or `--target all`
to select. Close both MPC-BE and MediaMonkey before changing Windows. The Pi is
checked for idle playback even for a Windows-only change; `--allow-interruption`
explicitly overrides that Pi check, not the player-close requirement. Repeating a
deployment keeps that version selected and skips healthy, unchanged components.

Pi builds upload a verified source archive and run CMake/Ninja/CTest over SSH.
Activation uses interactive SSH: **sudo prompts directly in your Windows terminal**.
There is no separate Pi installation step. Passwords are never captured or saved.
Use a real terminal for activation, not redirected/background input.

The CLI is one standard-library Python package, `mpcna/`; the PowerShell entry point
only launches it. Use `--help` on the CLI or its subcommands.

## Saved versions

The short version number is the one used by the CLI. `VERSION` separately supplies
the product version, currently 0.1.0. Detailed build identities include UTC time,
Git revision, and source hash; manifests also record artifact hashes and checks.
Use `versions --verbose` or `status --verbose` for those diagnostics. You never need
to construct a build identity yourself.

Windows artifacts live under `%LOCALAPPDATA%/MpcNetworkAudio/releases/` and use
per-user COM registration, without administrator access. Pi artifacts live under
`~/.local/share/mpc-network-audio/releases/`; systemd uses the `current` link.
The first build archives the working binaries, settings, and service configuration
as the original baseline. Existing saved builds keep their artifacts unchanged and
receive short numbers in the local catalog.

To return to an older version, run `versions`, choose its number, and use the same
`deploy N` command. There is no rollback command or implicit previous-version
selection. Failed installation automatically attempts to restore the pre-change
installation. If interrupted, inspect `status` and explicitly deploy your chosen
version for all affected components; the default targets both. Restart MPC-BE after
changing the renderer version. Saved versions remain until deliberately removed.
The MediaMonkey DLL is installed in its registered `Plugins` directory and included
in the same numbered release. Restoring an older release without the plugin removes
the managed DLL; unrelated plugins are never overwritten or removed.

`uninstall --target windows|pi|all` removes the selected registration/service while
retaining saved releases. See [deployment details](docs/deployment.md).

## Audio formats and buffering

- MPC-BE: PCM S16, packed S24, S32, and float32; 1–8 channels at HDMI rates from 32–192 kHz.
  PCM is converted/reordered for ALSA HDMI and supports player volume/mute.
- MediaMonkey: signed S16 or packed S24 PCM, mono or stereo, at 32, 44.1, 48, 88.2,
  96, 176.4, or 192 kHz. Ambiguous 32-bit and multichannel formats are rejected;
  no resampling or downmixing is performed. MediaMonkey's actual S24 callback
  representation still needs host verification.
- MPC-BE: packaged Dolby Digital, Dolby Digital Plus, TrueHD, DTS, and DTS-HD. Atmos/DTS:X
  metadata travels unchanged inside the carrier. Control compressed volume on the
  AVR. Playback speed must remain 1.0 and nonzero balance is unsupported.
- Pause/resume, forward/backward seeks, stop/replay, and network recovery.
  Seeking flushes the old generation, inside or outside buffered read-ahead.
- 512 MiB of preallocated read-ahead with no time cap, separate network/playback threads,
  FIFO40 playback scheduling, and locked memory. The player clock follows Pi
  playback timing to account for clock drift. Both TCP connections use `TCP_NODELAY`.
- Read-ahead fills freely below ten seconds, then continues at up to twice playback
  speed to reduce fill-time CPU while retaining the full buffer capacity.
- 1,048,576 fixed packet descriptors use another 40 MiB. Available read-ahead is
  about 87 seconds for maximum-rate PCM or 175 seconds for TrueHD/HBR carriers;
  startup and seeks still use two seconds of preroll.
- A dashboard with codec/header detection, buffers, byte accounting, faults,
  recovery events, scheduling, and downloadable diagnostics.
  Coded channel layouts, sample rate and known source bit depth are separate
  from the IEC61937 carrier. DTS:X/IMAX, DTS-ES, DTS 96/24, Dolby Surround EX and
  TrueHD/DD+ Atmos are identified from positive header evidence. Unknown fields
  stay unknown; DTS-HD descriptor sample rates are labelled as maximums.
- Persistent HDMI diagnostics: per-port disconnect/reconnect counters, kernel
  hotplug notifications, original ALSA failures, and before/event/follow-up EDID
  and ELD evidence for the latest 128 incidents (about 8 MiB on disk).

There is **no backward-compatibility promise**. Update both endpoints together.
Restore an older saved version by deploying its number.

## Player setup and dashboard

In MPC-BE **Options → Audio**, select **MPC Network Audio Renderer**, disable the
secondary renderer, and enable Dolby/DTS passthrough in the decoder as appropriate.
Set the renderer to the Pi address, TCP **48200**, with **verification unchecked**
for normal HDMI playback.

In MediaMonkey 5 **Tools → Options → Player → Output plug-ins**, select
**Network Audio for MediaMonkey** and use its Configure button to set the Pi host
and port. Leave verification unchecked for HDMI. These settings are shared with the
MPC-BE renderer. MediaMonkey volume and mute are supported; balance must be centered.
There is no encoded passthrough or guaranteed gapless playback. Actual MediaMonkey
and HDMI/AVR playback remain unverified until a dedicated maintenance session.

Only one player can own the Pi at a time. Stop/close its stream before switching
players. A disconnected session retains ownership for up to 60 seconds to allow
reconnection; another player receives a busy error. If MediaMonkey's session expires
or cannot resynchronize, playback stops with an error; restart the track. A drained
track alone does not release ownership while the host may still write more audio.

Open the Pi's address in a browser, for example **http://192.168.1.42/**.
Statistics are at `/api/v1/stats`, events at
`/api/v1/events?after=ID`. The dashboard works while the player is closed. FIFO40 and
locked memory describe readiness and can remain enabled while idle.

The channel panels show the encoded stream's named speaker positions separately
from the Denon's active outputs. Both are HTML/CSS diagrams; height channels are
shown in their own band. The Denon panel includes its input format, sound mode,
update age, and an **Open Denon web UI** link to port 11080. Different input and
output layouts are normal for object audio, upmixing and speaker configuration.

The Denon tile above the channel panels controls the main zone. **On** wakes the
main zone, and **Off** turns it off on one click, including during playback. The
buttons are available while the Denon control connection is up. To wake the
receiver from standby, set **Network → Network Control → Always On** on the Denon.

Enter an integer from -79 to +18 dB, adjust by 1 or 5 dB, or mute/unmute. The tile shows the
receiver's current relative dB and absolute scale (50 is -30 dB; 80 is 0 dB),
including half-steps and changes made with the remote. Minimum is displayed as
-infinity: from there +1 selects -79 dB and +5 selects -75 dB. The receiver's
own volume limit applies; a different reported result is shown rather than
claimed as the requested setting. Volume controls require fresh status, an
active control connection, and the main zone on.
If a command's result is uncertain, check the receiver before trying again.

For stereo TV, start the show on **SAT/CBL** and press **Dolby Surround**.
The sound-mode buttons control the Denon's current main-zone input. Selection
is entirely manual. The Pi never switches modes when a file opens or restores
a selection later. Denon's [Personal Memory Plus](https://manuals.denon.com/AVRX4800h/NA/EN/GFNFSYuiedzpst.php)
remembers the last mode per input. Check the highlighted mode when returning
to PCM after a bitstream movie.

| Sound mode | Use |
| --- | --- |
| Auto | Let the Denon decode the signal. Two-channel PCM normally plays in stereo. |
| Dolby Surround | Upmix stereo TV to surround, including heights where applicable. |
| DTS Neural:X | Try the DTS upmixer with the same material. |
| Auro-2D Surround | Upmix using the ear-level speakers without height channels. |
| Stereo | Use the front pair and bass management. Multichannel input is downmixed. |
| Multi Ch Stereo | Play stereo around the room. |

The dashboard highlights the **reported** mode, including changes made with the
remote. Some input formats restrict available modes. Auto may report the resulting
decoder or Stereo. The buttons never change MPC-BE/LAV passthrough. The receiver
can upmix PCM, but it cannot recover an original encoded bitstream from it.

`denon_host` is `192.168.1.9`, `denon_port` is the read-only status API's port 8080,
and `denon_subwoofers` is the user-configured physical count, currently 2. Set the
host to `""` to disable monitoring or the count to `0` if unknown. These settings
are saved in each numbered release's service unit. The observer polls speaker
status every five seconds over port 8080 and uses a separate connection to port
23 for main-zone power, volume, mute and sound mode.
Standby and failed polls remove live highlighting. The shared
**Subwoofers** indicator does not
measure each sub independently; “.1” describes the effects channel, not the number
of physical subwoofers. Ordinary tests use disabled monitoring or a private fake
receiver, never the real Denon.

If both HDMI ports are confirmed disconnected at session start, paced headless
output accepts audio for transport testing. **Output selection stays fixed for that
session:** close/reopen the movie after connecting HDMI, or restart MPC-BE.
Explicit verification always uses simulated output, even with HDMI connected.

Pause keeps ALSA open and sends carrier keepalive. Actual TrueHD/Atmos lock retention
through pause requires a hardware check. Format changes may relock the AVR.

If the switch loses power during a movie, the Pi keeps playing buffered audio.
MPC-BE's picture follows the renderer clock until the last confirmed audio runs
out or the Pi's 60-second session expires, whichever comes first. The picture
then waits for audio. The 60 seconds start when the Pi detects the loss, about
1.5 seconds after the last heartbeat on a silent link. Windows estimates the
stop point from the last Pi reports, so audio still in transit can finish a
little later.

When the network returns, the renderer reconnects automatically. Within the
session it continues from the Pi's accepted byte offset and refills as needed.
After expiry it seeks a seekable movie to the Pi's last playback position. If
the Pi also restarted, the PC's older checkpoint can replay part of the movie.
Stop cancels recovery locally. A disconnected Pi cannot receive the command
and can keep playing until its queue empties or the session expires.

CRCs establish transport accounting, not HDMI electrical integrity or AVR decoding.
The Denon can advertise TrueHD/DD+ but omit DTS-HD while in standby. This setup
uses `"hdmi_dtshd_capable": true` in `mpcna.json` to preserve the complete DTS-HD
stream in that state. Set it to `false` to follow live ELD capability advertising.
The setting is saved with each built Pi service unit; changing it requires a new
numbered build and deployment. Connector, ELD-read and ALSA setup errors still
apply. Powering on HDMI does not switch a session that started headless.
Read-ahead is not end-to-end latency. Injected ppm is test setup, not measured drift.
`heap_events: null` means allocation instrumentation is absent. This trusted-LAN
prototype has no authentication or encryption.

## Investigating a fast picture or audio drift

The renderer automatically records startup timing. If the picture runs ahead
again, note the time and, if convenient, photograph madVR's statistics overlay
with **Ctrl+J** before restarting. The traces survive closing MPC-BE.

```powershell
.\mpcna.ps1 timing
.\mpcna.ps1 timing --verbose
```

Compare the affected start with the previous movie and the successful retry.
The report shows the Windows display mode, player process ID, selected graph
clock and rates relative to elapsed time. **1.000x** means normal speed. Pauses,
seeks, reconnects and stale samples break the comparison. A normal renderer clock
and audio position narrow the search to the video path when the graph uses this
renderer as its clock. These measurements cannot show which video frames appeared
on screen.

The last eight starts per port are stored in
`%LOCALAPPDATA%\MpcNetworkAudio\diagnostics\<port>\timing-*.jsonl`.
Each includes about one sample per second for the first minute and a last
display reading at Stop. No media paths, pictures or audio are recorded.

## Testing and formatting

```powershell
.\mpcna.ps1 test cli
.\mpcna.ps1 test windows
.\mpcna.ps1 test windows --asan
.\mpcna.ps1 test pi
.\mpcna.ps1 test recovery
.\mpcna.ps1 test integrity
.\mpcna.ps1 verify start
.\mpcna.ps1 test dashboard
.\mpcna.ps1 verify stop
.\mpcna.ps1 format
.\mpcna.ps1 format --check
```

Integrity tests use a private MPC-BE and an isolated simulated Pi sink. They compare
real TrueHD/Atmos/DTS-HD MA and PCM bytes, controls, and recovery, and refuse to
change shared registration while your player is open. They do not certify HDMI.
The installed-service load test requires `--production-load`, idle playback, and
**disconnected HDMI**; it is excluded from normal runs.

Git LFS stores the five generated [WAV fixtures](tests/media/README.md). Fetch them
with `git lfs pull --include="tests/media/*.wav"`. On first use, `test integrity`
downloads two additional clips (about 214 MB) into `tests/media/` and checks all
seven files against pinned sizes and SHA-256 hashes. Git ignores the clips.
Ordinary builds and playback need no test media. Captures, reports, source
archives, and build metadata live under ignored `build/`.

`test recovery` uses private Pi receivers with simulated output and the real
renderer/output callbacks. A loopback proxy interrupts traffic for 4, 18 and
66 seconds without closing the sockets. The tests compare the DirectShow clock
with Pi playback while buffered, when the queue empties and at lease expiry.
They also cover socket resets and MediaMonkey recovery without changing
registration or controlling the installed MPC-BE/MediaMonkey processes.
Full Windows/Pi `build` runs these checks before saving a version.

Windows tests also cover lost Run replies, offline Pause, late replies across
Flush/Stop, and stopped endpoint changes. `test windows --asan` additionally runs
the renderer intent and lifetime checks under MSVC AddressSanitizer in an isolated
build directory. These tests do not change player registration or open HDMI.

The dashboard's HDMI history records DRM connector observations separately from
ALSA output faults, including read errors instead of guessing that a cable was
unplugged. Expand an incident for raw snapshots or download the full diagnostics.
An unused disconnected HDMI port at startup is normal. Actual ALSA device loss
stays in an error state: after reconnecting HDMI, close/reopen the player or restart
MPC-BE/MediaMonkey. A fresh session re-evaluates the output; the Pi service need not
be restarted. Temporary network interruptions still reconnect automatically while
the Pi retains the session. MediaMonkey requires a track restart if the Pi service
restarts or its 60-second session lease expires.

The root `.clang-format` is copied from FractalShark. Formatting includes tracked
C/C++ and vendored BaseClasses, excluding reference checkouts and generated files.
Dependency-sensitive Windows/DirectShow include order is explicitly preserved.
The CLI records the formatter version used.

Details: [architecture](docs/architecture.md), [integrity validation](docs/integrity-validation.md),
[recovery evidence](docs/recovery-validation.md). License: GPL-3.0-or-later; retain
[third-party notices](THIRD_PARTY.md).
