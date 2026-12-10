# Credits and origins

| Part | Origin | Authors | License |
|---|---|---|---|
| `codec/src` (pyrowave) | [Themaister/pyrowave](https://github.com/Themaister/pyrowave) a32b05e (incl. `metal/`) | Hans-Kristian Arntzen | MIT |
| `codec/src/Granite` | [Themaister/Granite](https://github.com/Themaister/Granite) 53090429 (+ volk, Vulkan-Headers) | Hans-Kristian Arntzen; Arseny Kapoulkine (volk); Khronos | MIT; MIT; Apache-2.0 / MIT |
| `codec/patches/0002`–`0011`, `0020` | Nonary/moonlight-qt (vendored-tree patches, via alantian/moonlight-qt); 0001 and 0004 dropped at the a32b05e bump (superseded upstream) | Chase Payne (Nonary); 0020 also nerdytyphanie (moonlight-qt 47b8310d) | patch code follows the file it patches (MIT) |
| `codec/patches/0012`, `codec/metal/pyrowave_metal_symbols.h`, `build/pyrowave-metal.pri` | alantian/moonlight-qt 0bfd8d68 / 91ee207c (native Metal port integration, after andygrundman/moonlight-qt) | alantian | MIT (0012); GPLv3 |
| `codec/patches/0101` | DELOS-STREAM/moonlight-android 7ce3e6b4, ported in alantian/moonlight-android 6887c690 | Delos authors | MIT (Granite) |
| `codec/fetch.sh` | pinned checksummed fetch idea from aixile's moonlight-ios `prepare-pyrowave.sh`; prune lists from Nonary's `vendor-pyrowave.ps1` | | GPLv3 |
| `codec/scripts/` | Nonary/moonlight-qt `scripts/regenerate-pyrowave-*.py` | Chase Payne | GPLv3 |
| `core/pyrowaveframing.*` | Nonary/moonlight-qt `app/streaming/video/pyrowave/` + host resolution cap (alantian/moonlight-qt b8d83d6e) | Chase Payne; alantian | GPLv3 |
| `core/pyrowavecompression.*`, `docs/compression.md` | Nonary/moonlight-qt `pyrowave/compression/` (f9e09df5) | Chase Payne | GPLv3 |
| `core/pyrowave{bitrate,bandwidth,linkpolicy,calibrationpolicy,packetlosswarning}.h` | Nonary/moonlight-qt | Chase Payne | GPLv3 |
| `third_party/lz4` | [lz4/lz4](https://github.com/lz4/lz4) v1.10.0 | Yann Collet | BSD-2-Clause |

The core files were moved here from alantian/moonlight-qt at vibe 06ad674d without functional
changes (only their `#include` paths); their history is in that repository
(`git log --follow app/streaming/video/pyrowave/<file>`).
