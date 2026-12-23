# Architecture and invariants

```mermaid
flowchart LR
    A[MPC-BE decoder] -->|PCM or IEC61937| B[DirectShow renderer x64]
    M[MediaMonkey decoder] -->|PCM| N[Output plugin x86]
    N -->|shared client / TCP media| C
    N <-->|TCP control, credits| G
    B -->|TCP media| C[Pi network thread]
    C --> D[Preallocated 512 MiB ring]
    D --> E[Pi playback thread FIFO40]
    E -->|ALSA IEC958 HDMI| F[Denon]
    B <-->|TCP control, clock, credits| G[Pi control thread]
    G <--> E
    B -->|Pi-disciplined IReferenceClock| V[MPC-BE video renderer]
```

## Ownership and scheduling

The Windows filter's COM activation and audio-device moniker use a new CLSID. MPC-BE 1.9.2's `CStreamSwitcherOutputPin::CheckConnect` calls `IsAudioWaveRenderer` before connection; that helper recognizes an unconnected renderer only by its fixed CLSID allowlist. Consequently `Renderer::GetClassID` deliberately reports the Sanear renderer identity. This also avoids the switcher's automatic downsampling of renderers it does not recognize. The workaround does not register, load or replace Sanear, and the COM factory still uses our unique activation CLSID. Graph persistence by the compatibility identity is unsupported. A future MPC-BE change accepting `IAMFilterMiscFlags` before connection would let this override be removed.

The Pi has four audio/maintenance threads plus an HTTP observation thread when the dashboard listener is available. The main control thread accepts sessions, handles fixed-size protocol records, heartbeats and replies. A dedicated network thread is the sole producer of the payload/descriptor ring and handles partial TCP reads and backpressure. The playback thread is the sole consumer and sole owner of ALSA; it requests SCHED_FIFO priority 40 and affinity to the last CPU. Network/control use the other CPUs at the service's nice -5. Maintenance runs at nice 0 and drains a fixed event queue to an optional binary log. HTTP runs at nice +10 on the non-playback CPUs.

Playback does not wait for sockets, filesystem logging, a mutex, or a condition variable. Its eventfd and ALSA poll descriptors bound wake latency; it checks the output at most every 2 ms and maintains an approximately 100 ms hardware queue with approximately 10 ms periods. Negotiated sizes are exposed in stats; hardware configurations with fewer than four periods or an unimplemented multi-descriptor poll path are rejected. A wake over 50 ms is counted. XRUNs are errors, not silent resynchronizations. IRQs and higher-priority work can still preempt FIFO40: this design provides headroom and measurable failures, not an absolute guarantee against any OS or hardware stall.

512 MiB of payload memory and 1,048,576 descriptors (40 MiB) are allocated and touched before playback. The entire payload allocation is usable, with no format-dependent time cap. Admission stops when either payload space or descriptor slots are exhausted; the descriptor allocation accommodates 10 ms packets even at the lowest supported PCM rate and channel count. Fixed scratch buffers, command/completion rings, ledger entries, and event entries are created ahead of time. ALSA setup and memory locking happen while preparing. The service allows 1 GiB of locked memory for the rings and other process mappings; newly staged releases discard inherited memory-lock overrides so the packaged allowance applies. Steady playback uses fixed records and atomics. No daemon thread allocates or frees during that phase; the optional LD_PRELOAD guard measures both. No per-packet strings, dynamic containers, or log formatting run in the hot paths. Setup and pause/seek transitions may allocate.

## Transport and byte accounting

Automatic output selection occurs at the first valid format configuration and stays pinned until that control session closes. Explicit verification selects its injected test backend. Otherwise, two confirmed disconnected DRM connectors select a separate nominal-clock headless backend; connected or unknown hardware uses ALSA and preserves all genuine setup errors. The headless backend simulates a 100 ms hardware queue, advances from CLOCK_MONOTONIC at the carrier rate and raises an underrun on starvation. It uses the same ledger, ring, preroll, pause, seek and clock reporting as ALSA. Plugging HDMI in does not change a running output; reopening the movie re-evaluates the connectors. Hardware unplug faults remain visible. The explicit `hdmi_dtshd_capable` setting makes probing and ALSA preparation accept DTS-HD despite a missing SAD in readable ELD, for the known Denon standby behavior. It does not bypass connector/read/device setup failures, change Dolby acceptance or change a pinned session output. The setting is saved in the numbered release service unit as `--hdmi-dtshd-capable`; the standalone daemon defaults to live ELD.

