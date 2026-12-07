# PS5 Debug Package (.pkg / FPKG) Format — Reader Spec

Status: research summary for a clean-room C++ **reader** of PS5 debug packages (FPKG), i.e.
finalized images with magic `\x7FFIH` and signed byte `0x00`. Retail packages (signed byte
`0x80`) are **out of scope** — their image key is not derivable from public inputs.

Tagging convention (same as `ufs2-ffpkg-spec.md`):

- **[LPP]** — directly from SvenGDK/LibProsperoPKG source + its `docs/ps5-pkg-format.md`.
- **[PPT]** — directly from pearlxcore/ProsperoPkgTool source (the tool Alembic and PS5PKGTool
  vendor/port from; described as a clean-room reader).
- **[ALB]** — directly from Alembic C++ source (ports of ProsperoPkgTool readers).
- **[INF]** — inference by this document's author.

Research date: 2026-12-07.

---

## 1. Overview and terminology

A PS5 **debug package** (what the scene calls an FPKG / "fake package") is a *finalized image*
wrapped in the `\x7FFIH` container. It is **not** the same as an FFPKG (a bare UFS2 filesystem
image — see `ufs2-ffpkg-spec.md`). The console reports a finalized package as four consecutive
segments: **FIH / PFS / SC / SI** **[LPP]** (`docs/ps5-pkg-format.md` §1):

```
┌──────────────────────────────────────────────────────────────┐
│ FIH   header + finalization digest table   (0x00000–0x10000) │  little-endian
├──────────────────────────────────────────────────────────────┤
│ PFS   shared AES-XTS-encrypted outer PFS image               │
├──────────────────────────────────────────────────────────────┤
│ SC    embedded \x7FCNT metadata container                    │  big-endian header
├──────────────────────────────────────────────────────────────┤
│ SI    install-metadata archive (STORED ZIP)                  │
└──────────────────────────────────────────────────────────────┘
```

Endianness is mixed: the outer `\x7FCNT` header is **big-endian**; the finalized-image
(`\x7FFIH`) header fields are **little-endian**. **[LPP]** (ps5-pkg-format.md header note).

Three container magics are recognised at file offset 0 **[PPT]**
(`ProsperoPackageReader.cs`): `7F 46 49 48` (`\x7FFIH`), `7F 4C 49 48` (`\x7FLIH`),
`7F 43 4E 54` (`\x7FCNT`).

---

## 2. FIH — finalized image header (`\x7FFIH`, little-endian)

Header + digest-table region is always **0x10000** bytes; the PFS segment always begins at
0x10000. **[LPP]** (`ProsperoPkgEnums.cs` `FihHeaderRegionSize = 0x10000`;
ps5-pkg-format.md §5.1).

| Offset | Width | Field | Notes |
|-------|-------|-------|-------|
| 0x00 | 4 | Magic | `7F 46 49 48` (`\x7FFIH`) |
| 0x04 | 4 | Flags | |
| 0x05 | 1 | **Signed byte** | `0x00` = debug, `0x80` = retail/submitted |
| 0x06 | 2 | Format version (LE u16) | console mount path requires **3** |
| 0x10 | 8 | PFS image offset (LE u64) | always `0x10000` |
| 0x18 | 8 | PFS image size (LE u64) | |
| 0x20 | 8 | Outer-PFS superblock offset (LE u64) | for data-first images the superblock sits near the image end; `(field - 0x10000)/0x10000` = superblock block index |
| 0x50 | 8 | Inner data-region block count (LE u64) | metaBase; nonzero required for pkg types 0x14001/0x14004 |
| 0x58 | 8 | Embedded CNT (SC) offset (LE u64) | |
| 0x90 | 4 | Inner-image (pfs_image.dat) block count (LE u32) | |
| 0x94 | 4 | Outer-PFS metadata block count (LE u32) | |
| 0x98 | 4 | Mirrored metadata block count (LE u32) | |
| 0x9C | 4 | Content-version echo (LE u32) | high 32 bits of content version |
| 0xA0 | 8 | Block-aligned inner-image size (LE u64) | = block count at 0x90 × 0x10000 |
| 0xA8 | 8 | Uncompressed inner-image logical size (LE u64) | |
| 0xB0 | 32 | Nested-image content digest | SHA3-256 of the **uncompressed inner PFS image** |
| 0xF0 | 4 | Outer-PFS regular file count (LE u32) | |
| 0xF8 | 4 | Flat-path-table block count (LE u32) | |

