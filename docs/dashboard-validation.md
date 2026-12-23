# Pi dashboard validation — 2026-11-11

The Windows renderer source, its interfaces, its registration and the installed `.ax` are unchanged. The dashboard adds no fields to the existing audio wire protocol.

## Completed checks

- Native ARM64 Release build: clean compilation, core tests, dashboard parser/JSON/health tests, and HTTP bind/CLI integration tests pass.
- Parser: GET/HEAD, HTTP/1.0/1.1, fragmented requests, missing/duplicate host, body rejection, unknown route, unsupported method/version and the 4 KiB header limit. Responses use explicit length, no-store and connection-close semantics.
- HTTP-disabled and occupied-port configurations still accept audio configuration and cleanly stop. Invalid HTTP ports fail before starting the service.
- Live PCM S32 8-channel/192 kHz and TrueHD IEC61937 carrier sessions with four concurrent HTTP readers: 581 and 566 requests respectively, zero underruns, late wakes or heap events. Pause fixes media position while carrier frames advance. Resume, generation flush, closed-byte conservation, EOS and CRC checks pass.
- All eight HTTP slots held by incomplete readers: the excess client is rejected; five-second deadlines release the slots; audio continues and pause/resume remains responsive.
- Two-minute maximum-bandwidth PCM soak under **10,003 HTTP requests**, including a two-second media delivery stall: **799,027,200 bytes accepted**, zero HTTP failures, audio underruns or heap events. Maximum observed playback-loop gap **3.694 ms**, below the existing 50 ms late-wake threshold.
- Deliberately omitting EOS after a finite stream produces one expected underrun. Lifetime error/underrun totals and last-fault information survive Stop and a fresh format configuration; per-configuration underruns reset correctly.
- Actual embedded page JavaScript runs against the live JSON schema in a DOM test harness. Tests cover IEC carrier labelling, exact 64-bit counts, pause, missing allocation instrumentation, stale data, fetch failure/recovery and idle/missing measurements.

The live verification daemon uses `--relaxed`, +350 ppm injected drift, 37-frame partial audio writes and the allocation preload. This measures all daemon-thread heap events while audio plays/drains. It does not test physical HDMI decoding or AVR format retention.

Visual browser review was blocked: the browser automation host was unavailable and Firefox access was not approved. The DOM harness verifies behavior, not pixel layout.

## Installed service and current deployment

The regular service is installed with non-root execution, port-80 capability,
FIFO40/memlock limits, and a connected HDMI output. The user verified DD+ and a
two-hour TrueHD/Atmos movie without observed drops on November 14, 2026.
The unified Windows CLI now stages and installs releases using interactive SSH
sudo. See [deployment](deployment.md). `heap_events: null` still means the regular
service is not allocation-instrumented. Hardware pause lock and measured sync
remain separate checks.
