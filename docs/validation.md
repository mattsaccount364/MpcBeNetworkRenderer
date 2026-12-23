# Validation record and remaining hardware checks

## Current hardware status — November 14, 2026

The user connected HDMI and verified four 20-minute DD+ episodes plus one two-hour
**TrueHD/Atmos** movie in MPC-BE with no observed drops. This is user-observed
end-to-end evidence, separate from the captured software test reports below.
The regular Pi service is installed with FIFO40 and locked memory; HTTP is on port 80.

Remaining manual checks:

| Check | Acceptance |
|---|---|
| TrueHD pause for 1, 10, and 60 seconds | AVR retains format; clean resume, no pop or PCM fallback. |
| Forward/backward and paused seeks | Correct content inside/outside buffered read-ahead; responsive controls. |
| Rapid seeks, stop/replay, EOF | No stale audio, hung player, or byte-accounting errors. |
| Walking-channel PCM and DTS-HD MA | Correct speakers and AVR input recognition without DTS-core fallback. |
| DD+/TrueHD/PCM/DTS-HD transitions | Clean playback after expected receiver relock. |
| A/V sync at beginning/end of normal viewing | Record fixed offset separately from drift; measured growth target ≤ one content-video frame. |

Another two-hour stability soak is unnecessary. Intentional cable/network/Denon
interruptions belong in a chosen maintenance session. Do not disturb normal playback.
Build Windows here and Linux on the Pi; do not use WSL.


Development date: 2026-11-11. Windows target: installed MPC-BE 1.9.2.0 x64, Visual Studio 2026 v145 / SDK 10.0.26100. Pi: Raspberry Pi 5 8GB, Debian 13 ARM64, kernel 6.18.60+rpt-rpi-2712, wired 1 Gbit/s Ethernet, ALSA 1.2.14.

## Completed checks

| Check | Result and scope |
|---|---|
| Standalone Debug and Release solution | Built without compiling MPC-BE or linking FFmpeg; native Pi CMake/Ninja build and CTest pass. |
| DLL and registration | Loads as x64 `.ax`; COM factory, property page and clock pass. Per-user audio-renderer enumeration, display-name parsing and moniker activation pass. Windows installs use versioned paths so an existing player can keep an older build loaded. |
| Decoder-facing types | The real input pin negotiates PCM, float, EAC3, TrueHD and DTS-HD carriers against the live verification daemon. |
| Real DirectShow graph to live Pi | Automatic selection of the supplied graph clock, preroll, pause/resume, forward/backward seeks inside and beyond read-ahead, paused seek, rapid seeks, stop and replay pass. |
| Installed MPC-BE 1.9.2 | A private portable copy plays the complete 24-second 7.1 WAV through the registered renderer. Pi independently records EOF with **18,432,000 consumed bytes**, CRC `9a827e3639d51afb`. |
| MPC-BE control API | Pause/resume, seeks to 3, 18 and 1 seconds, paused seek to 10 seconds, then seek to 20 seconds and normal EOF pass through WM_COPYDATA. Original player process is not controlled. |
| Live carrier tests | Stereo S16, 8-channel/192k S32 PCM, AC3/DTS, EAC3, TrueHD, and 2-/8-channel DTS-HD carrier forms pass. Each tests fragmented TCP, forced **37-frame** output writes, +350 ppm simulated hardware drift, pause carrier progression/frozen media PTS, generation reset, byte conservation, CRC and EOF. Zero underruns, data errors, allocations or frees while playing; allocation guard loaded and phase symbol verified. Encoded payloads are opaque patterns, not decodable audio. |
| Capacity / network stall soak | **120.351 s**, 8-channel/192k/S32, **800,440,320 bytes accepted**, two-second intentional media-delivery stall. Zero underruns/heap events; maximum playback-loop gap **2.309 ms** in this run. Relaxed verification backend. |
| EOF and disconnect edges | Empty stream, 120 ms stream (shorter than preroll), abrupt control loss, reconnect, and eight immediate new sessions while an old Run RPC is pending pass. Old replies are isolated by session. |
| Windows lost peer | A localhost protocol peer handshakes, then becomes silent. Windows cancels in approximately **1.58 s**, without waiting indefinitely on TCP. |
| Clock model | Accelerated two-hour tests at -500, -100, 0, +100 and +500 ppm audio drift, with 100 ppm Pi-vs-Windows clock skew, are monotonic with maximum model error **0.298 ms**. This is a model test, not a two-hour physical A/V measurement. |
| Pi staging | User-owned executable, source snapshots, build output and service installer staged; systemd unit syntax verified. SSH commands use no sudo. |