**[LPP]** — all offsets from `ProsperoPkgEnums.cs` (`ProsperoPkgLayout` class, lines 36-134)
and `docs/ps5-pkg-format.md` §5.1. **[PPT]** corroborates magic/signed-byte/version/PFS
offset/size/CNT-offset (`ProsperoPackageReader.cs` `ReadFinalized`, reads header[0x05],
header[0x06..8], header[0x10..18], header[0x18..20], header[0x58..60]). **[ALB]** corroborates
(`fpkg.cpp` `read_package` FIH branch: `h[5]`, `get_u16(h+6)`, `get_u64(h+0x10)`, `get_u64(h+0x18)`,
`get_u64(h+0x58)`, `get_u64(h+0x50)`, `get_u64(h+0x20)`).

Digest-table slots in the FIH region (0x10000 bytes) **[LPP]** (`ProsperoFihBuilder.cs`,
ps5-pkg-format.md §5.3): game-digest mirrored at **0x30 / 0x70 / 0xD0** = SHA3-256 of the
plaintext outer superblock; **0xB0** = SHA3-256 of the uncompressed inner PFS image. Alembic
verifies the mirror: `h+0x30 == h+0x70 == h+0xD0` and `SHA3-256(outer superblock) == h+0x30`
(`fpkg.cpp` `check_digests`). **[ALB]**

**Debug vs retail** is *only* the signed byte at 0x05 (`0x00` debug / `0x80` retail). **[LPP]**
(ps5-pkg-format.md §5.2). A debug image's keys are derivable from public inputs; a retail
image's outer image key comes from the console entitlement path and is **not** public — readers
must refuse retail cleanly. **[LPP]** (`ProsperoPackageExtractor.cs`).

---

## 3. LIH — patch / layer-image header (`\x7FLIH`, little-endian)

Used for debug/nwonly **patch** packages. Region size 0x10000; wraps an FIH. **[PPT]**
(`ProsperoPackageReader.cs` `ReadPatch`, `ProsperoLihHeader` record) + **[LPP]**
(`ProsperoNpDrmContentInfo.cs` §container-offset switch).

| Offset | Width | Field |
|-------|-------|-------|
| 0x00 | 4 | Magic `7F 4C 49 48` |
| 0x06 | 2 | Format version (LE u16) — expected **1** |
| 0x10 | 4 | FIH offset (LE u32) — equals LIH region size 0x10000 |
| 0x14 | 4 | Unknown10High (LE u32) |
| 0x18 | 8 | Package size (LE u64) |
| 0x20 | 8 | LIH size (LE u64) = 0x10000 |
| 0x28 | 8 | FIH size (LE u64) |
| 0x30 | 8 | CNT/SC offset (LE u64) |
| 0x38 | 8 | CNT/SC size (LE u64) |
| 0x40 | 8 | SI offset (LE u64) |
| 0x48 | 8 | SI size (LE u64) |

PFS segment = `[fih_offset + fih_size, cnt_offset)`. **[PPT]** `ReadPatch` computes
`pfsOffset = fihOffset + fihSize; pfsSize = cntOffset - pfsOffset`. **[ALB]** `fpkg.cpp` LIH
branch reads the same fields (`get_u32(lih+0x10)`, `get_u64(lih+0x28/0x30/0x38/0x40/0x48)`).
Only debug patches (FIH signed byte 0x00) are observed/supported. **[PPT]**

---

## 4. CNT — metadata container (`\x7FCNT`, big-endian header)

