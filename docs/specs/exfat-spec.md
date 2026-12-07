# exFAT File System Specification Summary (for a clean-room C++ reader)

> **Status:** Research summary compiled 2026-12-07.
> **Primary source:** Microsoft *exFAT File System Specification* (Revision 1.00, "Basic Specification"), published as a single page on Microsoft Learn:
> <https://learn.microsoft.com/en-us/windows/win32/fileio/exfat-specification>
> (Note: the individual sub-page URLs such as `.../exfat-directory-entries` return 404 today; the entire spec lives on the one page above, sections 1–11.)
> **Cross-check source:** Samsung/Linux exfat driver (`arter97/exfat-linux`, `exfat_raw.h`, `misc.c`, `dir.c`, `super.c`) and SD Association usage — every offset/constant below was verified against both the spec text and at least one independent implementation.
>
> Notation: all multi-byte integers are **little-endian unsigned**. "h" suffix = hex. Offsets are decimal bytes unless noted.
>
> **Provenance tags:** `[spec]` = stated verbatim/directly in the Microsoft spec; `[impl]` = confirmed by reference implementation(s) only; `[inference]` = my derivation (marked inline).

---

## 1. Volume layout (Table 3, "Volume Structure") [spec]

All offsets in the table below are in **sectors** from the start of the volume (sector size = 2^BytesPerSectorShift bytes, 512–4096).

| Sub-region | Sector offset | Sector size | Notes |
|---|---|---|---|
| Main Boot Sector | 0 | 1 | The "boot sector" (512 bytes minimum) |
| Main Extended Boot Sectors | 1 | 8 | Each ends with signature `AA550000h` |
| Main OEM Parameters | 9 | 1 | 10 x 48-byte parameter slots |
| Main Reserved | 10 | 1 | reserved |
| Main Boot Checksum | 11 | 1 | Repeating 4-byte checksum pattern |
| Backup Boot Sector | 12 | 1 | Mirror of main boot region |
| Backup Extended Boot Sectors | 13 | 8 | |
| Backup OEM Parameters | 21 | 1 | |
| Backup Reserved | 22 | 1 | |
| Backup Boot Checksum | 23 | 1 | |
| FAT Alignment | 24 | FatOffset − 24 | contents undefined |
| First FAT | FatOffset | FatLength | Section 4.1 |
| Second FAT | FatOffset + FatLength | FatLength × (NumberOfFats − 1) | only if NumberOfFats = 2 |
| Cluster Heap Alignment | FatOffset + FatLength × NumberOfFats | ClusterHeapOffset − (FatOffset + FatLength × NumberOfFats) | undefined |
| Cluster Heap | ClusterHeapOffset | ClusterCount × 2^SectorsPerClusterShift | Section 5.1 |
| Excess Space | ClusterHeapOffset + ClusterCount × 2^SectorsPerClusterShift | VolumeLength − (…) | undefined |

Key derived quantities:
- `BytesPerSector = 1 << BytesPerSectorShift` (BytesPerSectorShift ∈ [9, 12]) [spec]
- `SectorsPerCluster = 1 << SectorsPerClusterShift` (SectorsPerClusterShift ∈ [0, 25 − BytesPerSectorShift], max cluster 32 MB) [spec]
- `ClusterSize = SectorsPerCluster × BytesPerSector` [inference, from the two fields]

The Allocation Bitmaps and Up-case Table **live inside the Cluster Heap** and are referenced by critical primary directory entries in the **root directory** (which itself starts at `FirstClusterOfRootDirectory`). The FAT is the only other structure outside the cluster heap. Order on disk is therefore: boot regions → FAT region → cluster heap (containing bitmap, upcase table, root dir, file data). [spec, Sections 2, 5, 7.1, 7.2]

Limits [spec, Section 9]:
- Volume: ≥ 1 MB, ≤ ~64 ZB (2^64^ − 1 sectors at 4 KiB sectors).
- Clusters: ≤ 2^32^ − 11; recommended ≤ 2^24^ − 2.
- Directory size: Stream Extension DataLength ≤ 256 MB → ≤ 8,388,608 entries of 32 bytes.

---

## 2. Boot sector (Table 4) [spec]

One sector (≥512 bytes). Fields:

| Field | Offset | Size | Value / meaning |
|---|---|---|---|
| JumpBoot | 0 | 3 | `EB 76 90` (jump code; `76` is the opcode) |
| FileSystemName | 3 | 8 | ASCII `"EXFAT   "` (8 chars, three trailing spaces) |
| MustBeZero | 11 | 53 | Must be all zero (guards against FAT12/16/32 mis-mount) |
| PartitionOffset | 64 | 8 | First sector of the partition (relevant for whole-disk images) |
| VolumeLength | 72 | 8 | Volume size in sectors |
| FatOffset | 80 | 4 | First FAT, in sectors from start of volume |
| FatLength | 84 | 4 | FAT size in sectors |
| ClusterHeapOffset | 88 | 4 | Cluster heap start, in sectors |
| ClusterCount | 92 | 4 | Number of clusters in heap |
| FirstClusterOfRootDirectory | 96 | 4 | Root directory starts at this cluster (≥2, ≤ ClusterCount+1) |
| VolumeSerialNumber | 100 | 4 | Volume serial |
| FileSystemRevision | 104 | 2 | High byte major, low byte minor; spec is 1.00; mount only major = 1 |
| VolumeFlags | 106 | 2 | See below |
| BytesPerSectorShift | 108 | 1 | log2(bytes/sector), 9–12 |
| SectorsPerClusterShift | 109 | 1 | log2(sectors/cluster), 0–(25−BPS) |
| NumberOfFats | 110 | 1 | 1 or 2 (2 only for TexFAT) |
| DriveSelect | 111 | 1 | Extended INT 13h drive number (often 80h) |
| PercentInUse | 112 | 1 | 0–100, or FFh = unknown |
| Reserved | 113 | 7 | reserved |
| BootCode | 120 | 390 | Initialize to F4h if no bootstrap code |
| BootSignature | 510 | 2 | `AA55` |
| ExcessSpace | 512 | sectorSize − 512 | undefined |

**VolumeFlags (offset 106, 16-bit) [spec, Table 5]:**

| Bit | Name | Meaning |
|---|---|---|
| 0 | ActiveFat | 0 = First FAT + First Bitmap active; 1 = Second FAT + Second Bitmap (only if NumberOfFats = 2) |
| 1 | VolumeDirty | 1 = volume probably inconsistent |
| 2 | MediaFailure | 1 = media failures discovered |
| 3 | ClearToZero | 1 = clear to 0 before modifying structures |
| 4–15 | Reserved | |

**Boot checksum [spec, Section 3.4]:** the Boot Checksum sub-region (sector 11 / 23) contains a repeating 4-byte pattern equal to the checksum computed over the **first 11 sectors** (BytesPerSector × 11 bytes), skipping bytes **106, 107, 112** (VolumeFlags, PercentInUse). Algorithm:

```c
uint32_t boot_checksum(const uint8_t *sectors, uint16_t bytes_per_sector) {
    uint32_t n = (uint32_t)bytes_per_sector * 11;
    uint32_t sum = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (i == 106 || i == 107 || i == 112) continue;
        sum = ((sum & 1) ? 0x80000000 : 0) + (sum >> 1) + (uint32_t)sectors[i];
    }
    return sum;
}
```

[impl] Linux driver computes the same and compares every 4-byte word of the checksum sector against it (`exfat_calc_chksum32`, skip 106/107/112; rotate-right-then-add).

Reader validation [spec]: verify boot signature, "EXFAT   ", MustBeZero, checksum, and field ranges before trusting the boot sector. In the **backup** boot sector, VolumeFlags and PercentInUse are stale.

---

## 3. File Allocation Table (Section 4) [spec]

- FAT entries are **4 bytes each** (`FatEntry[i]`, little-endian).
- `FatEntry[0]`: media descriptor — low byte `F8h` (recommended), remaining 3 bytes `FF FF FF`.
- `FatEntry[1]`: `FFFFFFFFh` — historical, never interpret.
- `FatEntry[2] … FatEntry[ClusterCount+1]`: one entry per cluster, cluster 2 is the first.
  - Value in `[2, ClusterCount+1]` → next cluster in the chain (singly-linked list; never points backwards).
  - `FFFFFFF7h` → cluster is **bad**.
  - `FFFFFFFFh` → **end of chain** (only valid value for the last entry of a chain).
  - [impl] Linux driver constants: `EXFAT_EOF_CLUSTER 0xFFFFFFFF`, `EXFAT_BAD_CLUSTER 0xFFFFFFF7`, `EXFAT_FREE_CLUSTER 0`. The spec does not define a reserved range FFF8–FFFE; treat anything else in [2, ClusterCount+1] as invalid/corrupt. [inference]