Control attempts, playback reports/faults and receive-thread codec metadata have separate single-writer atomic-word snapshots. Each reader makes at most eight retries; no audio writer waits on HTTP or another writer. Each event history holds eight entries, plus a separately retained last rejection. The playback report accumulates across generation flushes, freezes after Stop/disconnect and remains available until a new playback starts. Accepted bytes are classified as consumed or deliberately discarded when each generation closes. An unexpected disconnect counts active control-session loss; media delivery loss is reflected by data errors or eventual starvation. The observer combines the independent snapshots; it does not claim a transactional view across all threads.

The receive thread inspects encoded headers in a fixed 64 KiB scratch buffer after the ring accepts each record. It reassembles IEC61937 payloads across records, reverses word swapping and removes fixed MAT markers for TrueHD major-sync inspection. A bounds-checked bit reader identifies DTS-HD lossless/HRA/LBR profiles and EAC3 Atmos metadata. It observes bytes without changing or rejecting audio; unknown or malformed metadata does not affect playback. PCM is identified from its media type. Positive Atmos, DTS:X/IMAX, DTS-ES, DTS 96/24 and Surround EX evidence is retained only for the current generation; absent evidence stays unknown. Raw DTS frames already supported by playback are also observed in 14-/16-bit form and either byte order. Native channel counts, speaker positions, rate and known bit depth are published separately from the carrier; EXSS descriptor rates are labelled maximum and TrueHD source depth remains unknown. EAC3 dependent-channel maps are combined only with a matching independent presentation in the same complete burst. No new FFmpeg dependency is introduced.

The dashboard uses an independent HTTP listener, default port 80, and does not participate in the player protocol. The Windows COM interfaces and 384-byte TCP record size are unchanged; protocol version 3 adds a nonterminal drain command and a busy rejection. Format, generation, EOS and lifetime output-fault metadata are published under the playback snapshot's sequence using fixed atomics. The HTTP reader retries at most eight times and retains its previous snapshot if publication is busy. Network-produced counters are sampled atomically; CRC comparison is withheld until an EOS generation fully drains.

The observation thread builds a fixed-size JSON cache twice per second and reads pre-opened proc/sysfs files once per second. Eight fixed client slots have 4 KiB input and 32 KiB JSON response buffers. The embedded page is immutable; each JSON response gets a fixed private copy so a cache refresh cannot corrupt a partial response. Input, accepts and output have per-20-ms budgets (32 KiB input, eight accepts, 64 KiB output). Exhausted sockets are removed from poll until the next budget window, preventing ready sockets from causing a busy loop. Connections have a five-second deadline. Accepted sound-mode requests allow 7.5 seconds for delayed receiver confirmation and response draining. After a reply, the server half-closes and drains bounded input so oversized/pipelined requests cannot turn the reply into a TCP reset. Slow browsers never block a playback mutex or audio socket. No observer heap allocation/free, filesystem logging or subprocess launch occurs during playback.

The low-priority `audio-http` observer also owns the nonblocking Denon clients when `denon_host` is configured. The existing HTTP AppCommand client on port 8080 polls main-zone state, audio information and active speakers every five seconds. Fixed 2 KiB request and 16 KiB response buffers, one-second deadlines and a 4 KiB per 20 ms receive budget keep a stalled receiver independent of dashboard and audio progress. Complete status cycles are cached for JSON; failed cycles mark last-known data stale immediately. Standby clears active outputs. `receiver` JSON keeps configured speakers, active speakers, observation age and the user-configured physical subwoofer count separate.