The allocation guard instruments malloc/calloc/realloc/free/aligned allocation in all daemon threads while media is playing/draining. Counts during preparation/pause/seek are outside that requirement. `build/pi-formats.json`, `build/pi-soak.json`, the Windows build logs and the private-player trace hold local run details. Re-running tests regenerates evidence for a modified build.

## Audio integrity and performance changes

The new output-capture backend is a simulated sink, not ALSA or HDMI. It checks PCM conversion and gain against independent expected values and captures encoded carrier bytes through forced 37-frame writes. Synthetic recognized AC3, DTS types I/II/III, EAC3, TrueHD and DTS-HD bursts were checked across fragmented transport records; incomplete recognized periods and a split header were rejected at EOF. Pause and flush were exercised for these format families, and starvation/refill and reconnect for AC3. Direct 14- and 16-bit DTS core fixtures in both byte orders were captured unchanged; little-endian fixtures also exercised pause, flush, starvation and reconnect. The captured media bursts were unchanged. These are synthetic carrier fixtures, not independently decoded movies. The PCM helper tests cover 1–8 channels, S16/S24/S32/float, channel permutation, gain, mute, extrema, non-finite floats and output capacity. They do not prove the device-selected ALSA channel map or hardware output.

The [real-media integrity harness](integrity-validation.md) subsequently passed all 14 cable-free scenarios through MPC-BE and the live Pi, checking 1,233,127,424 media bytes across raw and bounded-digest captures. Coverage includes real TrueHD/Atmos and DTS-HD MA, PCM conversion, controls and network recovery. The strict installed service also passed a 60-second maximum-rate PCM test under CPU, disk and HTTP load with zero underruns, starvation or data errors. These are software-output and headless scheduling results; these reports do not establish physical HDMI/AVR acceptance; see the current hardware status above.

Historically, an isolated Arch WSL verification daemon exercised all negotiated PCM and encoded carrier forms, short writes, pause, flush, CRC and byte conservation; the encoded live-producer data is opaque, not decodable media. A three-second PCM soak included a two-second network stall. The allocation guard reported zero playback-phase heap events and no underruns in these runs; the largest reported loop gap across the format runs was about 3.1 ms. Empty/short EOF, disconnect, reconnect and pending-RPC session handoff tests also passed. These are local simulated-output results, not Pi or receiver measurements.

The actual Windows client was tested against a loopback protocol peer. Frame-aligned PCM samples above 65,536 bytes were reconstructed exactly across all four input encodings and 1–8 channel counts, and a silent peer was cancelled in about 1.56 seconds. A synthetic loopback benchmark measured approximately 36.8 MB/s for 1,920-byte 8-channel S32 PCM samples and 46.1 MB/s for 61,440-byte TrueHD carrier samples. The prior per-send delay achieved approximately 0.061 MB/s on the small PCM workload. These results include the local peer and do not measure Wi-Fi/LAN/Pi throughput.

For a historical illustrative before/after CPU comparison, the prior Pi source snapshot and updated source were both built in Release on Arch WSL x86-64 and fed 8-channel/192 kHz/S32 PCM with -6 dB gain into the simulated output. Over four-second samples, playback-thread CPU was 2.75% before versus 2.00% after with full writes, and 8.00% versus 2.25% with forced 37-frame writes. The observed maximum loop gaps were 2.49/2.82 ms for full writes and 2.83/2.31 ms for short writes, respectively. These single local runs are illustrative, include no ALSA conversion, and are not a Raspberry Pi performance claim.

The boundary guard applies only to recognized IEC61937 periods and supported direct DTS core frames. Unrecognized or opaque data retains the legacy pass-through and record-boundary transition behavior and may still be interrupted mid-burst. Neither this test coverage nor the existing pre-gain/pre-conversion CRC can rule out corrupt HDMI samples, receiver unlock, or audible static. Real encoded files and physical hardware remain necessary acceptance tests.

## Receiver pacing and CPU regression — November 15, 2026

Isolated Release receivers on the Raspberry Pi were fed synthetic TrueHD/MAT header
fixtures over loopback, with explicit simulated output and the allocation guard.
After the first ten seconds of read-ahead, 1.2-second samples measured:

| Receiver | Intake / playback rate | `audio-network` CPU, one core |
|---|---:|---:|
| Before pacing | 23.45× | 100.0% |
| Paced above ten seconds | 1.82× | 7.5% |

The full-buffer regression fills all 536,870,912 payload bytes while paused and
retains one additional complete record. Previously, resetting the media peer at
that point changed network-thread CPU from approximately 0% to 100%: `poll()`
reported errors/hangups despite zero requested events, and the blocked loop ignored
them. Excluding the blocked socket from poll kept measured CPU at 0.0% in both
0.5-second samples. Starting simulated playback then admitted the pending record;
flush conserved accepted = consumed + discarded bytes.

Native Pi flow tests also cover low-rate mono PCM, maximum-rate multichannel PCM,
TrueHD carriers, fast refill below ten seconds, reconnect, pause/resume, cancellation,
short drain/EOF, matching CRCs and zero playback-phase heap events. The regular
service and HDMI were untouched. These are software transport and CPU measurements;
they do not establish HDMI/AVR lock or audible playback quality.

## Current workflow

### HDMI diagnostics and recovery checks — November 15, 2026

The HDMI monitor is independent of browser connections and records DRM status
transitions, hotplug notifications, EDID/ELD changes and original ALSA faults.
Native fixture tests cover baseline disconnected ports, short connector flaps,
unknown/empty reads, notification correlation, bounded raw data, one-second
follow-ups, safe JSON escaping, 128-record rotation, persistence and damaged-record
rejection. Monitoring/persistence are exercised under the playback allocation guard.

The current recovery suite uses private simulated Pi receivers, real Windows
DirectShow renderer instances, and the real MediaMonkey DLL output callbacks.
MPC-BE renderer checks cover 3- and 14-second outages, media-only socket reset,
pause/play while disconnected, and cancellation. MediaMonkey S16/S24 checks write
six seconds of PCM and inject 2-/8-second outages during playback, then verify
later writes, pause/resume and flush without reopening the output. Pi protocol
checks cover 2-/4-second outages, partial records, stale epochs, repeated Flush
requests, matching CRCs, byte conservation and zero playback heap events.

The output-reset check reproduced a real endpoint-busy regression: the renderer
requested a new stream after XRUN, but the Pi retained its disconnected faulted
owner. Replacement now permits faulted/resync-required owners while preserving
healthy network-disconnected ownership. Separate checks cover automatic XRUN
resynchronization and a latched device-loss fault followed by a fresh player.
The simulated lost-device poll descriptor also reports persistent HUP, checking
that waiting in the error state does not spin the playback thread.

DOM and HTTP tests exercise the HDMI summary, expandable history, detail retrieval,
HEAD, invalid cursors and overwritten IDs, including safe display of arbitrary
metadata. Visual browser QA was unavailable in this session: the isolated browser
backend was unavailable, and selecting an unrelated private browser window was
rejected by automatic approval review. No regular service or installed player was
controlled. These checks establish software behavior; actual HDMI interruption,
AVR lock and audible recovery still require hardware acceptance.

### Playback intent and client ownership — November 15, 2026

The renderer now owns a single `Client` member, with its monitor and recovery
threads joined before that member is destroyed. Stopped endpoint changes are
acknowledged by the I/O worker after closing old connections and resetting state.
The loopback regression alternates between two real listeners and exercises 128
renderer endpoint changes concurrently with status queries and background monitoring.

Private peers reproduce connection loss before Run execution and after execution
but before its reply. Direct client tests and real DirectShow graph callbacks
verify that offline Pause wins over replay, a new Resume works, and stale Run
replies cannot release the clock hold. Flush/Stop invalidate old intent tokens;
destruction cancels a retained disconnected request. The real MediaMonkey output
callbacks also cover Pause/Resume while a volume RPC is blocked. Both Windows
plugin suites passed. The renderer load and intent/lifetime regressions also
passed under MSVC AddressSanitizer (`test windows --asan`).

These checks use private processes, temporary diagnostics/settings, and simulated
loopback peers. They do not change shared registration, control installed players,
open HDMI, or establish physical AVR acceptance. Native Pi and cross-machine
recovery checks remain mandatory in the saved-build workflow.

Use the unified CLI described in [README](../README.md) and [deployment](deployment.md).
The measurements above are historical. Earlier disconnected-cable and unprivileged
SSH limitations do not describe the currently installed, HDMI-connected service.
