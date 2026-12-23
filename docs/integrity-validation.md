# Cable-free audio integrity validation

Run from x64 PowerShell at the repository root:

```powershell
.\mpcna.ps1 test integrity
```

This builds a separate instrumented renderer with Visual Studio's bundled CMake,
uploads a hashed source archive, builds the ARM64 capture executable on the Pi,
and runs real MPC-BE 1.9.2 playback. It uses the existing SSH identity and Pi
address in `build/pi-build.json`, written by the unified CLI from `mpcna.json` and optional
`mpcna.local.json` overrides. No sudo, installation or service restart is required.
The normal run takes roughly 10–15 minutes including build and comparison time.

## What is compared

The test renderer records audio at entry to its transport queue and records every
admitted range with its source sample identity and byte offset. The Pi records
successful simulated output submissions **after** PCM conversion. The Python
oracle independently converts PCM to S32 and compares the complete media bytes.
For bitstreams it compares carrier bytes unchanged and checks supported IEC burst
boundaries. It checks generated PCM silence and IEC pause carriers separately;
keepalives are identified by the playback code, never by searching for matching
patterns and silently stripping them from media.

Each generation must contain an ordered, gap-free prefix of the original input.
Only acknowledged flush/seek/stop operations permit an unplayed tail. Baseline
and network cases require complete input/admission/output equality through EOF.
Old-generation media cannot reappear after a new generation begins. The checker
also rejects corrupted, missing, duplicated and reordered test data in its own
self-tests.