Header region is **0x5A0** bytes. **[LPP]** (`ProsperoPkgEnums.cs` `HeaderSize = 0x5A0`;
`ProsperoCnt.cs` layout comment `0x0 - 0x5A0`). The CNT carries the entry table, content id,
and descriptor entries — metadata only; by itself it is **not** installable. **[LPP]**
(ps5-pkg-format.md §2).

### 4.1 CNT header field map (big-endian) **[PPT]** (verified byte-exact against a real Sony
debug package, per the source comment) + **[LPP]**:

| Offset | Width | Field | Example (debug pkg) |
|-------|-------|-------|------|
| 0x00 | 4 | Magic `7F 43 4E 54` | |
| 0x04 | 2 | Version | 2 |
| 0x06 | 2 | Flags | 1 (bit 31 `0x80000000` = finalized) |
| 0x0C | 4 | Constant `0x0C` (NOT entry count) | |
| 0x10 | 4 | **Entry count** | 13 |
| 0x14 | 2 | SC-entry count | 6 |
| 0x16 | 2 | Entry count 2 | 13 |
| 0x18 | 4 | **Entry-table offset** | 0x3560 |
| 0x1C | 4 | Main-ent data size | 0x18A0 |
| 0x20 | 8 | Body offset | 0x2000 |
| 0x28 | 8 | Body size | 0x4E0 |
| 0x40 | 0x24 | **Content ID** (36 ASCII chars, NUL-padded) | e.g. `UP0001-PPSA00001_00-...` |
| 0x70 | 4 | DRM type | |
| 0x74 | 4 | Content type | |
| 0x78 | 4 | Content flags | patch bits see below |

Note: the content-id field is **36 bytes (0x24)**, not 0x30 — ProsperoPkgTool's comment
explicitly corrects this ("the field is 36 bytes, not 0x30"). **[PPT]**
(`ProsperoPackageReader.cs` `ReadCntHeader` comment). LibProsperoPkg's `ProsperoPkgLayout`
names a `ContentIdSize = 0x30` constant but its reader slices `span[0x40, 0x30]` then NUL-trims
— treat 0x24 as the used length. **[LPP]** + **[INF]**

Additional CNT header fields (LibProsperoPkg `ProsperoCntHeader` struct) **[LPP]**:
`promote_size`, `version_date`, `version_hash` (~0x80-0x8C), `iro_tag`, `ekc_version`,
SC-entry hashes / digest-table hash / body digest, then at **0x400** `unk`, `pfs_image_count`,
`pfs_flags`, `pfs_image_offset`, `pfs_image_size`, `mount_image_offset`, `mount_image_size`,
`package_size`, `pfs_signed_size`, `pfs_cache_size`, `pfs_image_digest`, `pfs_signed_digest`,
split sizes; **0x4A0** outer-PFS AES-XTS crypt seed (16 B, mirrors superblock+0x370);
**0x4B0/0x4B8** CNT locator in the finalized image; **0x510** content-region descriptor pairs;
**0x520** descriptor digest table (two 32-byte SHA3-256). These are build/finalization details;
a *reader* mainly needs the entry table + content id. **[LPP]** (`ProsperoCnt.cs` comments).

Content-flags patch bits (header 0x78) **[LPP]** (`ProsperoNpDrmContentInfo.cs`):
`FlagFirstPatch 0x00100000`, `FlagSubsequentPatch 0x40000000`, `FlagDeltaPatch 0x41000000`,
`FlagCumulativePatch 0x60000000`; finalized flag is bit 31 of the 0x04 Flags field.

### 4.2 Entry table (NAPS / entry-meta records)

The entry table is an array of fixed-size **0x20-byte** records. **[LPP]**
(`ProsperoPkgLayout.EntryMetaSize = 0x20`; ps5-pkg-format.md §2.2). Each record:

| Offset (within record) | Width | Field |
|-------|-------|-------|
| 0x00 | 4 | **Id** (well-known entry id, big-endian) |
| 0x04 | 4 | Name-table offset (into entry-name table, entry id 0x0200) |
| 0x08 | 4 | Flags1 (bit 31 `0x80000000` = **encrypted entry**) |
| 0x0C | 4 | Flags2 |
| 0x10 | 4 | Data offset (into CNT body) |
| 0x14 | 4 | Data size |

