# Recovery validation

## Silent switch outage, December 22, 2026

The December 20 incident log showed two Pi session expirations about 1 ms
after a stale heartbeat, with about 192 and 34 seconds of audio still queued.
The control loop subtracted the disconnect timestamp from an earlier unsigned
time sample. The Pi now compares against an absolute deadline. Windows bounds
the selected DirectShow clock by both confirmed audio and the session deadline.

Tests used the Windows renderer and private receivers on the Pi with verification
output. A loopback proxy stopped forwarding data both ways without closing the
sockets. A 4-second outage kept playing. An 18-second outage emptied the queue,
held the graph position and resumed in the same session without seeking. With
the paced send window the extra PCM accepted after the last status fell from
1.63 seconds to 0.10 seconds in the synthetic graph.

For a 66-second outage the Pi still had audio queued when it expired the
session 60.004 seconds after detecting loss. The graph held at 63.707 seconds
and automatically sought to the Pi checkpoint of 63.710 seconds in a fresh
session. These measurements apply to the verification output.

Separate DirectShow runs loaded the renderer directly with `pcm16.wav` and
`pcm32-load.wav`. The 4-second and 18-second outages respectively completed
with 12,288,000 and 368,640,000 bytes consumed, matching input and consumed
CRCs, zero discards and zero data errors. The tests left the installed players,
registration, regular Pi service and HDMI device alone. A physical power cut
and AVR lock remain hardware checks.

## Earlier protocol 2 validation

Protocol 2 updates both the Windows renderer and Pi daemon. The user installed Pi build `bef93c0e29c52346`; its live executable matches the staged SHA256. Windows registration and the current build both match SHA256 `0d7b22dc7bfdfde25884e325ae114d218cbb38cb7a983a761611c2c2bdf41e21`. The production service was not restarted by the agent.

Completed focused checks during implementation:

- Native ARM64 Release build and all seven CTest suites: core, dashboard, codec, PCM, IEC, HTTP integration and output capture.
- Live DirectShow short/long network outages, media-only disconnection, offline Pause/Play, and cancellation while disconnected.
- Pi resumption at committed record boundaries, including an incomplete payload, stale connection rejection, and duplicate Flush RPCs. CRCs and closed byte accounting match, with zero playback-time heap events.
- All seven supported carrier/PCM forms retain pause, seek, drain and CRC behavior.
- Verification-output injection of EAGAIN, EINTR, suspension, XRUN and disconnected-device conditions. Playback continues or performs a graph-wide fresh-stream seek as appropriate. The fault remains in diagnostics; recovery does not erase it.
- Clock checks cover the buffered extrapolation limit and recovery re-anchoring. Logging and HTTP use bounded storage and separate queues; incident pages preserve source clock domains and native error domains.

The first extended lease-expiry test exposed a source that implemented seeking on its filter rather than output pin. Recovery was corrected to pause, seek and resume the complete graph. The same fresh-stream path is exercised by output-reset tests; final run artifacts are under `build/`, including `recovery-windows-build.log`, `recovery-pi-build.log`, `recovery-live.json`, `recovery-graph.log`, `output-recovery.log`, and private MPC-BE logs under `build/mpc-smoke/`.

The extended lease-expiry rerun now passes. A loopback proxy disconnected the actual DirectShow renderer for 66 seconds. The Pi expired the sixty-second lease; the renderer obtained the checkpoint, created a new transport session and generation, and resumed through a graph-wide seek. The logical movie report survived the new session. Position advanced from 19.507 to 21.007 seconds in the final 1.5-second observation. The report recorded the one deliberate buffer starvation, zero output underruns, zero data errors and zero instrumented playback heap events, with balanced byte accounting. Evidence: `build/recovery-lease-final.log` and `build/recovery-lease-final.json`.

The installed strict production service also passed a private MPC-BE 1.9.2 PCM test with pause/resume, forward/backward and paused seeks, and normal EOF after 13.145 seconds. A separate four-second synthetic TrueHD/Atmos header fixture passed pause/resume, complete drain and matching input/consumed CRCs: 12,288,000 bytes accepted and consumed, no discards, underruns, data errors, late wakes or starvation. FIFO40 and memory locking were active. Production was not heap-instrumented, so its heap-event count is unknown. Evidence: `build/production-strict-mpc.log`, `build/production-strict-playing.json` and `build/production-strict-truehd.json`. The encoded fixture is not an independently decodable movie or an AVR decoding test.

The earlier cancelled two-hour soak was not repeated. At the time of these historical tests, both HDMI ports were disconnected and the cable was unavailable. Since then, the user verified DD+ episodes and a two-hour TrueHD/Atmos movie without drops (November 14, 2026). Physical interruption recovery, pause lock, and measured synchronization remain separate checks.

Recovery semantics: short outages retain queued media; empty media queues enter buffering while maintaining the same carrier. Reconnection uses connection epochs and Pi commit offsets. After lease expiry or an output reset, a seekable source resumes from the Pi checkpoint, or the Windows checkpoint if daemon state was lost. That fallback can replay a short section. Invalid record offsets and unsupported formats remain terminal errors. Stop cancels local recovery immediately; an unreachable Pi retains its orphaned session until its sixty-second lease expires.

Diagnostics: `/api/v1/stats`, `/api/v1/events?after=ID`, and the dashboard download. Four rotating 1 MiB incident logs per endpoint live under `~/.local/state/mpc-network-audio/diagnostics/<port>/` on Pi and `%LOCALAPPDATA%/MpcNetworkAudio/diagnostics/<port>/` on Windows. Test endpoints use separate directories. UTC timestamps are generated at the event source; monotonic timestamps carry their source clock domain. A receive gap or retransmission is evidence of transport behavior, not by itself proof of an audible dropout.
