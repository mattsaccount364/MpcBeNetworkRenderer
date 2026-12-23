# Denon output channels — 2026-11-16

The dashboard compares stream-header speaker positions with the Denon's main-zone
output routing. It displays full channel names using HTML elements and CSS Grid,
including separate direct-surround and height positions. These are routing
indicators, not per-channel sound-level meters.

## Live protocol evidence

Read-only queries to the AVR-X4800H at `192.168.1.9:8080` during the user's DTS:X
movie returned DTS:X input and sound mode at 48 kHz. Active outputs were FL, C, FR,
SL, SR, TML, TMR and the shared SW group. Inactive configured speakers used control
value 1; active outputs used 2, with unavailable slots using 0. The user confirmed
two physical subwoofers. Their configured count is separate from the single SW
indicator and from the .1 effects channel. The input-channel matrix returned only
zero controls for this object-audio stream, so it is not used to invent a layout.

The useful endpoints are `/goform/AppCommand.xml` (main-zone power, source and
sound mode) and `/goform/AppCommand0300.xml` (`GetAudioInfo`, `GetActiveSpeaker`).
Requests need an XML declaration and trailing CRLF; omitting the declaration
returned an empty `rx` despite HTTP 200. Observed replies use HTTP/1.0 and an
EOF-delimited XML body, without Content-Length. The newer browser interface is
at port 11080. The supplied ASCII control-protocol workbook's `CV?` query reports
configured speakers' trim levels, not active output channels.

## Implementation and checks

The existing HTTP observer owns the nonblocking status client and its fixed 2 KiB
request and 16 KiB response buffers. It polls sequentially every five seconds,
limits receives to 4 KiB per 20 ms, and gives each request one second. It does not
use DNS, spawn threads or send power/input/volume/preset commands. A partial,
empty, oversized, unsupported or malformed response makes retained data stale.
Standby keeps configured speakers dim and clears active outputs. The observer
does not guess output routing from the selected decoder or speaker trim levels.

Tests exercise XML bounds, entities, channel controls, HTTP fragmentation and EOF,
empty/malformed/oversized/slow replies, recovery, standby and a shared two-subwoofer
group. Isolated verification playback checks byte accounting, underruns, heap
events and dashboard responsiveness while the fake AVR is queried. Real AVR
validation only reads status; it does not start audio or alter receiver settings.