A separate bounded nonblocking TCP port-23 connection on the same thread reads and controls main-zone power, volume, mute and sound mode. Each poll checks main-zone power and reads volume and mute when the main zone is on. Commands and queries are serialized with at least 50 ms between them. Each power request sends one main-zone write and checks the result with bounded status queries. Relative volume adjustments query the current half-dB value, send an absolute command, then query the receiver again. The receiver's own volume limit applies. Timeout after transmission is reported as uncertain. The same-origin JSON POST endpoint accepts these operations, and the dashboard is unauthenticated and intended for a trusted LAN. Neither client uses DNS, heap allocation, an extra thread or a playback-thread dependency. Ordinary tests disable the receiver or use isolated fake servers, never the real AVR. Historical status-protocol evidence is in [receiver evidence](receiver-status.md).

`POST /api/v1/receiver/control` accepts one `sound_mode` key with value `auto`,
`dolby_surround`, `neural_x`, `auro_2d`, `stereo` or `multi_ch_stereo`. The observer
sends one X4800H selector. The Dolby and DTS selectors request decoder families.
An old-mode event can arrive first, so the observer queries `MS?` for up to five
seconds and matches the resulting mode. A match returns 204. Auto can report an
effective decoder instead (202). A different mode returns 422 and an uncertain
transmission returns 504. No command is replayed. `receiver.sound_mode` contains
the receiver's text, `sound_mode_key` identifies a matching button and
`mode_control_available` requires a fresh, powered main zone and a control link.
Telnet updates newer than the last audio request take precedence over that poll.

The systemd unit keeps `User=matthew` and grants/bounds `CAP_NET_BIND_SERVICE` for port 80. Scheduling and locked-memory permissions still come from the existing resource limits. A dashboard bind failure is nonfatal to audio; `--http-port 0` disables the listener. The isolated unprivileged test instance uses `--http-port 48211`. The browser retains only a bounded 60-second chart; the service stores no unbounded HTTP or media history.

Two TCP sockets share one listener. The control socket has a fixed 384-byte little-endian frame; the media socket carries 64-byte headers and up to 65,536 payload bytes. `include/netaudio/protocol.hpp` is the wire specification. Both directions explicitly set and verify `TCP_NODELAY`. Media and control have separate queues, so a full audio buffer does not block pause/seek commands. Heartbeats run at about 300 ms; the Pi detects a stale control connection after 1.5 seconds and retains the resumable session for 60 seconds.

There is one player session. A competing connection receives a busy error while its owner is active, paused, buffering, or disconnected but resumable. Explicit Stop and lease expiry release ownership. Each seek or format change assigns a new 64-bit generation. Within each generation, offsets are contiguous 64-bit byte counts, independent of TCP packet boundaries. Incorrect offsets, lengths and stale generations are rejected. Credits derive from absolute capacity and consumed counts, never from repeated additive acknowledgements. TCP socket acceptance is not counted as playback consumption.

The playback ledger records each hardware write's carrier frame range and media byte range. Partial writes consume only the returned frame count. Ring bytes become reusable only when ALSA's consumed position passes them. The playback thread copies and applies gain only to frames the output can accept, and reuses the processed remainder after a short write until the volume or generation changes. The transport CRC hashes the original queued media, before PCM gain/conversion. Keepalive frames never count as media bytes or movie time. Closing a generation reports `accepted = consumed + discarded`; descriptors and bytes reset together only while the producer is quiescent.

The payload allocation sets read-ahead capacity, not intentional output latency. Capacity in seconds is 536,870,912 divided by the input carrier's bytes per second: approximately 87.38 seconds for 8-channel 192 kHz S32 PCM and 174.76 seconds for 8-channel 192 kHz S16 HBR. Initial playback and seeks wait for two seconds of read-ahead (or a shorter clip's complete EOF), so video preroll must wait as well. Local files can fill the rest ahead of playback. A network outage is tolerated only for the amount actually queued; insufficient data enters a recoverable buffering state and supplies only the existing pause carrier.