The generated WAVs contain distinct per-channel sequences in S16, packed S24,
S32 and float containers. Maximum-rate PCM is 8 channels at 192 kHz/S32. Real
encoded fixtures are the [Kodi-listed Dolby Helicopter clip](https://kodi.wiki/view/Samples)
and the [FFmpeg DTS-HD MA sample](https://samples.ffmpeg.org/A-codecs/DTS/).
The five WAVs are tracked in Git LFS. The integrity suite downloads missing M2TS
clips into [`tests/media/`](../tests/media/README.md) and reuses them locally.
The clips are excluded from Git. The suite checks all seven sizes and SHA-256
hashes against `tests/integrity_media.json`. It needs no FFmpeg executable or
library. Actual negotiated formats and positive Pi header evidence must identify
TrueHD/Atmos and DTS-HD MA, respectively.

If checkout contains WAV pointers, run `git lfs install --local` and
`git lfs pull --include="tests/media/*.wav"`. To prepare all fixtures before
an offline run, use `py -3 tests/integrity_media.py` from the repository root.
It can regenerate missing WAVs and reports mismatches or unresolved pointers
without overwriting them. The manifest containing local paths stays under
ignored `build/integrity/media/`. Pi source uploads exclude `tests/media/`
because media streams from Windows.

## Scenarios

- Complete PCM, TrueHD/Atmos and DTS-HD MA playback through the real player/filter.
- One real TrueHD pass through the bounded block-digest capture mode used by soak.
- Repeated pause/resume, paused/forward/backward seeks, and stop/play. The short
  DTS fixture uses repeated seeks within its duration.
- Fragmented TCP delivery with seeded jitter, a buffered media stall, media-socket
  reconnection, and disconnection during pause. TCP_NODELAY remains enabled.
- A separately labelled 14-second outage exceeded the ten-second queue capacity
  used for the original recorded validation. With the current 512 MiB allocation,
  starvation depends on the audio actually queued when the outage begins. At most
  one starvation is permitted; media must subsequently resume intact. This case
  tests recovery, not uninterrupted playback; the software capture suite separately
  forces starvation by supplying only a bounded amount of audio.
- An opt-in `--production-load` 60-second maximum-rate PCM load pass uses the **installed** service only when
  idle and both HDMI connectors are confirmed disconnected. It requires headless
  output, FIFO40 and memory locking. Two ordinary-priority CPU workers, bounded
  rotating disk I/O and four HTTP clients run concurrently. When explicitly requested, busy playback or connected HDMI blocks this case and
  returns failure. It is excluded from the default software-only run.

The isolated capture daemon uses audio port **48216** and HTTP port **48217**.
It never opens ALSA. It runs with relaxed scheduling because the SSH login has
RLIMIT_RTPRIO=0 and an 8 MiB memory-lock limit. Its integrity results are distinct
from the strict production service's scheduling results.

## Capture overhead and reports

Capture storage is preallocated: approximately 256 MiB of Windows queue payload
capacity and 16 MiB on the Pi. Windows capacity accommodates decoder read-ahead
bursts. The Pi coalesces successful short writes into bounded capture records,
preserving offsets, write counts and minimum/maximum accepted frame counts.
The forced 37-frame write bound is checked. Writers run at lower priority;
the Pi writer avoids the playback CPU. Producers do not allocate or wait for
disk. The Pi allocation guard checks all daemon threads while playing/draining.

A full queue, I/O error or missing footer invalidates the recording and cannot
be reported as an audio-corruption result or a pass. Raw captures have a one-GiB
limit on the Pi and a two-GiB limit on Windows, where seeks can repeatedly queue
read-ahead. Admissions reference recorded input ranges to avoid duplicating raw
payloads. Capture traffic itself adds overhead; these are instrumented
software tests, not hardware performance measurements.

Each run writes `build/integrity/runs/<UTC timestamp>/report.json` and `report.md`.
`build/integrity/latest.json` points to the latest report. Case directories retain
input/output captures, telemetry, actions and logs. The report includes media and
renderer hashes, Pi source build ID, seed, first mismatch information and output
byte/burst counts. Private player settings and temporary COM registration are
restored in `finally`. A recovery journal permits restoring interrupted scoped
registration; only unchanged temporary values are restored, preserving concurrent
user changes. Cleanup verifies remote PID ownership before stopping a process.

## Targeted reruns and soak

After a successful build:

```powershell
.\mpcna.ps1 test integrity --skip-build --only truehd-network
.\mpcna.ps1 test integrity --skip-build --only truehd-baseline --digest
```

Other case names include `pcm16-baseline`, `pcm24-baseline`, `pcm32-baseline`,
`float-baseline`, `pcm32-transitions`, `pcm32-network`, `truehd-transitions`,
`truehd-recovery`, `truehd-digest`, `dtshd-baseline`, `dtshd-transitions`, and `production-load`.
`-Seed` changes randomized control timing and delivery fragmentation.

The two-hour soak is explicit:

```powershell
.\mpcna.ps1 test integrity --skip-build --soak-minutes 120
```

Soak captures use aligned 64 KiB block CRC64s, exact byte counts and bounded raw
diagnostic windows instead of retaining all audio. The public clip repeats with
an EOF and a new session each iteration. This tests sustained operation and
session churn; it does **not** establish uninterrupted two-hour graph-clock drift.
The existing accelerated drift model and a later continuous movie/hardware test
cover different aspects of synchronization. Soak block digests currently support
encoded media; normal PCM cases use full byte comparisons.

## Observed result

The run `20261112T021902173406Z` passed all **14 scenarios**. Its 13 capture cases
checked **1,233,127,424 media bytes**, including real TrueHD/Atmos and DTS-HD MA.
All saved captures also passed an independent rerun of the final checker,
including the checks for missing entire generations and unexpected digest streams.
The deliberately overlong outage exercised recovery; it is excluded from claims
of uninterrupted playback.

The installed service's 60-second maximum-rate PCM pass accepted and consumed
**368,640,000 bytes**, with matching CRCs, no underruns, starvation, data errors or
late wakes. Its maximum playback-loop gap was **2.054 ms** and minimum running
read-ahead **2.104 seconds**. It served **4,761 HTTP requests** while two CPU workers
used about 60 and 59 CPU seconds and rotating disk I/O wrote about 122 MB. FIFO40
and memory locking were enabled. Production heap activity was uninstrumented.

The matrix used Pi capture build `9afbce44c79c1df4`. A subsequent test-only change
made drift telemetry reflect the capture sink's existing +350 ppm setting;
build `7cc90c14a840d880` passed all eight native CTest suites and a separate
576,000-byte capture comparison with zero instrumented playback heap events.
Windows passed five CTest suites and the normal Visual Studio solution build.
Results and the metadata follow-up are in the run's `report.json` and `recheck.json`.

The installed Windows renderer and Pi service were unchanged. Cleanup confirmed
the production service still used PID 2967, was idle, and retained its original
binary hash; no capture/load helpers or temporary registration journals remained.

Physical HDMI integrity, the device-selected channel map, AVR decoding/lock,
audible static and display synchronization still require the cable.