**[LPP]** (`ProsperoPkgReader.cs` entry parsing: `ReadUInt32BigEndian` at 0x00/0x04/0x08/0x0C/
0x10/0x14). **[PPT]** corroborates (`ProsperoCntEntry` record: Id, NameOffset, Flags1, Flags2,
DataOffset, DataSize; `IsEncrypted => (Flags1 & 0x80000000) != 0`).

Encrypted entries are stored AES-128-CBC; the per-entry key/IV come from
`seed = H(table_row(32) || package_key[key_index](32))`, `key = seed[16:32]`, `iv = seed[0:16]`,
where `package_key = ComputeKeys(content_id, passcode, key_index)`. **[ALB]**
(`fpkg.cpp` `read_entry`). This matters mainly for retail/keyed packages; debug packages' entry
payloads are typically readable with the passcode-derived key ladder. **[INF]**

### 4.3 Well-known entry ids **[LPP]** (`ProsperoEntryId` enum + ps5-pkg-format.md §2.3)

| Id | Entry |
|----|-------|
| 0x0001 | Digests |
| 0x0010 | Entry keys |
| 0x0020 | Image key |
| 0x0080 | General digests |
| 0x0100 | Metas |
| 0x0200 | Entry names (name table) |
| 0x0400 / 0x0401 | license.dat / license.info |
| 0x0402 / 0x0403 / 0x0404 | nptitle.dat / npbind.dat / selfinfo.dat |
| 0x040A | imagedigs.dat (unnamed; N × 32 outer-block digest table) |
| 0x1001 | playgo-chunk.dat |
| 0x1200 / 0x1220 / 0x1240 | icon0.png / pic0.png / snd0.at9 |
| 0x1280 / 0x12A0 / 0x12C0 / 0x2060 | icon0.dds / pic0.dds / pic1.dds / pic2.dds |
| 0x2000 | **param.json** |
| 0x2010 / 0x2011 | playgo-hash-table.dat / playgo-ficm.dat |

A `nwonly` debug CNT carries 13 entries:
`0x0001 0x0010 0x0020 0x0080 0x0100 0x0200 0x040A 0x1001 0x1200 0x1280 0x2000 0x2010 0x2011`
(no license entries). **[LPP]** (ps5-pkg-format.md §2.3 note). **[PPT]** `ProsperoCntEntry.
DisplayName` lists the same id→name map.

---

## 5. The PFS image (inner content)

The application's files live in a **PFS** (Package File System) image. Two nested images
**[LPP]** (ps5-pkg-format.md §3):

- **Inner image** — holds the actual file tree (`uroot`: `sce_sys/`, `eboot.bin`, data…).
- **Outer image** — wraps the inner image (optionally compressed) plus metadata; it is the
  segment the FIH points to. The outer PFS holds a single nested file **`pfs_image.dat`**
  (the inner image) plus optional metadata. **[LPP]** (`ProsperoPackageExtractor.cs` header).

### 5.1 PFS superblock (version 2 for PS5) **[LPP]** (`ProsperoPfsStructs.cs` `ProsperoPfsHeader`)

Little-endian. Validation: `Version == 2` (`VersionPs5`) and `Magic == 20130315`.

| Offset | Field | Notes |
|-------|-------|-------|
| 0x00 | Version (s64) | **2** for PS5 |
| 0x08 | Magic (s64) | **20130315** (0x0133_4A0B) |
| 0x10 | Id | |
| 0x18 | Fmode/Clean/ReadOnly/Rsv | bytes |
| 0x1C | Mode (u16) | flags: `Signed 0x1`, `Is64Bit 0x2`, `Encrypted 0x4`, `UnknownFlagAlwaysSet 0x8` |
| 0x20 | BlockSize (u32) | typically **0x10000** |
| 0x28 | NBackup | |
| 0x30 | NBlock, DinodeCount, Ndblock, DinodeBlockCount | s64s |
| 0x370 | **Seed** (16 bytes) | per-image XTS seed; mirrored at CNT 0x4A0 |

