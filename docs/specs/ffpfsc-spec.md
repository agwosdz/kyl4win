# FFPFSC / Pfsc / PFS Format Specification (research summary)

Purpose: clean-room reference for a C++ **reader** of the PS5 jailbreak-side image
formats: `.ffpfsc` (PFS wrapper around a PFSC-compressed payload), `.ffpfs` (plain PFS),
and the inner **PFSC** block container.

Research date: 2026-12-07. Every claim below is tagged:

- **[S1..S7]** — directly from a cited source (URLs in §8).
- **[I]** — my inference / cross-check synthesis (no single source states it verbatim).

> **Documentation status: the format is only indirectly documented.** No official Sony spec
> exists publicly, and PSDevWiki documents only the PS4-era PFS base (no PFSC page). All
> PFSC/FFPFSC knowledge comes from open-source re-implementations that were themselves
> reverse-engineered from Sony debug tooling output and validated against real images.
> The implementations listed in §8 are mutually consistent and were verified byte-identical
> against each other (Alembic's oracle tests), which is the strongest evidence available.

---

## 1. Terminology

- **PFS** ("Playstation/Prospero File System", loosely based on FreeBSD UFS): the filesystem
  used for PS4/PS5 game content. PS4 version = 1, PS5 version = 2. **[S1][S2]**
- **PFSC**: a per-64-KiB-block compressed container (magic `0x43534650` = ASCII `"PFSC"`),
  used by the jailbreak scene to compress a single inner image (exFAT / UFS2 / PFS). **[S3][S4][S5]**
- **FFPFSC** (`._ffpfsc` / `.ffpfsc`): an *unsigned PFS image* whose user root holds exactly
  one file; that file's payload is a PFSC container. Also written `.ffpfsc`. **[S5]**
- **FFPFS** (`.ffpfs`): a plain (uncompressed) unsigned PFS image with the game tree in
  `uroot`. **[S5]**
- **FFPKG** (`.ffpkg`): a UFS2 image (not covered in depth here; superblock magic
  `0x19540119` at file offset `0x10000 + 0x55C`). **[S4]**

---

## 2. PFS header / superblock (block 0)

All fields little-endian. Offsets from the start of block 0. **[S1][S2][S3][S4][S5][S6][S7]**

| Offset | Size | Field | Value / notes |
|-------|------|-------|---------------|
| 0x00 | 8 (int64) | version | `1` = PS4, `2` = PS5. FFPFSC/FFPFS use `2`. |
| 0x08 | 8 (int64) | magic | `20130315` (decimal; `0x01334444`-ish family — the literal value is decimal 20130315, evocative of "March 15 2013"). |
| 0x10 | 8 | id | always 0 in unsigned images. |
| 0x18 | 1 | fmode | 0. |
| 0x19 | 1 | clean | 0. |
| 0x1A | 1 | ronly | `1` for read-only filesystems (set to 1 by FFPFSC builders). |
| 0x1B | 1 | rsv | 0. |
| 0x1C | 2 (uint16) | mode | bit0 `0x1` signed; bit1 `0x2` 64-bit inodes; bit2 `0x4` encrypted; bit3 `0x8` case-insensitive. Unsigned FFPFSC images have mode `0` or `0x8`. |
| 0x1E | 2 | unk1 | 0. |
| 0x20 | 4 (uint32) | blocksz | power of two, min 0x1000, max 0x100000 in FFPFSC tooling (PSDevWiki says min 4 KiB / max 32 MiB generally). Default `0x10000` (64 KiB). |
| 0x24 | 4 | nbackup | 0. |
| 0x28 | 8 (int64) | nblock | leading blocks; always `1` (the header block itself). |
| 0x30 | 8 (int64) | ndinode | inode count. FFPFSC = `4`. |
| 0x38 | 8 (int64) | ndblock | total data block count of the image. |
| 0x40 | 8 (int64) | ndinodeblock | number of inode-table blocks. |
| 0x48 | 8 (int64) | superroot_ino | inode index of the super root (PSDevWiki; FFPFSC builders rely on inode 0 being super root — see §4). |
| 0x50 | 0x310 | InodeBlockSig | an embedded `DinodeS64`-layout signature record describing the inode-table block (see §4.3). |
| 0x368 | 4 (uint32) | marker | `1` when unsigned/no-seed (LibOrbisPkg & FFPFSC builders). |
| 0x36C | 4 (uint32) | UnknownIndex | used only when a seed is present (signed/encrypted images). |
| 0x370 | 16 | seed | crypt seed (encrypted images); zero in unsigned images. MkPFS reports header digest region at 0x380/size 0x5A0 for signed images. |

Sources: PSDevWiki PFS page **[S1]** (offsets 0x00–0x48 + C struct), LibOrbisPkg
`PfsStructs.cs` **[S2]** (full field list incl. 0x368/0x36C/0x370), PS5PKGTool
`FfpfscImage.cs` `BuildHeader` **[S5]**, MkPFS `consts.py`/`pfs.py` **[S3]**,
Alembic `pfsc.hpp`/`pfs_image.cpp` **[S4]**.

Mode-bit cross-check: MkPFS names bit3 `PFS_MODE_CASE_INSENSITIVE = 0x8` **[S3]**;
LibOrbisPkg names it `UnknownFlagAlwaysSet = 0x8` **[S2]** (PS4 images always set it).
For FFPFSC, PS5PKGTool writes mode = `0x8` when case-insensitive (default true), else `0` **[S5]**.

---

## 3. PFSC container ("Pfsc" inner format)

The PFSC container is what FFPFSC's payload file holds. All fields little-endian; all
offsets in this section are **relative to the start of the PFSC payload** (which for FFPFSC
starts at the payload inode's first data block).

### 3.1 Header record (0x30 bytes used; table starts at 0x400)

**[S3][S4][S5][S6][S7] — all five implementations agree exactly.**

| Offset | Size | Field | Value / validation |
|-------|------|-------|--------------------|
| 0x00 | 4 (uint32) | magic | `0x43534650` (`"PFSC"`). Note LibOrbisPkg's writer emits it big-endian as `0x50465343` int32, which is the same 4 bytes `P F S C` in file order. |
| 0x04 | 4 (int32) | unk4 | must be `0`. |
| 0x08 | 4 (int32) | version ("unk8") | `6` for PS5. (Alembic also defines `kVersionFieldPs4 = 2`, read-only.) |
| 0x0C | 4 (int32) | block size (logical) | `0x10000` (64 KiB). |
| 0x10 | 8 (int64) | block size mirror | same value, 64-bit (`BlockSz2`). |
| 0x18 | 8 (int64) | offset-table offset | `0x400`. |
| 0x20 | 8 (u64) | data offset | absolute offset where block data starts; >= `0x10000`, multiple of `0x10000`. Usually exactly `0x10000`. |
| 0x28 | 8 (int64) | padded logical length | block_count * 0x10000; non-negative, multiple of block size. |

LibOrbisPkg's `PFSCHdr` (`StructLayout(Pack=4, Size=0x30)`) confirms the field order:
`Magic, Unk4, Unk8, BlockSz(int), BlockSz2(long), BlockOffsets(long), DataStart(ulong), DataLength(long)`. **[S6]**

### 3.2 Offset table

- Located at offset `0x400` from payload start. **[S3][S4][S5][S6][S7]**
- `(block_count + 1)` entries, each **8 bytes (u64)**, absolute offsets from payload start.
- `block_count = padded_logical_length / 0x10000`.
- Invariants (validated by every reader): `offsets[0] == data_offset`; entries
  non-decreasing; every value <= stored length; each stored span
  `offsets[i+1] - offsets[i]` is positive and <= `0x10000`. **[S5][S6][S7]**
- Max block count: `16,777,216` (~1 TiB logical ceiling) in PS5PKGTool and Alembic. **[S5][S4]**

### 3.3 Header sizing rule

Initial layout reserves the first `0x10000` bytes for header+table. The table capacity in
that window is `0x10000 - 0x400 = 0xFC00` bytes. If `(block_count + 1) * 8 > 0xFC00`,
extra whole 64-KiB blocks are prepended so the header size is:

```
header_size = 0x10000 + extra_blocks * 0x10000
extra_blocks = ceil(max(0, (block_count+1)*8 - 0xFC00) / 0x10000)
```

This guarantees the table never overlaps the data region. **[S3][S4][S7]**
(LibOrbisPkg's writer uses the same formula with `0xFC00` written literally.) **[S6]**

### 3.4 Per-block compression (the decode rule)

For block *i*, stored bytes = `payload[offsets[i] .. offsets[i+1])`, stored size
`sz = offsets[i+1] - offsets[i]`:

- `sz == 0x10000` → **stored raw** (copy through). **[S3][S4][S5][S6][S7]**
- `sz < 0x10000` → **zlib deflate stream**; inflate must yield exactly `0x10000` bytes
  (MkPFS/Alembic/PS5PKGTool require exact size, no trailing data). **[S3][S4][S5]**
  - LibOrbisPkg's *PS4* PFSCReader instead strips a **2-byte prefix** before
    `DeflateStream` (raw-deflate, no zlib header): `Read(sectorOffset + 2, size-2)`.
    This is the PS4 debug-tool variant; PS5 FFPFSC images use full zlib streams. **[S6][I]**
- `sz > 0x10000` → LibOrbisPkg zero-fills (PS4 quirk); PS5 readers reject. **[S6][I]**

Encoder-side rules (for understanding why blocks are raw vs zlib; not needed for reading):
- PS5PKGTool / Alembic: zlib level 9 (PS5PKGTool) / default 6 (Alembic option); keep
  compressed only if it shrinks by >= 5% (`minimum_gain_percent = 5`). **[S4][S5]**
- MkPFS: default zlib level 6, per-block gain threshold (CLI-tunable), pads short blocks
  with zeros before compressing. **[S3]**
- PS5-Game-Compressor (console-side): zlib level 7, gain threshold 5%, force-raw for
  executables. **[S7-ref index, MkPFS notes]**
- Backend caveat: ISA-L-generated zlib streams can trip the PS5 hardware decompressor;
  zlib/zlib-ng streams are safe. **[S3 (MkPFS compression.py)]**

### 3.5 Kraken (not PFSC, but adjacent)

Sony's debug tooling (LibProsperoPKG / ProsperoPkgTool) uses **Kraken** (Oodle) block
compression for FPKG inner images — a different codec from PFSC-zlib, with its own
"PFSC container" terminology in that codebase (`ProsperoCompressedPfsFile`). For a
jailbreak-side FFPFSC *reader*, only the zlib PFSC above matters. Kraken blocks live inside
FPKG (`\x7FFIH` finalized images), not inside `.ffpfsc`. **[S8]**

---

## 4. Inode structure and the 4 FFPFSC inodes

### 4.1 Inode layouts

- Unsigned 32-bit inode `di_d32`: **size `0xA8`** (168 bytes). **[S1][S2][S3][S5]**
- Signed 32-bit `di_s32`: `0x2C8`; signed 64-bit `di_s64`: `0x310` (32-byte signature +
  8-byte block pointer per entry). **[S2][S3]**
- Inodes are packed in the inode-table blocks starting at block 1 (`blockSize * 1`);
  `blockSize / 0xA8` inodes per block; inodes never cross a block boundary. **[S1][S3]**

`di_d32` field layout (all LE): **[S1][S2][S3][S5] agree**

| Offset | Size | Field |
|-------|------|-------|
| 0x00 | 2 | mode (see bits below) |
| 0x02 | 2 | nlink |
| 0x04 | 4 | flags (see bits below) |
| 0x08 | 8 | size (logical; for compressed files = decompressed size) |
| 0x10 | 8 | size_compressed (stored size) |
| 0x18 | 0x30 | 4 x int64 unix timestamps, then 4 x uint32 nanoseconds |
| 0x48 | 4 | uid |
| 0x4C | 4 | gid |
| 0x50 | 0x10 | spare/unk (2 x uint64, zero) |
| 0x60 | 4 | blocks (block count) |
| 0x64 | 0x30 | db[12] — 12 direct block numbers (int32; `-1` = unused) |
| 0x94 | 0x14 | ib[5] — 5 indirect block numbers (int32) |

Mode bits: `0x4000` directory, `0x8000` file, low 9 bits = POSIX rwx (FFPFSC uses `0x16D`
= r-x for all). Flags bits: `0x1` **compressed** (`InodeFlagCompressed`), `0x10` readonly,
`0x20000` internal (super root / FPT). **[S1][S2][S3][S5]**

Compressed-file semantics: `flags & 0x1` set → the file's data blocks hold a **PFSC
container**; `size` = logical (padded) length, `size_compressed` = stored PFSC length
(MkPFS `ParsedInode.logical_size/stored_size` swap; PS5PKGTool `FfpfscImage` inspects the
payload inode as PFSC with `inodes[3].Size` as stored length). **[S3][S5]**
Note the two projects name the fields oppositely; the *on-disk* meaning is: field at 0x08
(`size`) is what PS5PKGTool passes as the PFSC **stored** length and what MkPFS calls
`size_compressed` for compressed files — **[I]** treat inode 0x08 = stored length, 0x10 =
logical length for compressed inodes, and verify by cross-checking the PFSC header's own
`padded_logical_length` field, which is self-describing.

### 4.2 The 4 inodes of an FFPFSC (unsigned, 32-bit)

Layout fixed by PS5PKGTool `FfpfscImage.CreateCoreAsync` (matched byte-for-byte by
Alembic): **[S5][S4]**

- inode table: `inodeBlockCount = ceil(4 / (blockSize / 0xA8))` = 1 block for any
  blockSize >= 0x1000 (4 * 0xA8 = 0x2A0 <= 0x1000).
- Block layout: block 0 = header; blocks `1 .. inodeBlockCount` = inode table; then:
  - block `1 + inodeBlockCount` = **super root** directory block (inode 0)
  - next block = **flat_path_table** file (inode 1)
  - next block = **reserved empty block** (collision-resolver slot, unused)
  - next block = **uroot** directory block (inode 2)
  - next block = **payload** (inode 3) — the PFSC container data start
- Inode 0 (super root): mode `dir|0x16D`, nlink 1, flags `internal|readonly`, size =
  blockSize, db[0] = its block. Dirents: `flat_path_table` (file, ino 1), `uroot`
  (directory, ino 2). (No `collision_resolver` dirent in the fixed FFPFSC layout.)
- Inode 1 (flat_path_table): mode `file|0x16D`, nlink 1, flags `internal|readonly`,
  size = FPT length (8 bytes for a single-entry FPT), db[0] = its block.
  FPT content: one 8-byte entry `{hash("/" + innerName), inode 3}` (no dir bit for the
  payload file). PS5PKGTool's verifier checks exactly this. **[S5]**
- Inode 2 (uroot): mode `dir|0x16D`, nlink 3, flags `readonly`, size = blockSize,
  db[0] = its block. Dirents: `.` (type 4, ino 2), `..` (type 5, ino 2),
  `<innerName>` (type 2, ino 3).
- Inode 3 (payload): mode `file|0x16D`, nlink 1, flags `readonly|compressed (0x1)`,
  size = PFSC stored length, size_compressed = logical length, blocks =
  ceil(storedLen/blockSize), db[0] = payload block.
- Header written after payload encoding with final `ndblock = payloadBlock + payloadBlocks`.
- Default PFS block size `0x10000`; case-insensitive mode default true. **[S5]**

General PFS (MkPFS tree builds) instead assigns inodes 0/1/2(/3) to super root / FPT /
collision_resolver (if needed) / uroot, then dirs, then files; super root dirents are
`flat_path_table`, optional `collision_resolver`, `uroot`. **[S3]** The "4 inodes"
constant applies to the FFPFSC single-payload wrapper specifically. **[I]**

### 4.3 InodeBlockSig in the header (offset 0x50, 0x310 bytes)

A `DinodeS64`-shaped record describing the inode-table block. FFPFSC builders write:
mode 0, nlink 1, flags `readonly` (0x10) unsigned, size = size_compressed =
`inodeBlockCount * blockSize`, 4 timestamps, blocks = inodeBlockCount, and `db[0] = 1`
(the inode table starts at block 1) at sig offset 0x88 (= 0x68 + 32). MkPFS writes the
same with `db_base = 0x68`, entries of 40 bytes (32-byte zero sig + 8-byte block). **[S3][S5]**

### 4.4 Dirents

8-byte-aligned entries: **[S1][S2][S3]**

| Offset | Size | Field |
|-------|------|-------|
| 0x00 | 4 | ino (inode index) |
| 0x04 | 4 | type: 2=file, 3=directory, 4=`.`, 5=`..` |
| 0x08 | 4 | namelen |
| 0x0C | 4 | entsize (total entry size, 8-byte aligned; = align8(namelen + 17)) |
| 0x10 | namelen+1 | name + NUL (ASCII only in FFPFSC tooling) |
| ... | pad | zero padding to entsize |

MkPFS `ent_size = align8(name_length + 17)` — the +17 accounts for the 16-byte header
plus NUL. **[S3]** LibOrbisPkg caps dirent size at 280 bytes (`MaxSize`). **[S2]**
Directory blocks: at least `.` and `..` plus all children; subdirectory inodes have nlink
incremented by parents. **[S1]**

### 4.5 flat_path_table (FPT)

File above `uroot`; maps uppercase-folded path hashes to inode numbers for fast lookup.
Entries: `{uint32 hash; uint32 inode_or_flags}` sorted ascending by hash. Hash:
`h = 0; for c in path: h = (uppercase(c) + 31*h) mod 2^32`. Directory entries OR the inode
with `0x20000000`; hash collisions are marked `0x80000000 | offset` into a synthetic
`collision_resolver` stream of dirent-style records (groups padded by 0x18 zero bytes).
FFPFSC payloads hash the full path `"/" + innerName` (leading slash included). **[S1][S2][S3]**

---

## 5. Detection and inner-filesystem identification

### 5.1 Detecting a top-level image

PS5PKGTool's `Ps5ImageFormatProbe` (extension-independent): **[S4]**

- **exFAT**: bytes 3..8 == `"EXFAT"` (the 8-byte OEM ID `EXFAT   ` at boot-sector offset 3;
  MkPFS checks `vbr[3:11] == b"EXFAT   "`). **[S3][S4]**
- **PFS**: int64 at offset 0x08 == `20130315` (with version 2 at 0x00 for PS5). **[S4]**
- **UFS2**: uint32 at `0x10000 + 0x55C` == `0x19540119` (UFS2 superblock magic at its
  standard in-superblock offset 0x55C; the FFPKG image places the UFS2 superblock at 0x10000). **[S4]**
- **PFSC payload** (inside a PFS payload inode): uint32 at payload start == `0x43534650`.
  **[S3][S4][S5]**

`PlainPfs.TryCreate` validates a nested/standalone PFS by: version==2 && magic==20130315,
mode has only the case-insensitive bit set, blockSize power-of-two in [0x1000, 0x100000],
nblock==1, inodeBlockCount==1, inodeCount in [3, blockSize/0xA8], blockCount sane. **[S5]**

### 5.2 Identifying the inner filesystem of an FFPFSC payload

After decoding the PFSC payload (inode 3), PS5PKGTool `FfpfscVolume` probes the decoded
stream (`Ps5ImageFormatProbe.Detect`): **[S4]**

1. `Exfat` — `EXFAT` OEM ID at decoded offset 3 → open as exFAT volume.
2. `Pfs` — PFS magic at decoded offset 8 → either a plain PFS tree (`PlainPfs`, walked via
   dirents from inode 2/uroot, depth cap 16) or a nested FFPFSC-style container (recursion).
3. `Ufs2` — UFS2 magic at decoded offset 0x1055C → open as UFS2 volume.
4. else `Unknown`.

Alembic currently supports exFAT and UFS2 payloads; nested PFS payloads are marked
experimental/missing in its reader matrix. **[S4-notes]**

### 5.3 Nested unwrapping depth

PS5PKGTool `FfpfscImage.ExtractVolumeToDirectoryAsync`: if the inner filesystem is PFS and
not a plain tree, it recurses via `FfpfscVolume.Open(payloadStream)` with
**`MaximumUnwrapDepth = 4`** container layers (error beyond that). In practice FFPFSC
containers are single-layer (PFS wrapper → PFSC → exFAT/UFS2); the nesting support exists
for PFS-payload variants. **[S5]** Alembic's conversion matrix shows FFPFSC payloads of
exFAT, UFS2, or PFS, with UFS2 unwrapped on conversion. **[S4-notes]**

---

## 6. Minimal read path (recommended for the C++ reader)

Given an `.ffpfsc` file, the smallest structure set to reach the inner files:

1. **Read PFS header (block 0, first 0x50 bytes suffice for detection + geometry):**
   verify `version == 2` (accept 1) and `magic == 20130315` at 0x08; read `mode` (0x1C),
   `blockSize` (0x20), `ndinode` (0x30), `ndblock` (0x38), `ndinodeblock` (0x40).
   Reject signed (mode bit0) / encrypted (bit2) / 64-bit-inode (bit1) images — unsigned
   32-bit only, matching every reader here. **[S3][S4][S5]**
2. **Read the inode table** at `blockSize * 1`, `ndinode` x 0xA8 bytes. No signature
   verification is possible or needed for unsigned images (all sig fields are zero).
3. **Locate the payload inode**: for the canonical FFPFSC layout it is inode 3 with
   `flags & 0x1` (compressed); robustly: walk super root (inode 0) dirents → `uroot`
   (inode from dirent) → its single file dirent. Read `db[0]` and `size`/`size_compressed`
   of the payload inode; payload data starts at `db[0] * blockSize`.
4. **Parse the PFSC header** at the payload offset: magic `0x43534650`, version 6,
   block size 0x10000, table offset 0x400, data offset, padded logical length. Compute
   `block_count = logical_len / 0x10000`.
5. **Read the offset table** at `payload + 0x400`: `block_count + 1` u64 entries.
   Validate `offsets[0] == data_offset`, monotonicity, bounds.
6. **Decode blocks on demand**: for a read of file offset range, map to PFSC block indices,
   fetch stored span `offsets[i]..offsets[i+1]`, and either copy (span == 0x10000) or
   zlib-inflate to exactly 0x10000 bytes. No whole-image decode needed; blocks are
   independent (this is what lets tools random-access inner files). **[S4][S5]**
7. **Identify the decoded payload** by signature (exFAT OEM ID / UFS2 magic / PFS magic)
   and hand it to the corresponding reader; for exFAT/UFS2 you can stream files directly
   from decoded 64-KiB windows.

**Verification can be skipped entirely for reading**: none of the readers (PS5PKGTool,
Alembic, MkPFS `tree/unpack --deep`) require SHA-256/CRC verification to decode; those
exist for build-time oracle checks and the `.vhash` sidecar of PS5-Game-Compressor.
The only structural validation worth keeping: PFSC header sanity, offset-table monotonicity
and bounds, and exact 0x10000 inflate output. **[S4][S5][S7]**

Optional hardening: verify the FPT single entry `hash("/"+name) -> inode 3` and the
uroot dirents, as PS5PKGTool's `Inspect` does, to catch corrupted wrappers early. **[S5]**

---

## 7. Open questions / uncertainty

- **PFSC version field semantics**: `6` is universal in PS5 tooling; LibOrbisPkg's PS4
  reader has the check commented out (it accepted other values). Whether the PS5 kernel
  enforces it is unverified. **[S6][I]**
- **2-byte zlib prefix (PS4 PFSC)**: LibOrbisPkg strips 2 bytes before raw-deflate for
  PS4 debug images; no PS5 FFPFSC sample in the studied repos uses it. If the reader must
  tolerate PS4-era PFSC, add a fallback: on inflate failure, retry skipping 2 bytes as
  raw deflate. **[S6][I]**
- **Inode size/size_compressed naming** (§4.1): projects disagree on which field is
  "logical"; trust the PFSC header's self-describing `padded_logical_length` over inode
  fields when they conflict. **[I]**
- **Kraken/PFSC-v3** used by Sony debug tooling inside FPKGs is out of scope for `.ffpfsc`
  but would be needed for full FPKG support. **[S8]**
- PSDevWiki has **no PFSC page**; the PFSC spec here rests on implementation consensus
  (five independent codebases, oracle-verified against each other), not on a published
  spec document.

---

## 8. Sources

- **[S1]** PSDevWiki — PFS (PS4): https://www.psdevwiki.com/ps4/PFS
  (retrieved 2026-12-07 via Wayback Machine snapshot; Cloudflare blocks direct fetch).
  Header/superblock offsets, `di_d32` struct, dirents, root finding, FPT hash function.
- **[S2]** LibOrbisPkg (maxton) — `LibOrbisPkg/PFS/PfsStructs.cs`, `PFSCReader.cs`,
  `PFSCWriter.cs`, `FlatPathTable.cs`:
  https://github.com/maxton/LibOrbisPkg (master). PfsHeader/PfsMode/InodeFlags/DinodeD32/
  D32=0xA8/S32=0x2C8/S64=0x310; PFSCHdr struct; PFSCWriter header comment block.
- **[S3]** MkPFS (PSBrew) — Python reference implementation:
  https://github.com/PSBrew/MkPFS — `mkpfs/consts.py` (all PFS/PFSC constants),
  `mkpfs/pfs.py` (header pack/parse, inode ser/de, PFSC encode/decode, FPT),
  `mkpfs/compression.py` (zlib backend notes). GPL-3.0.
- **[S4]** PS5PKGTool (pearlxcore) — C# reference:
  https://github.com/pearlxcore/PS5PKGTool — `PS5PKGTool.Ffpfsc/`: `PfscCodec.cs`
  (PFSC constants + header table), `FfpfscImage.cs` (4-inode FFPFSC layout, BuildHeader,
  PlainPfs, MaximumUnwrapDepth=4), `FfpfscVolume.cs` (inner-FS detection),
  `ImageFormatProbe.cs` (signature probes), `FfpfscModels.cs`.
  Alembic (fthdgn-gh) — C++ port, oracle-verified byte-identical to PS5PKGTool/MkPFS:
  https://github.com/fthdgn-gh/Alembic — `src/core/pfsc.cpp`, `pfs_image.cpp`,
  `ffpfsc.cpp`, `include/alembic/pfsc.hpp`, `docs/NOTES.md`.
- **[S5]** (merged into S4 above; FFPFSC layout constants: `PfsMagic=20130315`,
  `PfsVersion=2`, `InodeSize=0xA8`, `PermissionsRx=0x16D`, `InodeFlagCompressed=0x1`,
  `InodeCount=4`, payload inode 3.)
- **[S6]** LibOrbisPkg PFSCReader/Writer PS4 variants (2-byte deflate prefix, zero-fill
  for oversized sectors; `PFSCWriter` framing-only writer with the canonical header
  comment: magic 0x00, unk 0x04, block size 0x0C/0x10, offsets ptr 0x18, data start 0x20,
  data length 0x28, blocks at 0x400, data at 0x10000).
- **[S7]** PS5-Game-Compressor (juma-sayeh) — console-side PFSC builder: zlib level 7,
  gain threshold 5%, `.vhash` per-block SHA-256 sidecar, fixed outer-PFS wrapper with
  superroot/FPT/uroot/nested-image. Via MkPFS reference notes:
  https://github.com/juma-sayeh/PS5-Game-Compressor and
  https://github.com/PSBrew/MkPFS/tree/main/.claude/skills/related-projects-index/references
- **[S8]** LibProsperoPKG (SvenGDK) — Sony-debug-tooling-parity C# library (FPKG/PFSC-Kraken
  side): https://github.com/SvenGDK/LibProsperoPKG — `docs/ps5-pkg-format.md` (§3.4 PFSC),
  `docs/implementation-status.md`. ProsperoPkgTool: https://github.com/pearlxcore/ProsperoPkgTool
- ShadowMountPlus (drakmor) — the jailbreak-side mounter that consumes these images:
  https://github.com/drakmor/ShadowMountPlus (PFS support experimental; `.ffpkg`/exFAT
  recommended). Via MkPFS reference notes (S7 folder).

### Retrieval notes

- GitHub repo/file listing and raw.githubusercontent.com fetches worked throughout.
- psdevwiki.com returns 403/Cloudflare to automated fetchers; the PS4 PFS page content was
  recovered from `https://web.archive.org/web/2024/https://www.psdevwiki.com/ps4/PFS`.
- GitHub code search requires auth; file-level access via raw URLs does not.
