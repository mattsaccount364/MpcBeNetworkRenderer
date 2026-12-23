# Headless playback validation — 2026-11-11

The Pi service automatically accepts supported streams when both HDMI connectors are confirmed disconnected. The existing Windows renderer and audio wire protocol are unchanged. The dashboard reports actual output mode, rejected negotiation attempts, encoded-header evidence and retained movie-test results.

## Completed checks

- Native ARM64 GCC 14 Release build with warnings enabled: all four CTest suites pass (core, dashboard/atomic snapshots, codec inspection, HTTP bind/CLI isolation).
- Codec header fixtures: fragmented TrueHD/Atmos across the MAT middle marker, plain TrueHD, EAC3 with/without Atmos flags, DTS-HD MA/HRA, truncated/invalid payloads, PCM exclusion and bounded garbage handling. These are header fixtures, not decodable movies.
- Live automatic-headless test with verification **off**: supported probe accepted; unsupported probe rejected and retained; 8-channel/192 kHz/S16 TrueHD carrier accepted; positive Atmos header evidence reaches HTTP diagnostics. Injected explicit-verification drift does not affect automatic headless timing.
- Live pause/resume: media position and time-playing summary freeze during pause while carrier frames continue. Forward generation flush, EOF drain, CRC equality, normal Stop and independent HTTP refresh of the retained report pass.
- Latest headless controls report: 42,516,480 accepted bytes; 11,814,576 consumed; 30,701,904 deliberately discarded by seek; closed accounting balanced. Zero underruns, data errors, unexpected control-session disconnects, late wakes or heap events. Maximum observed playback-loop gap 2.099 ms. See `build/headless-live.json`.
- Deliberate failures: a malformed record during preroll remains in the subsequent movie summary; starvation increments underruns and records a playback fault; abrupt active control-session closure produces an unhealthy retained report with one unexpected disconnect.
- Existing PCM/TrueHD HTTP concurrency and slow-client checks pass. A 20.260-second maximum-bandwidth PCM soak with 1,716 concurrent HTTP requests and a two-second media delivery stall had zero HTTP errors, underruns or heap events; maximum loop gap 3.383 ms. See `build/headless-http-regression.json`.
- The registered Windows `.ax` passes live DirectShow clock/pause/resume/rapid-seek/paused-seek/stop/replay tests against the updated Pi. The private copy of installed MPC-BE 1.9.2 passes API pause/resume, forward/backward/paused seeks and normal EOF with verification off. Windows source/binary hashes match the saved baseline; `.ax` SHA256 is `4edf675c8ad190a5b9a64b8b4ef55d62a0ccf13a741d461ce805efc2855bc52a`.
- Embedded-page DOM checks pass for the live schema, positive Atmos label, carrier labels, headless/verification/idle output, FIFO40 readiness while idle, instrumentation, 64-bit counters and stale/disconnected polling. This is behavioral testing, not visual browser review.

The isolated live-test daemon uses `--relaxed` and the allocation preload, with no real-time scheduling or memory-lock permissions in its SSH session. Its explicit verification backend injects +350 ppm and 37-frame short writes. The automatic headless backend uses its own nominal timer and normal writes. Production remains strict: it still requires FIFO40 and locked memory before admitting playback.

## Staged deployment

Build/source snapshot: `29efdf6627013455`. The staged executable and tested build both hash to `d036320f21c2589bc4ba91c7e856375049e20667b61af75c2d1707c44db850ad`.

The user-owned binary and installer were staged. The user subsequently restarted the service and started a movie. Production PID 6938 is active on audio port 48200 and HTTP port 80, with the updated JSON fields. Current deployment uses the unified Windows CLI; see [deployment](deployment.md).

These historical tests did not execute sudo. The current CLI supports interactive SSH sudo for installation. Leave the plugin's verification checkbox unchecked for automatic headless operation. The legacy property-page output label reflects the requested setting; the dashboard reports the actual backend.

Read-only checks of the user's real movie at approximately 44 and 68 seconds of playback confirm **Dolby TrueHD with positive Atmos header evidence**, headless output, both HDMI ports disconnected, approximately 9.98 seconds read-ahead, zero underruns/data errors/late wakes and a maximum loop gap of 2.157 ms. Consumed carrier throughput between snapshots is 3.071874 MB/s, consistent with the nominal 3.072 MB/s carrier. OS thread inspection confirms playback SCHED_FIFO priority 40 on CPU3; control/network use nice -5 on other cores, maintenance nice 0, HTTP nice +10. Process locked memory is 108,128 KiB. Production is not heap-instrumented, so its heap-event count remains unknown. Snapshots are saved in `build/movie-live-check.json` and `build/movie-live-check-later.json`. This confirms initial real-movie operation, not completion of a full-length stability test.

## Long movie and hardware checks

The real-time two-hour synthetic headless soak was started and **cancelled at the user's request**, because the user will run a movie. It did not complete and is not a two-hour stability result. The local soak process and isolated Pi test daemon were stopped; the production service was left running.

For the movie test, use port 48200 and the port-80 dashboard. Confirm the stream is playing in headless mode, observe the expected codec/header evidence, and inspect the retained last-movie report after normal EOF or Stop. Require zero underruns, data errors and unexpected control-session disconnects, and balanced closed accounting. Late-wake warnings alone are not proof of a dropout. Service restart clears retained history.

Both HDMI connectors were disconnected during these checks. Physical HDMI/HBR transmission, actual AVR recognition, TrueHD carrier retention during pause, hotplug behavior and audible/video synchronization remain cable-dependent acceptance checks. Output selection is pinned in code for the control session; reopen the movie to select HDMI after connecting the cable. No actual hardware hotplug was exercised.
