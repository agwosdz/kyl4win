# kyl4win

Windows-native converter and verifier for **KYL4** archives (`.lz4.zar` — the ZArchive
container with LZ4-HC blocks), ported from `kyl4conv` in
[MastaG/KytyPS5-Native](https://github.com/MastaG/KytyPS5-Native) (PR #9 / branch `bc250`).
It creates and verifies KYL4 archives directly on Windows: no WSL, no external DLLs.

```
kyl4conv.exe <in.zar | in.exfat | in.ffpfsc | in.ffpkg | .pkg | game_folder>
             [out.lz4.zar] [hc_level=N] [threads=N|auto] [--no-verify] [--no-space-check] [--tui]
```

## Input formats

The input format is detected automatically (folder vs file, filesystem signature for images):

| Input | Detection | What happens |
|---|---|---|
| Game folder | is a directory | One multi-threaded pass folder → KYL4. Symlinks ignored; unreadable entries skipped with a warning. |
| `.zar` (ZArchive zstd) | `ZAR1` footer, version 1 | zstd → KYL4 conversion; metadata sections (names, file tree, dir/meta) copied unchanged. An already-KYL4 `.zar` is rejected. |
| `.exfat` image | `"EXFAT   "` at offset 3 | Every file read block-by-block through the cluster chain and streamed into the KYL4 pipeline. |
| `.ffpfsc` image | PFS magic `20130315` at offset 8 | Unsigned PFS whose payload is a PFSC container (zlib, 64 KiB blocks, decoded on demand via miniz). The inner filesystem must be exFAT. |
| `.ffpkg` image | UFS2 superblock `0x19540119` | UFS2 (Fast File System) game dump; files read through the FFS pointer tree on demand. |
| `.pkg` (PS5 debug package) | FIH/LIH magic at offset 0 | Direct conversion (see below). Metadata-only packages are inspected, not converted. |

Everything is streamed straight into the final `.lz4.zar`: **no temp files, no intermediate
extraction** — compressed/decompressed blocks on demand, 128 MiB prefetch batches from a
dedicated reader thread, disk writes on a dedicated writer thread.

## Options

Options are recognized anywhere on the command line.

| Option | Meaning |
|---|---|
| `hc_level=N` | LZ4-HC compression level `2..12` (default `6`; higher = better ratio, slower). Out of range = error. |
| `threads=N\|auto` | Compression threads (default: all hardware threads). |
| `--verify` | Enable the input SHA-256 integrity check and per-block round-trip verification (default OFF). |
| `--no-verify` | Same as the default; kept for compatibility. |
| `--no-space-check` | Skip the pre-conversion free-space check. |
| `--tui` | Without arguments: interactive full-screen TUI (browser → options → confirm → live progress → results). With an input: full-screen progress dashboard. Inactive when stdout is not a console. |

### TUI features

- **Browser** with drive selector bar (1-9 / Left-Right), directories first, sizes and type
  tags, `/` type-to-filter, `T` type filter, `o` sort cycle, `H` hidden toggle, `c` clear
  selection, Home/End/PageUp/PageDown, Space multi-select for batch conversion, mouse wheel
  and click/double-click, and a `?` key-help overlay.
- **Live conversion progress inside the TUI**: conversions run on a worker thread while the
  frame shows the phase, bar, throughput, ETA and queue position (item i/N) — the alternate
  screen is never left. Esc or q cancels mid-run; the Results screen reports CANCELLED.
- **Confirm screen** shows the raw size, the prudent compressed estimate and the free space
  on the output volume before you start.
- **Persistence**: options and the last selection queue survive between runs
  (`%APPDATA%\kyl4conv\config.txt`).
- **Results** per input: status, original size, resolved archive, its size and ratio.
| `--batch <in1> <in2> ...` | Convert many inputs in one run. |
| `--help`, `-h`, `/?` | Usage. |

**Drag & drop:** dropping a folder or image on `kyl4conv.exe` opens a console and keeps the
window open at the end ("Press Enter to exit").

**Output name** (when omitted): input file → same name with `.lz4.zar` (overwrite asks for
confirmation); folder → `<folder>.lz4.zar` beside it (unit root → `archive.lz4.zar` in that
root). Input and output may not be the same path.

**Pre-conversion checks:** raw input size is measured (recursive scan for folders, O(1) for
files), the compressed size estimated (0.75× prudent ratio plus fixed archive overhead), and
compared with free space on the output volume: abort before any work if clearly insufficient,
warn within 10%.

**Safety:** verification is opt-in (`--verify`): every `.zar` input is SHA-256 verified
before conversion and every LZ4-HC block is decompressed and compared byte-for-byte before
being written. Default OFF for speed; `--no-verify` remains as an explicit no-op. On error the partial output is closed and deleted.

## `.pkg` (PS5 debug package) direct conversion

`kyl4conv.exe` detects debug `.pkg` files (FIH/LIH magic) and, when the package carries an
inner game image, converts it directly:

1. **Outer PFS** (`src/pfs.h`) — recursive superblock → dinode → dirent walk; files read
   through block lists (12 direct + up to five indirect levels, pointers validated against
   `Ndblock`). Debug packages use the plaintext seed `PPRPLAIN-NOAUTH!`.
2. **Inner image** (`src/pkg_inner.h`) — `naps_pkg_layout.dat` describes how `pfs_image.dat`
   (raw / Kraken-compressed / deduplicated spans) expands to the logical image; `InnerMount`
   rebuilds it **lazily** (small span cache), so a hundreds-of-GB image costs a few MB of RAM.
3. **Inner filesystem** — simplified PFS (0xA8 inodes, direct logical offsets) feeding the
   same tree/pipeline as the other formats.
4. **Kraken decompression** (`src/kraken.h`) — header-only C++20 decoder of Kraken chunks
   (newLZ/Oodle), raw + Huffman types. **GPL-3.0 component** — see
   `third_party/Kraken-NOTICE.md`.

Metadata-only packages (e.g. Ghost of Yotei) are inspected and reported "nothing to pack"
(exit code 4). Retail packages (signed byte `0x80`) are out of scope: their content is
encrypted with a console-provisioned key.

**Limitation:** only the **plaintext** outer PFS is wired. The XTS path (AES-XTS encrypted
outer image, EKPFS key ladder in `src/pkg_crypto.h`) is implemented and unit-tested
(12/12) but not yet connected to conversion.

## Getting the source

The five dependencies are git submodules, so clone recursively:

```
git clone --recursive https://github.com/agwosdz/kyl4win.git
```

Or clone plain and initialize the submodules afterwards:

```
git clone https://github.com/agwosdz/kyl4win.git
cd kyl4win
git submodule update --init --depth 1
```

To move the whole tree to the pinned dependency commits (e.g. after switching branches):

```
git submodule update --init --recursive --depth 1
```

A source distribution without `.git` (the `kyl4win_Zet_src.zip` archive) needs no manual
step: `build.cmd` clones the submodules' upstream repos at the pinned refs itself.

## Build requirements

- **Windows** (x64), PowerShell/cmd for `build.cmd`.
- **CMake** ≥ 3.20 and **Ninja** on `PATH`.
- **git** on `PATH` (dependency fetch/verify; not needed with `KYL4_SKIP_DEPS=1`).
- A C/C++ toolchain, either:
  - **MinGW-w64** (gcc/g++) on `PATH`, or a portable copy in `.toolchain\mingw64`; or
  - **MSVC** via Visual Studio / Build Tools with the "Desktop development with C++"
    workload (located automatically with `vswhere`).
- Disk space for the build tree and the submodules (a few hundred MB).

Run `build.cmd` from the repo root. It produces `build\kyl4conv.exe`, `build\kyl4-ztest.exe`,
`build\zarchive.exe`.

`build.cmd` first takes care of the third-party dependencies (see below), then selects a
toolchain in this order:

1. Portable MinGW-w64 in `.toolchain\mingw64` (if present).
2. MinGW-w64 already on `PATH`.
3. MSVC via Visual Studio / Build Tools, located with `vswhere`.

MinGW is preferred: it produces statically linked binaries needing no external DLLs. Both
toolchains produce working executables.

### Third-party dependencies

`third_party/` holds five **git submodules**, pinned to the commits this port was validated
against:

| Submodule | Pinned ref | Role |
|---|---|---|
| `lz4` | v1.11.1 | LZ4 / LZ4-HC compression |
| `zstd` | v1.5.7 | zstd compression for `.zar` input |
| `miniz` | 3.1.2 | zlib-subset DEFLATE for PFSC/FFPFSC blocks |
| `zarchive` | 965b66c (post-v0.1.2) | ZArchive reader/writer |
| `Packwright` | v1.5.3 | reference implementation the C++ ports follow |

`build.cmd` initializes the submodules when `.gitmodules` is present, clones them when the
tree is distributed without `third_party/`, fetches and checks out the pinned ref when they
are present, verifies a version marker per dependency, and re-applies the local patches:

- `patches/zarchive.patch` — the local zarchive deltas: `Footer::kVersionKYL4`, the
  overflow-safe `IsWithinValidRange`, the LZ4 block-decompress path in the reader, and two
  `GetName` bounds fixes.
- `patches/miniz_export.h` — the 4-line export stub miniz generates via CMake but does not
  ship at the repo root.

`KYL4_SKIP_DEPS=1` bypasses the whole dependency step when the tree is already complete.

## Tests

Standalone test binaries in `build/`: `pfs_test` (outer-PFS walk on a real package),
`pfs_blocks_test` (synthetic four-level block-list expansion and its error paths),
`kraken_test` / `kraken_oracle_test` (decoder vs reference vectors), `pkg_inner_test`,
`pkg_crypto_test` (NIST/RFC/FIPS vectors), `sha_256_test`, `clip_test`.

## Repository layout

```
src/          kyl4conv.cpp (pipeline, drivers, TUI engine) + header-only format readers
tests/        standalone test binaries
docs/specs/   format specifications (exFAT, FFPFSC, PS5 pkg, UFS2 ffpkg)
patches/      local dependency patches applied by build.cmd
resources/    PE version-info + manifest for the shipped binary
third_party/  submodules (see above)
_internal/    frozen PyInstaller bundle for the PS4 FFPFSC companion tools (not source)
```

## Licenses and attribution

- **Kraken decoder** (`src/kraken.h`): C++20 port of the Kraken (newLZ/Oodle) decoder from
  Packwright / LibProsperoPkg (SvenGDK), **GPL-3.0-or-later**; see
  `third_party/Kraken-NOTICE.md`. The Kraken component of this project inherits GPL-3.0.
- **PFS reader** (`src/pfs.h`): faithful port of Packwright's `ProsperoPfsReader.cs`
  (GPL-3.0-or-later).
- Other `third_party/` components keep their upstream licenses (BSD-2 LZ4, BSD+zstd zstd,
  public-domain miniz, MIT-zlib zarchive).