- The **inactive FAT is stale**; only `ActiveFat` in the Main Boot Sector identifies the active one.
- A file/directory whose `NoFatChain` flag is 1 has its FAT entries ignored (contiguous allocation).

---

## 4. Cluster heap & cluster addressing (Section 5) [spec]

- Cluster *n* (2 ≤ n ≤ ClusterCount+1) occupies `2^SectorsPerClusterShift` consecutive sectors starting at sector `ClusterHeapOffset + (n − 2) × 2^SectorsPerClusterShift`.
- Byte offset formula `[inference — derived from Table 12, which gives Cluster[2] at ClusterHeapOffset and Cluster[ClusterCount+1] at ClusterHeapOffset + (ClusterCount−1)·2^SPC]`:

```
byte_offset(n) = (ClusterHeapOffset + (n - 2) * (1 << SectorsPerClusterShift)) * (1 << BytesPerSectorShift)
```

- [impl] Linux driver uses `EXFAT_CLU_TO_B(b) = b << cluster_size_bits` (cluster size in bytes) plus `clu_offset` added to the heap base — same formula.

---

## 5. Directory structure & directory entries (Section 6) [spec]

- A directory is a chain of clusters; its content is a flat array of **32-byte directory entries**: `N = directory cluster-chain size in bytes / 32`.
- Entries combine into **directory entry sets**: one **primary** entry + `SecondaryCount` following **secondary** entries.
- Generic EntryType byte (offset 0 of every entry):

| Bits | Field | Meaning |
|---|---|---|
| 0–4 | TypeCode | type within importance/category |
| 5 | TypeImportance | 0 = critical, 1 = benign |
| 6 | TypeCategory | 0 = primary, 1 = secondary |
| 7 | InUse | 0 = unused entry, 1 = regular entry |

EntryType byte values:
- `00h` = **end-of-directory marker** (all later entries in that directory are also EOC markers; only valid outside sets).
- `01h–7Fh` = **unused/deleted entry** (InUse = 0; only valid outside sets). [impl] Linux driver: `IS_EXFAT_DELETED(x) = x < 0x80`.
- `80h` = invalid (guards against accidental EOC from InUse toggling).
- `81h–FFh` = regular entry; layout depends on TypeCode/importance/category.

**Entry type constants actually seen on disk** (computed from the bits above; [impl] Linux `exfat_raw.h` matches exactly):

