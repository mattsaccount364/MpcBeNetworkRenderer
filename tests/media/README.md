# Audio test media

Git LFS stores five generated WAV files (517,632,340 bytes). The integrity suite
downloads two M2TS clips (213,544,960 bytes) on demand. All seven files live
in this directory locally. Their exact sizes and SHA-256 hashes are pinned in
[`../integrity_media.json`](../integrity_media.json).

| File | Content |
| --- | --- |
| `helicopter.m2ts` | Real Dolby TrueHD/Atmos clip, about 203 MB |
| `bond-dtshdma.m2ts` | Real DTS-HD MA clip, about 10.5 MB |
| `pcm16.wav` | 16 seconds, 8 channels, 48 kHz, S16 |
| `pcm24.wav` | 16 seconds, 6 channels, 48 kHz, packed S24 |
| `pcm32.wav` | 16 seconds, 8 channels, 192 kHz, S32 |
| `float.wav` | 16 seconds, 8 channels, 48 kHz, float32 |
| `pcm32-load.wav` | 60 seconds, 8 channels, 192 kHz, S32 |

The Dolby clip comes from the [Kodi sample list](https://kodi.wiki/view/Samples)
and the DTS-HD clip from the [FFmpeg DTS sample archive](https://samples.ffmpeg.org/A-codecs/DTS/).
These third-party clips are excluded from Git and the project's license.
Keep them local. The WAVs contain deterministic per-channel sequences generated
by `tests/integrity_media.py`.

Git LFS normally retrieves the WAVs during clone. If they are still pointers,
run the following from the repository root.

```powershell
git lfs install --local
git lfs pull --include="tests/media/*.wav"
```

`./mpcna.ps1 test integrity` prepares all seven files, even for a targeted
rerun. To download and verify them without starting a player or Pi test, run
the following command.

```powershell
py -3 tests/integrity_media.py
```

Existing fixtures are checked and reused. Missing WAVs can be regenerated.
The script reports mismatched files and unresolved LFS pointers without
overwriting them. Machine-specific manifests remain under ignored
`build/integrity/media/`. Captures and reports remain under `build/integrity/runs/`.
Pi source archives exclude this directory because playback streams from Windows.