The Windows transport splits PCM records at the largest whole-frame size no greater than 65,536 bytes; encoded samples retain their existing maximum-record rule. It sends ready control and media data without a fixed delay between successful sends, yielding periodically and sleeping when idle. It reconnects after detecting a silent peer, retains up to 64 MiB of unacknowledged records, reattaches with a new connection epoch and retransmits from the Pi commit boundary. Pi completions carry the session identifier and cannot satisfy a new graph's request. A closed control socket is retired on a new hello, but its resumable owner is not displaced.

The Pi receives freely below ten seconds of queued carrier audio. Above that watermark,
each accepted record schedules a delay at twice the negotiated carrier byte rate; the
full 512 MiB allocation remains available, including while paused. The network thread
rechecks occupancy at least every 20 ms during pacing and returns to unrestricted
receiving below ten seconds. Ingestion changes and new connections clear the delay;
idle and backpressure time never accumulate burst credit. Control can wake every wait.
While pacing or retaining a complete record for ring space, the socket is excluded
from poll entirely: zero requested events would still report errors/hangups and spin.

Windows sends the initial two seconds of preroll immediately. Beyond that it
sends up to 100 ms past the Pi's last confirmed byte offset, or one whole
record if larger. During fast fills the Pi reports progress early when more
than half that window has arrived. This limits the extra audio TCP can deliver
after Windows loses status while still allowing 512 MiB of confirmed read-ahead.

The MediaMonkey adapter implements the Winamp output ABI and uses the same client.
Its `Write` copies into a bounded 2 MiB local ring without waiting for the network;
a worker forwards complete frames. `CanWrite` reports that ring's available space.
Written time counts admitted input; output time follows Pi-consumed bytes. Flush
cancels stale work and resets both counters at the requested seek position.
`IsPlaying` requests a generation-scoped, nonterminal drain watermark for the
currently written complete frames. This allows short tracks to start below preroll
without treating a query as EOF; later writes remain valid and ownership remains
held. Network recovery uses the shared transport, but an expired session or
unrecoverable seek is reported and stopped rather than silently restarted.

## HDMI evidence and device-loss recovery

The maintenance thread observes DRM kernel hotplug messages and reads both connector
statuses every 100 ms, with EDID/ELD metadata refreshed every second and on events.
The dashboard and output selection share the same connector reader. Missing or
unreadable status is unknown, never evidence of a disconnected cable. A status
observation alone does not stop audio or switch output backends.

Each detailed record contains the previous observation, event-time snapshot, and a
one-second follow-up, plus the original ALSA operation/result/state and stream byte
accounting. UTC, monotonic time, boot ID, build identity and sample times make source
and observation delays explicit. EDID is capped at 2 KiB and ELD at 4 KiB per port,
with truncation/error flags. These are connection/capability observations, not AVR
codec-lock evidence or an automatic root-cause diagnosis.

128 fixed 64 KiB journal slots retain evidence separately from the busy general
incident timeline. A checksummed header retains cumulative counters; individual
record checksums reject damaged entries. The file lives beside the existing endpoint
incident logs as `hdmi-history.bin`. Only maintenance performs disk I/O. HTTP copies
bounded in-memory evidence under an observer-only mutex; playback only pushes small
fixed diagnostic records through its own SPSC queue. Queue/disk/notification losses
are reported. No new playback-thread allocation, filesystem read or mutex is used.

`/api/v1/stats` includes HDMI summaries. `/api/v1/hdmi/events?after=ID` pages the
history; `/api/v1/hdmi/events/ID` returns full evidence. Missing/overwritten IDs return
404. Detailed responses have a preallocated 256 KiB limit and escaped raw metadata.

An ALSA DISCONNECTED state or ENODEV latches device loss for that session. A fresh
player can replace a disconnected owner that is already errored or requires an
output-reset resynchronization. Healthy disconnected sessions retain their lease
and continue to reject competing players. This also permits automatic XRUN resync
without the erroneous endpoint-busy rejection. A player restart clears its pinned
mode and selects HDMI again when the connector and capabilities are ready.

## Pause, seek, stop and EOF