Alembic confirms `kPfsMagic = 20130315`, `kSeedOffset = 0x370`, mode bits
`Is64BitInodes 0x2` / `Encrypted 0x4`. **[ALB]** (`fpkg.cpp` constants).

### 5.2 PFS inodes and dirents **[LPP]** (`ProsperoPfsStructs.cs`)

- Inode variants: `ProsperoDinodeD32` (0xA8), `ProsperoDinodeS32` (**0x2C8**),
  `ProsperoDinodeS64` (0x310). PS5 uses 64-bit inodes (`Is64Bit` mode flag). The S64 inode has
  12 direct + 5 indirect **block signatures** (`ProsperoBlockSig64` = 32-byte digest + u64
  block index, stride 36 per Alembic `kSigStride`), `Size` and `SizeCompressed`, times, etc.
  Alembic uses `kInodeSize = 0x2C8`, `kDirectOffset = 0x64`, `kIndirectOffset = 0x214` for the
  S32/S64 layout it reads. **[ALB]** (`fpkg.cpp` constants) + **[LPP]**.
- Dirents (`ProsperoPfsDirent`, max 280 B): `InodeNumber` (u32), `Type` (i32: File=2,
  Directory=3, Dot=4, DotDot=5), `NameLength` (i32), `EntSize` (i32), then ASCII name;
  `EntSize = roundup(NameLength + 17, 8)`. **[LPP]**.
- PFS protects data with a SHA-256 Merkle tree. **[LPP]** (ps5-pkg-format.md §3.2).

### 5.3 Compression: PFSC / Kraken **[LPP]**

The inner image may be stored compressed. Two mechanisms share the **`PFSC`** magic
(`50 46 53 43`) and are disambiguated by a format-version field at container offset **0x04**
(LE u16): **0 = zlib PFSC**, **2/3 = Kraken** (PFSv2/PFSv3). **[LPP]**
(`ProsperoPackageExtractor.cs` — reads `pfscVersion` at head+4; 2/3 → Kraken decompress via
`ProsperoCompressedPfsFile.Parse(...).Decompress()`).

- **PFSC** (LibProsperoPkg `ProsperoPfsc*`): block-compressed image, default logical block
  0x10000, zlib per block, raw fallback for incompressible blocks. **[LPP]** (`ProsperoPfsc.cs`).
- **Kraken** = Oodle's Kraken (newLZ) entropy coder. LibProsperoPkg ships a managed Kraken
  decoder (`PFS/Compression/Oodle/KrakenDecoder.cs`) carrying GPLv3 attribution (see NOTICE);
  it decodes chunk types 0 (raw) and 2/4 (Huffman); TANS/RLE/recursive reported unsupported.
  Chunk max 0x20000 (128 KiB), seed 8 bytes. **[LPP]**. Compression algorithm enum:
  `QuickZ=0, Zlib=1, Kraken=2`; PFS compression format versions 0-3, **PFSv3 = default PS5**
  (region hints + pre-compression shuffles + naps_pkg_layout metadata). **[LPP]**
  (`ProsperoPfsCompressionTypes.cs`).
- **"data-first" nwonly inner**: some packages store `pfs_image.dat` as a raw concatenation of
  per-file payloads (raw or headerless Kraken) with **no PFSC wrapper and no superblock at
  offset 0**; its block geometry lives in the sibling **`naps_pkg_layout.dat`**, decoded by
  `ProsperoPs5InnerImageReader.ReconstructMount`. **[LPP]** (`ProsperoPackageExtractor.cs`).
  The NAPS layout (`ProsperoNapsLayout.cs` **[PPT]**) records, per block, how the Kraken-
  compressed inner image is laid out: on-disk order = header(16) → outer-block digests(8 each)
  → shuffle patterns(8 each) → fidx per-file offsets(6 each) → u2c offsets(10 each) →
  CblockInfo(9 each). **[PPT]**.

### 5.4 Encryption model (AES-XTS) and key derivation — DEBUG packages

