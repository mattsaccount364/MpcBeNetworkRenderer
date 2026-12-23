# Source provenance

## DirectShow BaseClasses

The Windows renderer uses [v0lt/BaseClasses at de6f4a9](https://github.com/v0lt/BaseClasses/tree/de6f4a9971efcd4f53b2ef94552914c5af25c638),
the revision pinned by MPC-BE. Its [README](third_party/BaseClasses/Readme.md)
identifies Microsoft's Win7Samples as the original source and notes changes by
the MPC-BE project. This repository also formats the files and preserves
dependency-sensitive include order.

Keep the original file headers and the [Microsoft MIT notice](third_party/BaseClasses/LICENSE.Microsoft)
with distributions that include the DirectShow code. The notice comes from
[Windows-classic-samples](https://github.com/microsoft/Windows-classic-samples/blob/434f6002bdf9cf9829406c3ff2b33387982d6168/LICENSE)
and covers Microsoft's original code. The pinned fork contains no separate
license file for its changes.

## Audio formats and player interfaces

* The IEC 61937 pause-burst construction in `include/netaudio/pause.hpp` is adapted from Kodi `AEPackIEC61937::PackPause`, Copyright 2010–2018 Team Kodi, GPL-2.0-or-later. The surrounding Kodi engine is not linked.
* MPC-BE revision `b1009012874db2bed9de89ce1f14acff5665490d` is the format/lifecycle reference. The player and its FFmpeg dependencies are not built or linked.
* Header interpretation in `pi/codec.cpp` is adapted from `src/DSUtil/AudioParser.cpp` at that MPC-BE revision, copyright 2011–2026 MPC-BE contributors, GPL-3.0-or-later. Its author list is preserved in `third_party/MPC-BE-AudioParser/Authors.txt`. The bounded bit reader and IEC61937 observer are local code; no MPC-BE or FFmpeg build dependency is introduced.
* Additional AC3/EAC3 and DTS header fields, extension validation and speaker tables in `pi/codec.cpp` and `pi/speakers.hpp` follow FFmpeg's `libavcodec/ac3_parser.c`, `dca.c`, `dca_core.c`, `dca_parser.c`, `dca.h` and `mlp_parse.h` in the same pinned MPC-BE checkout (LGPL-2.1-or-later). Copyright (c) 2003 Fabrice Bellard, 2003 Michael Niedermayer, 2007 Ian Caulfield; Copyright (C) 2004 Gildas Bazin, 2004 Benjamin Zores, 2006 Benjamin Larsson, 2007 Konstantin Shishkov, 2016 foo86. No decoder is linked; the resulting project remains GPL-3.0-or-later.
* `windows/winamp_output.hpp` independently declares the binary interface documented by the [Winamp output SDK](https://getwacup.com/sdk/Winamp/out.h); the SDK header itself is not distributed or linked.

The new project is distributed under GPL-3.0-or-later; see LICENSE. Preserve all third-party notices when distributing source or binaries.