Pause stops scheduling new media, waits for already scheduled media to reach the output position, then acknowledges. For recognized IEC61937 bursts, it finishes any burst already being submitted before switching; a seek similarly finishes that burst before discarding the old generation. ALSA remains open and running with the same rate, channel count and non-audio channel status. PCM sends zero samples; IEC61937 sends type-3 pause bursts derived from Kodi's packer. The writer preserves the pause-burst byte position across short writes and only switches back to media at a pause-burst boundary. Movie position freezes while the carrier frame counter continues.

The playback thread recognizes AC3, DTS types I/II/III, EAC3, TrueHD and DTS-HD IEC preambles and their carrier periods. It also recognizes direct 14- and 16-bit DTS core frames, in either byte order, when their declared size matches a supported 512/1024/2048-sample carrier period. It waits until a recognized period or direct frame is buffered before submitting any part of it, including when a header or period crosses transport records. A recognized incomplete period at EOF or an invalid recognized header produces a protocol error rather than emitting the fragment. This is a bounded carrier-level check, not a decoder or a validity check of the compressed payload. Unrecognized or opaque data keeps the older pass-through behavior, including the record-boundary pause fallback. Its transitions are **not guaranteed burst-safe**, and a coincidental recognized preamble in opaque data can be interpreted as a burst. Output faults and physical HDMI/AVR behavior are also outside this protection.

Resume chooses the next hardware media frame and reports its frame/PTS/time anchor before the video graph resumes. The AVR may still choose to relabel or unlock the codec when it sees pause bursts; retention of TrueHD/Atmos is a mandatory hardware test, not established by leaving ALSA open alone. Formats with the extended IEC61937 wave structure supply their decoded sample rate; older MPC wave types use a 48 kHz default for pause gap metadata.

Windows `Run` does not block awaiting Pi data. The monitor starts the remote output after preroll and the graph reference clock is held until that anchor is available. This permits MPC-BE's Audio Switcher to finish allocator-resize BeginFlush/EndFlush calls during the first delivery. A flush in an already running graph also schedules a remote restart after EndFlush and new data; it does not depend on receiving another explicit Run call. Paused graphs remain paused. Explicit state changes invalidate pending monitor transitions so a concurrent seek or stop cannot resurrect playback.

Every seek flushes the old generation, including seeks into already buffered data. There is no compressed-byte rewind cache. Control disables ingestion and waits for the producer to close its old media socket; playback drains submitted hardware media, discards all remaining old ring bytes, then resets counters and enables the next generation. The same-format HDMI carrier remains active. A new segment establishes the file position separately from stream-relative packet timestamps. This deliberately favors correct decoder/keyframe state and exact accounting over a cache optimization.

Stop closes ALSA, cancels Windows queue waits, and returns the daemon to idle. Replay configures the remote queue before DirectShow's Stopped-to-Paused preroll. EOF waits for all accepted media to be consumed, reports completion, and leaves the carrier primed until Stop/disconnect. Empty and sub-preroll files are handled without waiting for two seconds of nonexistent audio. Broken connections retain their session and committed audio for resumption. Lease expiry requires a fresh stream and graph-wide pause/seek/resume.

## Clocks and synchronization

The renderer owns one `Client` member for its full lifetime. Its monitor and
recovery threads borrow that object and are cancelled and joined before destruction.
Changing the endpoint while stopped and disconnected sends settings through a
fixed-size mailbox to the I/O worker; that worker closes the previous connections,
resets transport state and rebinds the diagnostic journal before acknowledging.
Endpoint changes never replace the client object.

Foreground player callbacks publish playback intent separately from ordinary RPCs.
Background Run/Pause work carries an intent serial and generation; superseded work
is cancelled, including waiters and late replies. The I/O worker prioritizes the
latest Pause over retained RPC replay and media transmission after reconnect.
Only a Run reply for the current intent can release the clock hold. Ordinary RPCs
wait behind an outstanding playback command so EOS cannot cancel a pending Run.

