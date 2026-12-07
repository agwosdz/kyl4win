# UFS2 Filesystem in PS5 FFPKG Images — Reader Spec

Status: research summary for a clean-room C++ **reader** of UFS2 images as used by PS5
FFPKG (debug package / game-dump) images. Every claim below is tagged:

- **[FS]** — directly from FreeBSD/NetBSD UFS source headers (authoritative on-disk format).
- **[U2T]** — directly from SvenGDK/UFS2Tool source (verified working UFS2 implementation).
- **[ALB]** — directly from Alembic C++ source (independent read-only UFS2 reader used for FFPKG).
- **[INF]** — inference by this document's author (not directly sourced).

Research date: 2026-12-07.

---

## 1. What an FFPKG image is

An FFPKG (`.ffpkg`) is a bare UFS2 filesystem image carrying a game dump. In the scene it is
produced/consumed as the "UFS2" flavor of PS5 image containers (the alternatives being exFAT
images and PFS-based images). Sources that establish this:

- SvenGDK's UFS2Tool documents FFPKG as a UFS2 image: `UFS2Tool.exe newfs -D <folder> <PPSAxxxx.ffpkg>`
  ("Use this command to quickly create a UFS2 image compatible to be mounted on the PS5 with
  ShadowMount"). **[U2T]** — `UFS2Tool/README.md`, "PS5 Quick Start" section,
  https://github.com/SvenGDK/UFS2Tool
- Alembic's reader header comment: "Read-only UFS2 (FreeBSD FFS), the file system inside .ffpkg
  images." **[ALB]** — `Alembic/src/core/include/alembic/ufs2.hpp`,
  https://github.com/fthdgn-gh/Alembic
- Alembic's FFPKG builder mirrors PS5PKGTool: `BuildOptions` defaults `block_size = 32768`,
  `fragment_size = 4096`, `bytes_per_inode = 262144`, `min_free_percent = 0`, volume name =
  title ID, `fs_id[1]` mixed with process ID. **[ALB]** — `ufs2.hpp` (BuildOptions struct).
- [INF] "FFPKG" is best read as "FFS PKG" (FFS = the FFS/UFS2 filesystem); no authoritative
  expansion of the acronym was found in public sources. The name is used interchangeably with
  "UFS2 image" in tooling.

FFPKG is **not** the same thing as a `.pkg` FPKG (fake package, `\x7FFIH` container). FFPKG is
the filesystem-image container; FPKG is the Sony package container. See `ps5-pkg-spec.md`.

---

## 2. UFS2 provenance (NetBSD FFS lineage)

UFS2 is the 4.4BSD Fast File System (FFS) as carried by FreeBSD and NetBSD. NetBSD's `fs.h`
mirrors FreeBSD's and uses identical magic values **[FS]**:

- `#define FS_UFS1_MAGIC 0x011954` — UFS1 fast file system magic.
- `#define FS_UFS2_MAGIC 0x19540119` — UFS2 fast file system magic.
- `#define SBLOCK_UFS2 65536` — primary UFS2 superblock byte offset.
- Swapped variants exist (`FS_UFS1_MAGIC_SWAPPED 0x54190100`, `FS_UFS2_MAGIC_SWAPPED 0x19015419`).

Sources (raw, fetched 2026-12-07):

- FreeBSD `sys/ufs/ffs/fs.h`: https://raw.githubusercontent.com/freebsd/freebsd-src/main/sys/ufs/ffs/fs.h
  (`FS_UFS1_MAGIC`/`FS_UFS2_MAGIC` at lines ~457-458; `SBLOCK_UFS2`/`SBLOCKSIZE` at ~72-74)
- FreeBSD `sys/ufs/ufs/dinode.h`: https://raw.githubusercontent.com/freebsd/freebsd-src/main/sys/ufs/ufs/dinode.h
- FreeBSD `sys/ufs/ufs/dir.h`: https://raw.githubusercontent.com/freebsd/freebsd-src/main/sys/ufs/ufs/dir.h
- NetBSD `sys/ufs/ffs/fs.h` (via GitHub API, `NetBSD/src` main): same `SBLOCK_UFS2 65536`,
  `FS_UFS1_MAGIC 0x011954`, `FS_UFS2_MAGIC 0x19540119`.
  https://github.com/NetBSD/src/blob/main/sys/ufs/ffs/fs.h

Design literature (for background; the headers above are the normative on-disk reference):

- McKusick, Joy, Leffler, Fabry, "A Fast File System for UNIX", ACM TOCS 2(3), Aug 1984,
  pp. 181-197, DOI 10.1145/357423.357426. (Cylinder groups, superblock replication,
  single/double/triple indirect blocks, fragmenting.) **[Background — not fetched in this session]**
- FreeBSD `ffs(5)` manual page (man.freebsd.org) — the man.cgi search endpoint returned no
  result for `ffs(5)` during this session; cite it only as a pointer.
- The classic "FFS design" prose document was not retrievable at a stable public URL during
  this session (netbsd.gw.com DNS failure; netbsd.org/~riz/doc/ffs/ 404). The source headers
  are the reliable reference instead.

Endianness: UFS2 on-disk structures are little-endian on little-endian machines; PS5 (x86-64)
images are little-endian. A reader should read the magic as a 32-bit LE value
(`19 01 54 01` on disk reads back as `0x19540119`). **[FS]** + **[INF]**

---

## 3. Superblock

### 3.1 Location and size **[FS]**

- Primary superblock at byte offset **65536 (0x10000)** — `SBLOCK_UFS2`.
- Superblock record size **8192 bytes** — `SBLOCKSIZE` (the superblock occupies one 8 KiB
  region; the `struct fs` itself is 1376 bytes on amd64, `CTASSERT(sizeof(struct fs) == 1376)`).
- Backup superblocks exist at other sector offsets (printed by `newfs`/`growfs`); the reader
  may accept an alternate superblock sector offset (UFS2Tool supports `fsck_ffs -b`-style
  alternate locations, expressed as 512-byte sector numbers). **[U2T]** — `Ufs2Image.cs` ctor.
- Confirmed independently by Alembic: `kSuperblockOffset = 65536`, `kSuperblockSize = 8192`. **[ALB]**

### 3.2 Key fields of `struct fs` (all int32/uint32/uint64 little-endian) **[FS]**

Offsets verified against FreeBSD `struct fs` and the UFS2Tool writer/reader (which states
"All offsets verified against FreeBSD sys/ufs/ffs/fs.h using offsetof()"), and independently
against Alembic's reader.

| Offset | Field | Width | Meaning |
|-------|-------|-------|---------|
| 0x000 | `fs_firstfield` | s32 | historic; unused on disk reads |
| 0x008 | `fs_sblkno` | s32 | superblock offset within a cylinder group (frags) |
| 0x00C | `fs_cblkno` | s32 | cylinder-group block offset |
| 0x010 | `fs_iblkno` | s32 | **inode-block offset within a CG (in fragments)** |
| 0x014 | `fs_dblkno` | s32 | first data block after CG overhead |
| 0x018 | `fs_old_cgoffset` | s32 | legacy CG offset |
| 0x01C | `fs_old_cgmask` | s32 | legacy CG mask |
| 0x020 | `fs_old_time` | s32 | legacy time |
| 0x024 | `fs_old_size` | s32 | legacy size (frags) |
| 0x028 | `fs_old_dsize` | s32 | legacy data size |
| 0x02C | `fs_ncg` | u32 | **number of cylinder groups** |
| 0x030 | `fs_bsize` | s32 | **block size in bytes** (default 32768) |
| 0x034 | `fs_fsize` | s32 | **fragment size in bytes** (default 4096) |
| 0x038 | `fs_frag` | s32 | fragments per block (= bsize/fsize) |
| 0x03C | `fs_minfree` | s32 | min free % |
| 0x048 | `fs_bmask` | s32 | bsize-1 |
| 0x04C | `fs_fmask` | s32 | fsize-1 |
| 0x050 | `fs_bshift` | s32 | log2(bsize) |
| 0x054 | `fs_fshift` | s32 | log2(fsize) |
| 0x060 | `fs_fragshift` | s32 | bshift - fshift |
| 0x064 | `fs_fsbtodb` | s32 | log2(fsize / sectorsize) |
| 0x068 | `fs_sbsize` | s32 | actual superblock size (8192) |
| 0x074 | `fs_nindir` | s32 | pointers per indirect block (bsize/8 for UFS2) |
| 0x078 | `fs_inopb` | u32 | inodes per block (bsize/256 for UFS2) |
| 0x090 | `fs_id[0]` | s32 | filesystem ID word 0 |
| 0x094 | `fs_id[1]` | s32 | filesystem ID word 1 |
| 0x0B8 | `fs_ipg` | u32 | **inodes per cylinder group** |
| 0x0BC | `fs_fpg` | s32 | **fragments per cylinder group** |
| 0x0D4 | `fs_fsmnt` | 468 B | mount point (`MAXMNTLEN`) |
| 0x2A8 | `fs_volname` | 32 B | volume name (`MAXVOLLEN`) — PS5PKGTool puts the title ID here |
| 0x35C | `fs_maxbsize` | s32 | max block size permitted |
| 0x3E8 | `fs_sblockloc` | s64 | byte offset of standard superblock |
| 0x430 | `fs_time` | s64 | last write time |
| 0x438 | `fs_size` | s64 | **total fragments in filesystem** |
| 0x440 | `fs_dsize` | s64 | total data fragments |
| 0x448 | `fs_csaddr` | u64 | cylinder-group summary area address |
| 0x520 | `fs_flags` | s32 | filesystem flags (see below) |
| 0x528 | `fs_maxsymlinklen` | s32 | max embedded symlink length |
| 0x52C | `fs_old_inodefmt` | s32 | inode format (2 = FS_44INODEFMT) |
| 0x530 | `fs_maxfilesize` | u64 | max representable file size |
| 0x55C | `fs_magic` | s32 | **magic: 0x19540119 (UFS2) / 0x00011954 (UFS1)** |

The **verification the task asked about** — "a value around 0x19540119 at some offset" — is
confirmed: `fs_magic` at **superblock offset 0x55C** holds `0x19540119` for UFS2. Alembic's
detection reads exactly `kSuperblockOffset + 0x55C` and compares to `0x19540119`. **[ALB]**
(`ufs2.cpp` `looks_like_ufs2`). UFS2Tool reads `fs_magic` at 0x55C too. **[U2T]**
(`Ufs2Superblock.ReadFrom`, position 0x55C).

`fs_flags` values **[U2T]** (`Ufs2Constants.cs`): `FS_UNCLEAN 0x01`, `FS_DOSOFTDEP 0x02`,
`FS_NEEDSFSCK 0x04`, `FS_SUJ 0x08`, `FS_ACLS 0x10`, `FS_MULTILABEL 0x20`, `FS_GJOURNAL 0x40`,
`FS_FLAGS_UPDATED 0x80`, `FS_NFS4ACLS 0x100`, `FS_METACKHASH 0x200`, `FS_TRIM 0x400`.

Cylinder-group summary magic `CG_MAGIC = 0x090255` **[U2T]** (not needed for a read-only walker).

### 3.3 Typical FFPKG geometry **[ALB]** + **[U2T]**

- `fs_bsize` 32768, `fs_fsize` 4096, `fs_frag` 8, sector size 512 (recovered from
  `fs_fsbtodb`: `sectorsize = fsize >> fs_fsbtodb`… actually `fsize / (1 << fs_fsbtodb)`).
  UFS2Tool validates: block size 4096-65536 power of two, fragment 512..bsize power of two,
  `fs_frag == bsize/fsize`. **[ALB]** `ufs2.cpp` open_image validation block.
- Cylinder-group accounting: inode table of CG `c` starts at
  `cg * fs_fpg * fs_fsize + fs_iblkno * fs_fsize` (fragments→bytes). **[U2T]** `Ufs2Image.ReadInode`;
  **[FS]** macro `cgimin(fs,c) = cgstart(fs,c) + fs_iblkno`; for UFS2 `cgstart = c * fs_fpg`.

---

## 4. Inodes (`struct ufs2_dinode`, 256 bytes) **[FS]**

From FreeBSD `sys/ufs/ufs/dinode.h` (comments carry byte offsets):

| Offset | Field | Width | Meaning |
|-------|-------|-------|---------|
| 0x00 | `di_mode` | u16 | type+perm (`IFDIR 0x4000`, `IFREG 0x8000`, `IFLNK 0xA000`) |
| 0x02 | `di_nlink` | u16 | link count |
| 0x04 | `di_uid` | u32 | owner |
| 0x08 | `di_gid` | u32 | group |
| 0x0C | `di_blksize` | u32 | inode blocksize |
| 0x10 | `di_size` | u64 | **file size in bytes** |
| 0x18 | `di_blocks` | u64 | 512-byte blocks held |
| 0x20 | `di_atime` | s64 | access time |
| 0x28 | `di_mtime` | s64 | modify time |
| 0x30 | `di_ctime` | s64 | change time |
| 0x38 | `di_birthtime` | s64 | creation time |
| 0x40 | `di_mtimensec` | s32 | |
| 0x44 | `di_atimensec` | s32 | |
| 0x48 | `di_ctimensec` | s32 | |
| 0x4C | `di_birthnsec` | s32 | |
| 0x50 | `di_gen` | u32 | generation |
| 0x54 | `di_kernflags` | u32 | |
| 0x58 | `di_flags` | u32 | chflags |
| 0x5C | `di_extsize` | u32 | external-attribute size |
| 0x60 | `di_extb[2]` | 2×s64 | external attribute blocks (`UFS_NXADDR = 2`) |
| 0x70 | `di_db[12]` | 12×s64 | **12 direct block pointers (in fragments)** |
| 0xD0 | `di_ib[3]` | 3×s64 | **single/double/triple indirect pointers** |
| 0xE8 | `di_modrev` | u64 | NFSv4 modrev |
| 0xF0 | `di_freelink`/`di_dirdepth` | u32 | union |
| 0xF4 | `di_ckhash` | u32 | |
| 0xF8 | `di_spare[2]` | 2×u32 | reserved (total inode = 256 bytes) |

Constants **[FS]** `dinode.h`: `UFS_ROOTINO = 2` (root directory inode), `UFS_NXADDR = 2`,
`UFS_NDADDR = 12` (direct), `UFS_NIADDR = 3` (indirect levels). **[U2T]** mirrors all of these
(`Ufs2Constants.cs`: `RootInode = 2`, `NDirect = 12`, `NIndirect = 3`, `Ufs2InodeSize = 256`,
`Ufs1InodeSize = 128`).

Alembic's independent reader confirms the same offsets: `di_size` at 0x10, `di_mtime` at 0x28,
`direct[12]` at 0x70, `indirect[3]` at 0xD0, inode size 256, root inode 2. **[ALB]**
`ufs2.cpp` `Volume::read_inode`.

Note UFS1 (magic 0x00011954) uses 128-byte inodes with 32-bit block pointers. FFPKG images are
UFS2; Alembic rejects UFS1 explicitly. A reader can support UFS2 only. **[ALB]** + **[U2T]**

### 4.1 Inode addressing **[FS]** `fs.h` macros + **[U2T]**

- Inode number → cylinder group: `cg = ino / fs_ipg`; index in CG: `ino % fs_ipg`.
- Inode table start of CG: `cg * fs_fpg * fs_fsize + fs_iblkno * fs_fsize` (bytes).
- Inode byte offset: `inode_table_start + (ino % fs_ipg) * 256`.
- Total inodes: `fs_ncg * fs_ipg`.
- `fsbtodb(fs,b) = b << fs_fsbtodb`; `dbtofsb` the inverse. Block pointers are stored in
  **fragment** units (each pointer × `fs_fsize` = byte offset). **[FS]** + **[U2T]**

---

## 5. Block addressing: direct / indirect / double / triple **[FS]** + **[U2T]** + **[ALB]**

A file's logical block `L` (0-based, `bsize`-sized) resolves to a fragment number:

1. `L < 12`: `di_db[L]` (direct).
2. `12 <= L < 12 + P`: single indirect via `di_ib[0]`; index `L - 12`.
3. next `P*P`: double indirect via `di_ib[1]`.
4. next `P*P*P`: triple indirect via `di_ib[2]`.

where `P = fs_nindir = fs_bsize / 8` (UFS2 uses 64-bit pointers). An indirect/double/triple
block is itself a `bsize`-sized block of `P` 64-bit fragment pointers at byte offset
`fragment * fs_fsize`. A zero pointer is a hole (reads as zeros). **[ALB]** `UfsFile::resolve`
implements exactly this and treats pointer 0 as a hole.

This is classic FFS indirect addressing (McKusick et al. 1984), **not** extent-based: UFS2
inodes have no extent list; `di_extsize`/`di_extb` are for external attributes, not data
extents. **[FS]** + **[INF]** (the task mentioned "extents" — in FFS the contiguous-run
optimization is an allocator policy, not an on-disk extent tree; readers just follow the
pointer tree).

Directory data is addressed identically (a directory is a file whose `struct direct` entries
live in its data blocks).

---

## 6. Directory entries (`struct direct`) **[FS]** `dir.h`

Directories are sequences of fixed records in the directory's data blocks:

| Offset | Field | Width | Meaning |
|-------|-------|-------|---------|
| 0 | `d_ino` | u32 | inode number (0 = free slot) |
| 4 | `d_reclen` | u16 | total record length (padded) |
| 6 | `d_type` | u8 | file type (`DT_DIR 4`, `DT_REG 8`, `DT_LNK 10`, …) |
| 7 | `d_namlen` | u8 | name length |
| 8 | `d_name[]` | var | name, `UFS_MAXNAMLEN = 255` max |

Record length = `roundup(8 + namlen + 1, 4)` (4-byte alignment; FreeBSD `DIRSIZ` macro).
`DIRBLKSIZ = DEV_BSIZE` (512) — entries do not straddle that boundary, but a reader can simply
walk by `d_reclen` across the whole directory data. `d_type` values **[FS]** `dir.h`:
`DT_UNKNOWN 0, DT_FIFO 1, DT_CHR 2, DT_DIR 4, DT_BLK 6, DT_REG 8, DT_LNK 10, DT_SOCK 12,
DT_WHT 14`.

Alembic's walker reads `d_ino` (u32), `d_reclen` (u16), `d_namlen` (u8), skips `d_ino == 0`
and `.`/`..`, and recurses only into `DT_DIR`/`IFDIR` children; it skips symlinks and device
nodes. **[ALB]** `Ufs2Source::load_directory`.

---

## 7. Minimal read path (enumerate + extract)

Given an FFPKG (UFS2 image), the smallest set of structures to parse:

1. **Read superblock** at 0x10000 (8192 bytes). Validate `fs_magic == 0x19540119` at 0x55C.
   Read `fs_bsize` (0x30), `fs_fsize` (0x34), `fs_frag` (0x38), `fs_ncg` (0x2C), `fs_ipg`
   (0xB8), `fs_fpg` (0xBC), `fs_iblkno` (0x10), `fs_size` (0x438), `fs_volname` (0x2A8).
   Sanity-check geometry (block size power-of-two 4096..65536, `fs_frag == bsize/fsize`,
   `iblkno < fpg`, `fs_size * fsize <= image_size`). **[ALB]** validation + **[U2T]**.
2. **Read root inode** = inode 2 (`UFS_ROOTINO`). Compute its byte offset per §4.1; read 256
   bytes. Confirm `di_mode & 0xF000 == 0x4000` (directory).
3. **Walk directories recursively**: read the directory inode's data via the block-pointer
   resolver (§5), then parse `struct direct` records (§6). For each child with `d_ino != 0`
   and name not `.`/`..`, read its inode; recurse if `DT_DIR`/`IFDIR`, emit if `DT_REG`/`IFREG`.
4. **Extract a file**: read its inode; for each logical block, resolve the fragment pointer
   (direct/indirect/double/triple per §5), read `fragment * fs_fsize` for `fs_bsize` bytes,
   truncate the final block to `di_size`. Pointer 0 = hole (zeros).
5. (Optional) verify `fs_clean`/`fs_flags` for cleanliness; ignore ACLs, snapshots, soft-depend
   journals, external attributes — none are needed to read regular files and directories.

That is the entire read path: **superblock → inode 2 → recursive dirent walk → inode + block
resolver**. No journaling, no ACL, no summary-area parsing required. **[INF]** (synthesis of
[U2T]/[ALB] read paths, both of which do exactly this).

---

## 8. Detection signatures

| Format | Signature | Location |
|--------|-----------|----------|
| UFS2 (FFPKG) | `19 01 54 01` (LE u32 `0x19540119`) | file offset 0x10000 + 0x55C = **0x1055C** |
| UFS1 | `54 19 01 00` (LE u32 `0x00011954`) | same offset |
| UFS2 swapped | `19 01 54 19`? — use byte-swap compare if BE support wanted | 0x1055C |

Alembic's `looks_like_ufs2` reads 4 bytes at `65536 + 0x55C` and compares to `0x19540119`
(exactly the byte string `19 01 54 01` on a LE image). **[ALB]**. A reader can additionally
cross-check `fs_bsize`/`fs_fsize` sanity to avoid false positives. **[INF]**

---

## 9. Source URLs

- FreeBSD fs.h: https://github.com/freebsd/freebsd-src/blob/main/sys/ufs/ffs/fs.h
- FreeBSD dinode.h: https://github.com/freebsd/freebsd-src/blob/main/sys/ufs/ufs/dinode.h
- FreeBSD dir.h: https://github.com/freebsd/freebsd-src/blob/main/sys/ufs/ufs/dir.h
- NetBSD fs.h: https://github.com/NetBSD/src/blob/main/sys/ufs/ffs/fs.h
- SvenGDK/UFS2Tool: https://github.com/SvenGDK/UFS2Tool
  (Ufs2Superblock.cs, Ufs2Inode.cs, Ufs2DirectoryEntry.cs, Ufs2Constants.cs, Ufs2Image.cs)
- Alembic (C++, GPL-3.0): https://github.com/fthdgn-gh/Alembic
  (src/core/ufs2.cpp, src/core/include/alembic/ufs2.hpp)
- pearlxcore/PS5PKGTool (uses UFS2Tool for FFPKG): https://github.com/pearlxcore/PS5PKGTool
- McKusick et al., "A Fast File System for UNIX", ACM TOCS 2(3):181-197, 1984.
  DOI https://doi.org/10.1145/357423.357426

## 10. Confidence notes

- **Well-documented / certain:** superblock offset (0x10000), magic values (0x19540119 /
  0x00011954), `struct fs` field offsets, `ufs2_dinode` 256-byte layout, `struct direct`
  layout, 12-direct + 3-indirect addressing, root inode 2. All corroborated by three
  independent implementations (FreeBSD headers, UFS2Tool, Alembic).
- **PS5-specific:** FFPKG = UFS2 image is scene-established (UFS2Tool README, Alembic,
  PS5PKGTool) but there is **no Sony-published spec**; the filesystem is stock FreeBSD/NetBSD
  UFS2 with no PS5-proprietary superblock extensions found. Volume name = title ID and
  `fs_id[1]` = PID are PS5PKGTool conventions, not format requirements. **[INF]**
- **Uncertain:** exact FFPKG creation parameters vary by tool (block/fragment size, inode
  density); a reader must not hard-code geometry — read it from the superblock. The acronym
  "FFPKG" expansion is not authoritatively documented.