The PFS image is encrypted with **AES-XTS-128** over **0x1000 (4 KiB) sectors**; the XTS sector
number is the image-relative sector index (first encrypted sector = tweak 0). Block 0 (the
superblock) stays plaintext so the kernel can read it before keys are available. **[LPP]**
(ps5-pkg-format.md §3.3; `XtsBlockTransform.cs` — AES-128-ECB primitives, manual XTS, tweak =
sector number LE in the low 8 bytes).

**EKPFS (image key) derivation from content-id + passcode** **[LPP]**
(`Crypto.cs` `ComputeKeys`; `ProsperoPfsKeys.cs`):

```
EKPFS = H( H(index_be32) || H(content_id padded to 48 with NUL) || passcode )
```

where `H` = **SHA3-256** for PS5 (SHA-256 for PS4), `index = 1` (`EkpfsIndex`), content-id is
36 ASCII chars padded to 48, passcode is exactly **32 ASCII chars**. **[LPP]**
(`Crypto.ComputeKeys(ContentId, Passcode, Index, useSha3)`; `ProsperoPfsKeys.DeriveEkpfs`).

From the EKPFS and the 16-byte superblock **seed**, the per-image XTS keys are derived
(`Crypto.cs` `PfsGenCryptoKey`/`PfsGenEncKey`) **[LPP]**:

```
base   = newCrypt ? HMAC-SHA256(EKPFS, seed) : EKPFS        // newCrypt = (pfs_flags & 0x2000000000000000) != 0
encKey = HMAC-SHA256(base, index_le32 || seed)              // index = 1
tweakKey = encKey[0:16];  dataKey = encKey[16:32]
signKey = HMAC-SHA256(newCrypt ? HMAC(EKPFS,seed) : EKPFS, index_le32 || seed)   // index = 2
```

The reader must try **both** newCrypt schemes (PS5 finalized outer images use newCrypt=TRUE;
some older/plaintext-seed images use the classic path) and both SHA-256/SHA-3 EKPFS candidates.
**[LPP]** (`ProsperoPackageExtractor.OpenOuterWithCandidates` — tries `pfsFlagCandidates
{0x2000000000000000, 0}` × EKPFS candidates). Alembic implements the same
`compute_keys(content_id, passcode, index)` with SHA3-256. **[ALB]** (`fpkg.cpp`).

**Default debug passcode** = 32 zeros: `"00000000000000000000000000000000"`. **[PPT]**
(`PS5PKGTool.Core/Builders/SonyDebugPackageCredentials.cs`:
`public const string DefaultPasscode = "00000000000000000000000000000000";`). PS5PKGTool treats
a blank passcode as "the built-in all-zero default". **[PPT]** (`AppSettingsNormalizer.cs`).

**Debug vs retail key boundary** **[LPP]** (`ProsperoPackageExtractor.cs`): a debug image's
outer PFS EKPFS is derivable from content-id + passcode (public inputs). A finalized **retail**
image encrypts the whole outer PFS including block 0 with an image key delivered through the
console entitlement path; it is not derivable from public inputs and not brute-forceable —
`Inspect` flags `RequiresSuppliedKey = encrypted && isRetail` and `Extract` refuses cleanly.
**Retail is out of scope for this reader.**

---

## 6. SI segment (install-metadata archive)

The image ends with a trailing **STORED ZIP** (every member uncompressed) of install-time
metadata: `common/etc/naps_meta_18.dat`, `naps_meta_300/301/302/308.dat`, `pfsimage.xml`,
`common/etc/playgo-chunk.dat`, `config/<content-id>/playgo-chunk.crc`. The SI segment begins
with a ZIP local-file header (`50 4B 03 04`). **[LPP]** (ps5-pkg-format.md §5.4) + **[PPT]**
(`ReadFinalized`/`ReadPatch` check `PK\x03\x04` at the SI offset). A *file extractor* does not
need the SI segment; it is install telemetry. **[INF]**

---

## 7. Minimal read path (debug .pkg → game files)

Per `ProsperoPackageExtractor` **[LPP]**, the orchestration is:

```
finalized image ─(FIH header: pfs offset/size)→ outer PFS
outer PFS ─(EKPFS via passcode)→ decrypt + walk → pfs_image.dat
pfs_image.dat ─(PFSC/Kraken decode)→ inner PFS image
inner PFS image ─(PFS reader)→ the application files
```

Concrete smallest set of structures to parse:

1. **Detect magic** at offset 0: `7F 46 49 48` (FIH). Read signed byte at 0x05 — require
   `0x00` (debug); refuse `0x80` (retail, needs console key).
2. **FIH header**: read PFS offset (0x10), PFS size (0x18), embedded CNT offset (0x58), and
   the superblock-offset field (0x20) for data-first images. Region is 0x10000 bytes.
3. **Read content id** from the embedded CNT (offset 0x58 → CNT header 0x40, 36 bytes).
4. **Derive EKPFS** = SHA3-256( SHA3-256(index=1 BE) || SHA3-256(content_id→48) || passcode ).
5. **Open outer PFS** at the PFS offset: read its superblock (plaintext block 0), get seed
   (0x370) and BlockSize; derive tweak/data keys (try newCrypt true/false); AES-XTS-decrypt
   0x1000 sectors starting at sector `BlockSize/0x1000`. Walk the outer PFS tree to find
   `pfs_image.dat` (and optionally `naps_pkg_layout.dat`).
6. **Decode the inner image**: if the nested file is flagged compressed, check the PFSC version
   at container+0x04 — 0 = zlib PFSC, 2/3 = Kraken (use a Kraken decoder, e.g. ooz or
   LibProsperoPkg's); else it is raw. For data-first nwonly images, reconstruct the mount via
   `naps_pkg_layout.dat` instead.
7. **Walk the inner PFS** (superblock version 2 / magic 20130315; S64 inodes; dirents) and
   write every file under `uroot` (`sce_sys/`, `eboot.bin`, data…).

For a bare **FFPKG (UFS2)** image there is no FIH/PFS layer at all — see
`ufs2-ffpkg-spec.md`; the read path is just superblock → inode 2 → dirent walk.

---

## 8. Detection signatures

| Format | Signature (bytes at offset 0) | Notes |
|--------|------------------------------|-------|
| PS5 debug FPKG (finalized) | `7F 46 49 48` (`\x7FFIH`) | signed byte @0x05 = `00` |
| PS5 retail FPKG | `7F 46 49 48` | signed byte @0x05 = `80` (out of scope) |
| PS5 debug patch (LIH) | `7F 4C 49 48` (`\x7FLIH`) | version @0x06 (LE u16) = 1 |
| PS5 metadata container | `7F 43 4E 54` (`\x7FCNT`) | not installable alone |
| FFPKG (UFS2) | `19 01 54 01` at 0x1055C | see ufs2-ffpkg-spec.md |
| Inner PFS superblock | LE u64 `02 00 00 00 00 00 00 00` then LE u64 `0B 4A 33 01 00 00 00 00` (version 2, magic 20130315) | at inner-image offset 0 |
| PFSC container | `50 46 53 43` (`PFSC`) | version @+0x04: 0=zlib, 2/3=Kraken |
| SI segment | `50 4B 03 04` (`PK\x03\x04`) | ZIP local-file header |

---

## 9. Kraken / Oodle dependency

Kraken is Oodle's high-ratio LZ entropy coder (a "newLZ" family: literals/commands/offsets/
lengths entropy-coded with Huffman or TANS arrays, 128 KiB chunks). It is **not** in scope to
reverse-engineer here — it is a **dependency** for decoding compressed inner images. Public
open implementations:

- **ooz** by Powzix — GPL-3.0 open Kraken/Mermaid/Selkie/Leviathan/LZNA/Bitknit
  decompressor/compressor: https://github.com/Powzix/ooz (`kraken.cpp`, GPLv3 header
  "Copyright (C) 2016, Powzix"). Optionally drives the proprietary `oo2core_7_win64.dll`
  (from the free game Warframe) for compression; the open decoder needs no DLL.