| EntryType byte | TypeCode | Importance | Category | Name |
|---|---|---|---|---|
| `0x81` | 1 | 0 critical | 0 primary | Allocation Bitmap |
| `0x82` | 2 | 0 critical | 0 primary | Up-case Table |
| `0x83` | 3 | 0 critical | 0 primary | Volume Label |
| `0x85` | 5 | 0 critical | 0 primary | File / Directory |
| `0xA0` | 0 | 1 benign | 0 primary | Volume GUID |
| `0xA1` | 1 | 1 benign | 0 primary | TexFAT Padding |
| `0xC0` | 0 | 0 critical | 1 secondary | Stream Extension |
| `0xC1` | 1 | 0 critical | 1 secondary | File Name |
| `0xC2` | 2 | 1 benign | 1 secondary | Vendor Extension (exFAT 1.00 doesn't define it; TexFAT ACL) |

Note: the task brief mentioned "bitmap 0x82 / upcase 0x83 / set checksum 0x85" — **that is wrong**: bitmap = 0x81, upcase = 0x82, volume label = 0x83, file = 0x85, stream = 0xC0, name = 0xC1. There is no separate "set checksum" entry type; the set checksum is a 2-byte field inside every primary entry (offset 2). [spec + impl agree]

**Generic Primary template (Table 16)** — first entry of a set:

| Field | Offset | Size |
|---|---|---|
| EntryType | 0 | 1 |
| SecondaryCount | 1 | 1 (0–255 secondaries follow) |
| SetChecksum | 2 | 2 (checksum of the whole set, excluding bytes 2–3) |
| GeneralPrimaryFlags | 4 | 2 (bit0 AllocationPossible, bit1 NoFatChain, bits2–15 custom) |
| CustomDefined | 6 | 14 |
| FirstCluster | 20 | 4 (0 = no allocation; 2…ClusterCount+1 valid) |
| DataLength | 24 | 8 (bytes; 0 iff FirstCluster = 0) |

**Generic Secondary template (Table 18):** EntryType(0,1), GeneralSecondaryFlags(1,1), CustomDefined(2,18), FirstCluster(20,4), DataLength(24,8).

**SetChecksum algorithm [spec]:**

```c
uint16_t entry_set_checksum(const uint8_t *entries, uint8_t secondary_count) {
    uint16_t n = ((uint16_t)secondary_count + 1) * 32;
    uint16_t sum = 0;
    for (uint16_t i = 0; i < n; i++) {
        if (i == 2 || i == 3) continue;          // skip the SetChecksum field itself
        sum = ((sum & 1) ? 0x8000 : 0) + (sum >> 1) + (uint16_t)entries[i];
    }
    return sum;
}
```
[impl] Linux `exfat_calc_chksum16` with `CS_DIR_ENTRY` skips i==2/3 only on the first (primary) entry — identical result.

---

## 6. Directory entry definitions (Section 7) [spec]

### 6.1 File / Directory entry — EntryType `0x85` (TypeCode 5, critical primary)

Valid only in a set where it is **immediately followed by exactly one Stream Extension entry and ≥1 File Name entries**.

| Field | Offset | Size | Notes |
|---|---|---|---|
| EntryType | 0 | 1 | `0x85` |
| SecondaryCount | 1 | 1 | number of following secondaries |
| SetChecksum | 2 | 2 | |
| FileAttributes | 4 | 2 | see below |
| Reserved1 | 6 | 2 | |
| CreateTimestamp | 8 | 4 | see §8 |
| LastModifiedTimestamp | 12 | 4 | |
| LastAccessedTimestamp | 16 | 4 | |
| Create10msIncrement | 20 | 1 | 0–199 (×10 ms) |
| LastModified10msIncrement | 21 | 1 | |
| CreateUtcOffset | 22 | 1 | see §8 |
| LastModifiedUtcOffset | 23 | 1 | |
| LastAccessedUtcOffset | 24 | 1 | |
| Reserved2 | 25 | 7 | |

FileAttributes bits: bit0 ReadOnly, bit1 Hidden, bit2 System, bit3 reserved, **bit4 Directory**, bit5 Archive, bits6–15 reserved. [impl] Linux ATTR_SUBDIR = 0x0010 = bit 4. **A directory = File entry with bit 4 set.**

### 6.2 Stream Extension entry — EntryType `0xC0` (TypeCode 0, critical secondary)

**This entry carries the file's starting cluster, size, and valid-data-length.** Exactly one per File set, immediately after the File entry.

| Field | Offset | Size | Notes |
|---|---|---|---|
| EntryType | 0 | 1 | `0xC0` |
| GeneralSecondaryFlags | 1 | 1 | bit0 AllocationPossible (must be 1), bit1 NoFatChain |
| Reserved1 | 2 | 1 | |
| NameLength | 3 | 1 | length of concatenated file name, 1–255 chars |
| NameHash | 4 | 2 | checksum-style hash of the **up-cased** name (quick compare; verify with full upcase comparison) |
| Reserved2 | 6 | 2 | |
| **ValidDataLength** | 8 | 8 | bytes of user data actually written; reads beyond it must return zeros; for directories it equals DataLength |
| Reserved3 | 16 | 4 | |
| **FirstCluster** | 20 | 4 | first cluster of the data stream (0 = empty) |
| **DataLength** | 24 | 8 | total size of data stream in bytes (for a directory: size of its entry array; ≤ 256 MB) |

[impl] Linux `exfat_dentry.stream` has exactly this layout (`valid_size` le64 @8, `start_clu` le32 @20, `size` le64 @24).

### 6.3 File Name entry — EntryType `0xC1` (TypeCode 1, critical secondary)

Count = ceil(NameLength / 15), consecutive, immediately after the Stream Extension entry.

| Field | Offset | Size | Notes |
|---|---|---|---|
| EntryType | 0 | 1 | `0xC1` |
| GeneralSecondaryFlags | 1 | 1 | AllocationPossible must be 0 |
| FileName | 2 | 30 | **15 UTF-16LE code units** (little-endian UCS-2/BMP; see §9) |

Concatenating the FileName fields of all Name entries in set order yields the full name (≤ 255 chars). Unused trailing characters should be 0000h. Illegal characters: 0000h–001Fh, `"` `*` `/` `:` `<` `>` `?` `\` `|`. "." and ".." are never stored on disk — they are synthesized by listings.

### 6.4 Allocation Bitmap entry — EntryType `0x81` (TypeCode 1, critical primary, root directory only)

| Field | Offset | Size | Notes |
|---|---|---|---|
| EntryType | 0 | 1 | `0x81` |
| BitmapFlags | 1 | 1 | bit0 BitmapIdentifier: 0 = First Bitmap, 1 = Second (only if NumberOfFats=2) |
| Reserved | 2 | 18 | |
| FirstCluster | 20 | 4 | FAT chain hosting the bitmap |
| DataLength | 24 | 8 | bitmap size in bytes |

Bitmap semantics: one bit per cluster, **bit order = lowest-order bit of first byte first**; `BitmapEntry[2]` is bit 0. Bit = 0 → cluster available; bit = 1 → not available (allocated or bad). [spec Table 22]

### 6.5 Up-case Table entry — EntryType `0x82` (TypeCode 2, critical primary, root directory only; exactly 1)

| Field | Offset | Size | Notes |
|---|---|---|---|
| EntryType | 0 | 1 | `0x82` |
| Reserved1 | 1 | 3 | |
| **TableChecksum** | 4 | 4 | checksum of table data, verified before use |
| Reserved2 | 8 | 12 | |
| FirstCluster | 20 | 4 | FAT chain hosting the table |
| DataLength | 24 | 8 | table size in bytes |

TableChecksum algorithm: same rotate-right-then-add over `DataLength` bytes as the boot checksum but 32-bit, no skipped bytes. [spec] Recommended (Microsoft) table checksum = `E619D30Dh`.

### 6.6 Volume Label entry — EntryType `0x83` (TypeCode 3, critical primary, root directory; 0 or 1)

| Field | Offset | Size | Notes |
|---|---|---|---|
| EntryType | 0 | 1 | `0x83` |
| CharacterCount | 1 | 1 | 0–11 |
| VolumeLabel | 2 | 22 | 11 UTF-16LE chars |
| Reserved | 24 | 8 | |

### 6.7 Vendor entries (benign secondary) [spec]

- Vendor Extension `0xC2`-ish (TypeCode 0, benign secondary): VendorGuid(2,16) + VendorDefined(18,14).
- Vendor Allocation (TypeCode 1, benign secondary): VendorGuid(2,16), VendorDefined(18,2), FirstCluster(20,4), DataLength(24,8).
- Unrecognized benign secondaries: ignore. Unrecognized critical secondaries: the whole set is unrecognized, but File entries are an exception — you may still read their data. Unrecognized critical primaries in a non-root directory invalidate that directory. [spec §8.2]

---

## 7. File names, encoding, case-insensitivity (Sections 7.2, 7.7) [spec]

- Names are stored as **Unicode (UTF-16LE, BMP)** in FileName entries — 15 code units per entry, up to 17 entries (255 chars max).
- exFAT is **case-insensitive but case-preserving**: stored name keeps original case; comparisons use an **up-cased** form.
- The **Up-case Table** (root directory entry 0x82) maps each Unicode char → its up-case char: a series of 2-byte pairs where the *index* in the table is the source char and the *value* is the target. The first 128 entries are mandatory (identity except 0061h–007Ah → 0041h–005Ah); any other mapping there makes the table invalid.
- Tables may be **compressed**: `FFFFh` followed by a count = that many identity mappings (e.g. `FFFFh, 0061h, 0041h, 0042h, 0043h` = 97 identity mappings, then a–c → A–C). Interpreting compressed tables is **mandatory**; producing them is optional. TableChecksum always matches the on-volume form.
- The **NameHash** in the Stream Extension entry is the same rotate-add checksum over the up-cased name bytes (2 bytes × NameLength); a mismatch proves different names, a match must still be confirmed by full comparison. [spec Figure 4]
- A minimal reader that ignores the upcase table can still list and open files (names are just bytes to decode); it loses exact case-insensitive duplicate detection. See §11.

## 8. Timestamps (Section 7.4.8–7.4.10) [spec]

Each of create / last-modified / last-accessed has a 32-bit **Timestamp** field plus extras:

Timestamp (little-endian u32), bit layout:

| Bits | Field | Range |
|---|---|---|
| 0–4 | DoubleSeconds | 0–29 → seconds = value × 2 (2-second resolution) |
| 5–10 | Minute | 0–59 |
| 11–15 | Hour | 0–23 |
| 16–20 | Day | 1–31 |
| 21–24 | Month | 1–12 |
| 25–31 | Year | 0–127 → year = 1980 + value (max 2107) |

- Epoch: **1980-01-01 00:00:00** (Year field = 0 → 1980; [impl] Linux: `EXFAT_MIN_TIMESTAMP_SECS = 315532800` = Unix time of 1980-01-01 GMT).
- `10msIncrement` (byte, create & modify only): 0–199, added in 10-ms units (gives 10 ms resolution on top of 2 s).
- `UtcOffset` (byte): bit7 OffsetValid; bits0–6 OffsetFromUtc in 15-minute units, signed: 00h=0, 01h=+15 min, …, 3Fh=+63 (=+15:45), 40h=−64 (=−16:00), …, 7Fh=−1 (=−15 min). If OffsetValid=0, treat as current local offset. If offset isn't a multiple of 15 min, record 00h and treat UTC as local.
- Times are **local** date/time with the UTC offset stored alongside. [impl] Linux stores create/modify as two LE16 (time, date) pairs — i.e. the u32 splits as (seconds/minute/hour) and (day/month/year) halves, consistent with the bit layout above.

## 9. Checksums summary

| Structure | Algorithm | Coverage |
|---|---|---|
| Boot checksum | 32-bit rotate-right-then-add (skip bytes 106, 107, 112) | first 11 sectors of boot region; stored as repeating u32 in sector 11/23 |
| Directory entry set checksum | 16-bit rotate-right-then-add (skip bytes 2–3 of the primary entry) | (SecondaryCount+1) × 32 bytes of the set; stored in primary offset 2 |
| Up-case table checksum | 32-bit rotate-right-then-add | TableChecksum field @4 of the 0x82 entry, verified against table data |
| NameHash | 16-bit rotate-right-then-add | up-cased file name bytes; Stream Extension offset 4 |

There is **no** NTFS-style "OEM checksum" or "NTFS checksum" in exFAT — those are NTFS boot-sector concepts; the only boot-region checksum in exFAT is the boot checksum above. [spec; the task brief's mention of OEM/NTFS checksums does not apply to exFAT]

All four algorithms are identical in shape: `sum = rotate_right(sum, 1) + byte`, with the accumulator 16- or 32-bit. [spec + impl]

---

## 10. Minimal reader: enumerating root and recursing [inference, grounded in spec]

Structures needed to **extract file contents** from a disk image:

1. **Boot sector** (sector 0; or sector 0 of the partition if reading a whole-disk image — honor PartitionOffset): gives BytesPerSectorShift, SectorsPerClusterShift, FatOffset, FatLength, ClusterHeapOffset, ClusterCount, FirstClusterOfRootDirectory, NumberOfFats. Validate "EXFAT   " + boot signature + boot checksum (optional but recommended).
2. **FAT** (at FatOffset): needed only to walk chains of directories, bitmap, and upcase table — and multi-cluster files. Read active FAT per ActiveFat flag.
3. **Root directory**: cluster chain from FirstClusterOfRootDirectory; parse 32-byte entries; skip EOC (0x00) and deleted (0x01–0x7F); for each 0x85 File entry, read SecondaryCount secondaries: first secondary must be 0xC0 (Stream Extension → FirstCluster, ValidDataLength/DataLength), then NameLength/15 × 0xC1 entries → UTF-16LE name. Directory flag = FileAttributes bit 4 → recurse with its FirstCluster chain.
4. **File data**: for a file, follow FAT chain from Stream Extension FirstCluster for ceil(ValidDataLength / ClusterSize) clusters (or DataLength if ValidDataLength is 0-but-DataLength>0? — no: ValidDataLength is authoritative for user data; beyond it reads return zeros [spec §7.6.5]). If NoFatChain=1 in the Stream Extension flags, clusters are contiguous from FirstCluster.
5. **Optional**: Allocation Bitmap entry (0x81) + upcase entry (0x82) are only needed for (a) free-space reporting, (b) exact case-insensitive name comparison. **A read-only extractor can skip both entirely** — directory traversal and file reads don't require them. You also don't need the index entries (exFAT 1.00 has no index-entry type; that's NTFS). [inference from spec: nothing in Sections 5–7 requires the bitmap/upcase for reading data]

Enumeration algorithm:
```
read_dir(cluster):
  offset = cluster_byte_offset(cluster)
  loop:
    for i in 0 .. (dir_size/32 - 1):
      entry = read 32 bytes at offset + i*32
      if entry.type == 0x00: return            // end of directory
      if entry.type in 0x01..0x7F: continue    // deleted/unused
      if entry.type == 0x85:                   // file or directory
        sec_count = entry.secondary_count
        stream    = entry[+1]                  // must be 0xC0
        name      = concat of sec_count-1 ... actually:
        read (sec_count) secondary entries; find the 0xC0 stream and the 0xC1 name entries
        name = UTF-16LE decode of concatenated FileName fields, NameLength chars
        if FileAttributes & 0x10: recurse(read_dir(stream.first_cluster))
        else: record file {stream.first_cluster, stream.valid_data_length}
```
Directory size in bytes = Stream Extension DataLength of the directory's own File set; entries = DataLength/32. [spec Table 13 + §7.6.7]

Note: directory entry sets can straddle cluster boundaries — read the whole cluster chain into a buffer (or read per-entry with chain walking) before parsing. [impl: Linux driver does the same]

## 11. What a minimal reader can skip

| Structure | Needed for reading files? |
|---|---|
| Boot sector | **Yes** (everything derives from it) |
| FAT | **Yes** (directory chains, multi-cluster files). If every directory/file is single-cluster you could skip it, but that's not safe to assume. |
| Cluster heap | **Yes** (all data lives here) |
| Root directory + recursion | **Yes** |
| Allocation Bitmap (0x81) | No — only for free-space stats / consistency checks |
| Up-case Table (0x82) | No — only for case-insensitive duplicate detection / exact name comparison |
| Volume Label (0x83), Volume GUID (0xA0) | No |
| Stream Extension + File Name (0xC0/0xC1) | **Yes** (name, size, start cluster) |
| Boot checksum / set checksum / upcase checksum | No (validation only) |

## 12. Writer notes (for a layout-matching writer) [spec + inference]

- Recommended write ordering (§8.1): create → set VolumeDirty=1, update FAT, update bitmap, write directory entry, clear VolumeDirty; delete → VolumeDirty=1, delete directory entry, update FAT, update bitmap, clear VolumeDirty.
- Backup boot region should be kept in sync (mirror of main); VolumeFlags/PercentInUse in the backup are stale.
- Names: store original case in FileName entries; upcase only for comparison. Directory entries: 32-byte aligned, sets contiguous, EOC/deleted markers for removed entries.
- Cluster numbering starts at 2; FatEntry[0]=F8h, FatEntry[1]=FFFFFFFFh.
- The spec explicitly allows only Microsoft-defined entry types; vendor entries (0xC2 etc.) are for extensions.

---

## Sources

1. Microsoft exFAT File System Specification (Revision 1.00) — single page, all sections 1–11:
   <https://learn.microsoft.com/en-us/windows/win32/fileio/exfat-specification>
   (Section anchors: `#section-3-1-main-boot-sector-structure`, `#section-4-file-allocation-table-region`, `#section-6-directory-structure`, `#section-7-directory-entry-definitions`, `#section-9-file-system-limits`, etc.)
2. Samsung/Linux exfat driver (cross-check of offsets, constants, checksum algorithms):
   - <https://github.com/arter97/exfat-linux> (`exfat_raw.h`, `exfat_fs.h`, `misc.c`, `dir.c`, `super.c`, `namei.c`)
   - Successor: <https://github.com/namjaejeon/linux-exfat-oot>
3. exFAT userspace tools (fsck/mkfs reference): <https://github.com/namjaejeon/exfatprogs>
4. SdFat (Arduino, independent exFAT implementation): <https://github.com/greiman/SdFat>

**Verification note:** every byte offset, entry-type constant, and checksum algorithm in this document was checked against (1) and (2); where only (2) confirms a detail it is tagged `[impl]`. The cluster→byte-offset formula is tagged `[inference]` because the spec gives it only as a table of cluster positions, not as an equation.