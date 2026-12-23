# Stream metadata and standby DTS-HD — 2026-11-16

The retained HDMI incident evidence showed the Denon connected in standby with
readable ELD advertising LPCM, DD+, AC3 and TrueHD, but no DTS or DTS-HD SAD.
The DTS-HD probe was rejected. After power-on and reopening MPC-BE, DTS-HD probes
and the DTS-HD MA stream succeeded. The shared AC3/DTS carrier probe could still
succeed because AC3 was advertised. This explains the observed core fallback;
Dolby Atmos continued to arrive because the Dolby carriers remained advertised.

The explicit `hdmi_dtshd_capable` setting now accepts DTS-HD in readable reduced
ELD for this known receiver. Both probing and ALSA preparation use this policy;
connector/read errors and actual device setup failures are still reported.

## Software checks

- Windows native C++20 codec tests passed. Header fixtures cover DTS:X/IMAX,
  MA/HRA precedence, DTS-ES Matrix/Discrete, DTS 96/24, Dolby Surround EX, source
  layouts/rates/depth, EAC3 dependent streams, raw DTS word forms, fragmentation,
  invalid boundaries and generation resets.
- All 12 native Pi CTest suites passed, including codec/HDMI allocation guards,
  output capture, receiver flow and transport recovery. Metadata inspection
  uses fixed storage and does not allocate or free during its guarded phase.
- The embedded-page DOM tests passed against the updated isolated verification
  receiver, including source/carrier separation, maximum-rate qualification,
  missing metadata, extension labels, policy text and HDMI evidence expansion.
- Replayed 11,042,816 bytes from the existing real-media DTS-HD MA integrity
  capture into the isolated receiver: 337 inspected headers, 5.1 speaker map,
  maximum 48 kHz, 24-bit source resolution, no malformed headers.
- Replayed 8,048,640 bytes from the existing TrueHD/Atmos capture: Atmos detected,
  7.1 speaker map, actual 48 kHz, source bit depth unknown, 25 inspected headers,
  no malformed headers.

These replays used explicit verification output without running the user's
players or opening HDMI. They validate received header interpretation, not AVR
lock or physical decoding. All seven fixtures were unchanged during testing. Real DTS:X and
standby hardware acceptance remain a check after deploying a numbered version.

Visual browser QA was unavailable: the browser access host failed and the native
Firefox approval timed out. The DOM checks do not establish pixel layout. The
HDMI history container has a 330px maximum height and internal scrolling.