The renderer exposes `IReferenceClock`, and DirectShow selects this audio renderer as graph clock. The clock model uses Pi carrier frames actually consumed (`total written - ALSA delay`) with CLOCK_MONOTONIC timestamps, not network delivery time or queued duration. Ping round trips estimate the Windows QPC-to-Pi offset; low-RTT samples update a filtered offset continuously. Hardware rate is estimated separately from the nominal media rate. The distinction matters: dividing by the measured rate would hide hardware drift from the video clock.

For each Run/resume, the Pi reports the first scheduled media frame and its stream PTS. The renderer anchors that frame to the graph Run reference time plus PTS. Subsequent hardware frame progression, divided by the **nominal** sample rate, disciplines graph time. Video therefore follows audio oscillator drift without resampling compressed data, dropping bursts, or changing the AVR's carrier. Pause keeps absolute reference time progressing while movie position is frozen. Seek uses a new stream/file segment and a new anchor. Reference-clock queries read an atomic seqlock snapshot without waiting on the network and clamp against backwards time.

Status normally arrives every 20 ms. The clock extrapolates only through
confirmed audio, counting from the first scheduled media frame if keepalive
is still playing. On disconnect the Pi sets an absolute
monotonic deadline 60 seconds ahead, even if the control loop sampled its time
before detecting the loss. The Windows I/O thread also caps the clock at the
estimated final carrier frame for that deadline. It uses the local disconnect
time mapped to Pi time. For silent loss it takes the earlier of that estimate
and the last acknowledged Pi ping timestamp plus the heartbeat timeout.
Retries cannot extend the limit. Fresh status or a new playback anchor can.

Packets in flight, scheduling and network asymmetry introduce measurement
uncertainty. The output clock excludes AVR decode latency and display processing
latency. Measure fixed A/V offset with a sync clip and correct it using MPC-BE's
audio time shift or AVR delay. Drift control keeps that calibrated offset stable.

### Startup timing

The DirectShow renderer records graph transitions, clock source, anchor data and
the existing telemetry clock reading with its Windows performance-counter time.
A bounded queue feeds a low-priority writer that samples the configured display
mode and writes up to 256 records plus Stop in each of eight local slots. A new
logical playback starts a trace on Run. Pauses, flushes and reconnects stay in
that trace. The writer never queries the graph or calls the clock. No trace I/O
occurs in audio delivery, network transport or reference-clock callbacks.

`timing` compares reference-clock deltas to Windows elapsed time. It corrects
the elapsed interval for the age of Pi status at each end when comparing movie
PTS and carrier frames. It excludes non-playing, held or stale samples and
never spans a control transition, connection change or gap longer than 2.5 s.
Display refresh comes from Windows display configuration. Neither the video
presentation clock nor actual screen presentation times are observed here.

## Format boundary

MPC/LAV owns demuxing, decoding and IEC61937 packaging. This renderer forwards those encoded bytes unchanged, including lossless and object metadata. ALSA's HDMI IEC958 plugin supplies the physical subframe format and non-audio channel status. TrueHD and DTS-HD MA use the 8-channel/192 kHz/S16 HBR carrier; EAC3 uses the 2-channel/192 kHz/S16 carrier. DTS-HD HRA's 2-channel carrier is accepted. Rate/channel changes reconfigure ALSA and may relock the AVR.

PCM is interleaved and normalized to signed 32-bit native output, with a channel map derived from WAVEFORMATEXTENSIBLE and ALSA. Fallback ordering follows the vc4 HDMI layout used by Kodi. The ELD is checked for advertised codec, rate and PCM channel capacity, then ALSA must accept exact carrier parameters without resampling or soft volume. No assumption that every eight-channel PCM device also supports HBR is made. Pi vc4 driver setup, receiver ELD, actual HBR signaling, channel routing and pause decoding require the connected-hardware tests.

MediaMonkey's output ABI does not identify float versus integer at 32 bits or a
multichannel speaker layout. The adapter therefore accepts only signed S16 and
packed S24 mono/stereo at the supported Pi rates; it rejects other representations.
Its S24 interpretation and callback order must still be confirmed in the actual
host. Encoded passthrough, balance and guaranteed gapless transitions are not
implemented for this adapter.