- **LibProsperoPkg** ships its own managed Kraken decoder
  (`src/LibProsperoPkg/PFS/Compression/Oodle/KrakenDecoder.cs`) with GPLv3 attribution in
  NOTICE; it handles raw + Huffman chunk types. **[LPP]**

A C++ reader can either link/port ooz or implement the Kraken block decoder; either way treat
Kraken as an opaque "decode this PFSC/Kraken container to a plaintext PFS image" step. **[INF]**

---

## 10. Source URLs

- SvenGDK/LibProsperoPKG (GPLv3): https://github.com/SvenGDK/LibProsperoPKG
  - Format write-up: `docs/ps5-pkg-format.md`
  - `src/LibProsperoPkg/PKG/ProsperoPkgEnums.cs` (FIH/CNT layout constants, entry ids)
  - `src/LibProsperoPkg/PKG/ProsperoCnt.cs`, `ProsperoPkgReader.cs`, `ProsperoPackageExtractor.cs`
  - `src/LibProsperoPkg/PFS/ProsperoPfsStructs.cs`, `ProsperoPfsKeys.cs`, `ProsperoPfsReader.cs`
  - `src/LibProsperoPkg/Util/Crypto.cs`, `XtsBlockTransform.cs`
  - `src/LibProsperoPkg/PFS/Compression/` (PFSC + Oodle Kraken)
- pearlxcore/ProsperoPkgTool (MIT): https://github.com/pearlxcore/ProsperoPkgTool
  - `ProsperoPkgTool/Containers/ProsperoPackageReader.cs` (FIH/LIH/CNT parsing, clean-room)
  - `ProsperoPkgTool/Containers/ProsperoNapsLayout.cs` (NAPS streaming layout)
  - References an internal `FINDINGS.md` (not present in the public repo) — cited in code
    comments as the byte-exact verification source; treat its claims as asserted, not verifiable here.
- pearlxcore/PS5PKGTool: https://github.com/pearlxcore/PS5PKGTool
  - `PS5PKGTool.Core/Builders/SonyDebugPackageCredentials.cs` (default all-zero passcode)
- Alembic (GPL-3.0): https://github.com/fthdgn-gh/Alembic
  - `src/core/fpkg.cpp` (FIH/LIH/CNT + key derivation, ported from ProsperoPkgTool)
- maxton/LibOrbisPkg (PS4, LGPL-3.0, ancestor of this format family):
  https://github.com/maxton/LibOrbisPkg
- Powzix/ooz (GPL-3.0 Kraken decoder): https://github.com/Powzix/ooz

## 11. Confidence notes

- **Well-documented / certain (cross-confirmed by ≥2 independent implementations):** FIH magic
  + signed byte + version + PFS/CNT offsets; LIH magic + segment geometry; CNT magic +
  big-endian header field map + 0x20-byte entry records + encrypted-entry flag; EKPFS
  derivation (SHA3-256 ladder) and AES-XTS model; default all-zero debug passcode; PFS
  superblock version 2 / magic 20130315; PFSC/Kraken disambiguation by container version.
- **Moderately documented:** exact FIH digest-table slot semantics (0x30/0x70/0xB0/0xD0) and
  the full CNT header beyond the entry table (many fields are build/finalization concerns,
  partly reverse-engineered, some marked unknown in-source). The NAPS `naps_pkg_layout.dat`
  sub-layouts (CblockInfo bit-packing, u2c) are documented only at stride level publicly.
- **Poorly documented / uncertain:** ProsperoPkgTool's `FINDINGS.md` (the byte-exact
  verification oracle) is **not in the public repo**, so its §-references cannot be checked
  here. Retail-package key material is genuinely unavailable (out of scope by design).
  Hardware-install behaviour is untested by the tools themselves (ProsperoPkgTool README:
  "not been tested on a jailbroken PS5"). The data-first nwonly Kraken-inner CblockInfo
  sub-layout is explicitly "not yet fully supported" in LibProsperoPkg.
- **Scope boundary:** this spec covers **reading debug packages only**. Retail `.pkg` files
  require console-provisioned image keys and are excluded.