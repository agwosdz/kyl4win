# Kraken decoder — license & attribution

`src/kraken.h` is a C++20 port of the Kraken (newLZ) chunk decoder from
**LibProsperoPkg / Packwright**:

- Upstream file: `third_party/Packwright/src/Packwright.Pkg/PFS/Compression/Oodle/KrakenDecoder.cs`
- Project: LibProsperoPkg ("Packwright"), Copyright (C) 2026 SvenGDK
- License: **GNU GPL-3.0-or-later** (see `third_party/Packwright/LICENSE` if vendored,
  otherwise https://www.gnu.org/licenses/gpl-3.0.html)

The port is a derivative work of GPL-3.0-covered code and is therefore itself
distributed under the **GNU GPL-3.0-or-later**. Section 13 of the GPLv3 expressly
permits conveying a work that links/combines GPLv3-covered code. The rest of
kyl4conv-win is unaffected by this notice; only the Kraken decoding component
(`src/kraken.h`, used by the `.pkg` → `.lz4.zar` conversion path) carries GPL-3.0.

The decoder implements:

- PFSv3 Kraken block decoding (one or two independent 128 KiB newLZ sub-chunks per block),
- the post-seed `0x80` "excess" framing and continuation-byte excess-count parse,
- both literal models (raw and sub/delta),
- Huffman entropy arrays (chunk types 2/4) in both code-length encodings,
- chunk type 0 (raw / memcpy-short).

Chunk types 1 (TANS), 3 (RLE) and 5 (recursive / multi-array) are reported as
`UnsupportedEntropy` rather than silently failing; level-7 nwonly blocks observed in
PS5 packages use only raw + Huffman.

No part of this notice requires the GPL-3.0 text to be reproduced here; the full
license is available at the URL above and in the vendored Packwright tree.