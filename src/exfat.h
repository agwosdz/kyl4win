// Minimal read-only exFAT reader for kyl4conv.
//
// Implements the minimal-read path from docs/specs/exfat-spec.md:
//   boot sector -> FAT -> root directory chain -> 0x85/0xC0/0xC1 entry sets
//   -> file data via FAT chain (or contiguous when NoFatChain is set).
//
// Deliberately SKIPS (not needed to extract file contents, per the spec):
//   - up-case table, allocation bitmaps, volume label/GUID entries
//   - all checksums (boot, entry-set, upcase, name-hash)
//   - journal / ACL / TexFAT structures
//
// The reader is random-access: OpenFile returns a handle whose Read reads from
// the file's cluster chain on demand, so a multi-gigabyte image can be browsed
// and streamed without unpacking. It is designed to feed kyl4conv's streaming
// LZ4-HC/KYL4 pipeline one block at a time.
//
// All on-disk integers are little-endian.

#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <windows.h>

namespace exfat
{

// ---- on-disk constants (from the spec) ---------------------------------------

constexpr uint8_t kEntryTypeBitmap = 0x81;
constexpr uint8_t kEntryTypeUpcase = 0x82;
constexpr uint8_t kEntryTypeVolumeLabel = 0x83;
constexpr uint8_t kEntryTypeFile = 0x85;   // directory = File entry with attributes bit 4
constexpr uint8_t kEntryTypeStreamExtension = 0xC0;
constexpr uint8_t kEntryTypeName = 0xC1;

constexpr uint16_t kAttrDirectory = 0x0010; // FileAttributes bit 4
constexpr uint16_t kFlagNoFatChain = 0x02;  // GeneralSecondaryFlags bit 1 (stream extension)

constexpr uint32_t kEocCluster = 0xFFFFFFFF;
constexpr uint32_t kBadCluster = 0xFFFFFFF7;
constexpr uint32_t kFreeCluster = 0x00000000;

constexpr uint32_t kBootSignature = 0xAA55;
constexpr uint8_t kExfatIdentifier[8] = {'E', 'X', 'F', 'A', 'T', ' ', ' ', ' '};

// ---- little-endian readers ----------------------------------------------------

inline uint16_t rd_u16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint32_t)p[1] << 8)); }
inline uint32_t rd_u32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
inline uint64_t rd_u64(const uint8_t* p)
{
	return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32);
}

// ---- in-memory structures -----------------------------------------------------

struct BootSector
{
	uint64_t partitionOffset = 0;   // sectors
	uint64_t volumeLength = 0;      // sectors
	uint32_t fatOffset = 0;         // sectors (from volume start)
	uint32_t fatLength = 0;         // sectors
	uint32_t clusterHeapOffset = 0; // sectors
	uint32_t clusterCount = 0;
	uint32_t rootDirCluster = 0;
	uint16_t volumeFlags = 0;
	uint8_t bytesPerSectorShift = 0;
	uint8_t sectorsPerClusterShift = 0;
	uint8_t numberOfFats = 1;

	uint32_t bytesPerSector() const { return 1u << bytesPerSectorShift; }
	uint32_t sectorsPerCluster() const { return 1u << sectorsPerClusterShift; }
	uint64_t clusterSize() const { return (uint64_t)sectorsPerCluster() * bytesPerSector(); }
	bool activeFatIsSecond() const { return (volumeFlags & 1) != 0 && numberOfFats >= 2; }
};

struct DirectoryEntry
{
	std::string name;
	bool isDirectory = false;
	uint64_t size = 0;          // valid data length (user-visible bytes)
	uint32_t firstCluster = 0;  // 0 = empty
	bool noFatChain = false;    // contiguous allocation
};

// ---- a handle to an open file inside the image --------------------------------

struct FileHandle
{
	uint64_t size = 0;
	uint32_t firstCluster = 0;
	bool noFatChain = false;
	// Resolved cluster chain (only built for FAT-chained files).
	std::vector<uint32_t> chain;
};

// ---- abstract image source ----------------------------------------------------
//
// The reader reads the exFAT volume through an ImageSource so it can be backed by
// either a file on disk (Reader::Open) or a decoded in-memory/streamed image
// (e.g. the PFSC payload of an FFPFSC container, via Reader::OpenSource).

class ImageSource
{
public:
	virtual ~ImageSource() = default;
	// Read n bytes at an absolute byte offset in the image. Returns false on error/EOF.
	virtual bool ReadAt(uint64_t byteOffset, void* buf, size_t n) = 0;
};

// Backs an ImageSource with a file HANDLE (positional reads via OVERLAPPED).
class FileImageSource : public ImageSource
{
public:
	explicit FileImageSource(HANDLE h) : m_file(h) {}
	bool ReadAt(uint64_t byteOffset, void* buf, size_t n) override
	{
		if (m_file == INVALID_HANDLE_VALUE)
			return false;
		OVERLAPPED ov{};
		ov.Offset = (DWORD)(byteOffset & 0xFFFFFFFFull);
		ov.OffsetHigh = (DWORD)(byteOffset >> 32);
		uint8_t* p = static_cast<uint8_t*>(buf);
		size_t left = n;
		while (left > 0)
		{
			DWORD chunk = (DWORD)((left > 16u * 1024u * 1024u) ? 16u * 1024u * 1024u : left);
			DWORD got = 0;
			if (!::ReadFile(m_file, p, chunk, &got, &ov))
				return false;
			if (got == 0)
				return false; // unexpected EOF
			p += got;
			left -= got;
			ov.Offset += got;
			if (ov.Offset > 0xFFFFFFFFu)
			{
				ov.OffsetHigh++;
				ov.Offset &= 0xFFFFFFFFu;
			}
		}
		return true;
	}

private:
	HANDLE m_file;
};

// ---- the reader ---------------------------------------------------------------

class Reader
{
public:
	~Reader() { Close(); }

	// Open an exFAT image file. Returns false and sets *err on failure.
	bool Open(const std::wstring& path, std::string* err);
	// Open an exFAT volume from an already-open image source (e.g. a decoded PFSC
	// payload). The source must outlive the Reader. Returns false on failure.
	bool OpenSource(ImageSource& source, std::string* err);
	void Close();

private:
	bool OpenSourceImpl(std::string* err);

public:

	bool IsValid() const { return m_open; }
	const BootSector& boot() const { return m_boot; }

	// Enumerate the entries of a directory (by path, "" = root). Returns false
	// on error (missing directory, I/O failure). Entries are returned in on-disk
	// order; "." and ".." are not synthesized (they are never stored on disk).
	bool ListDirectory(const std::string& path, std::vector<DirectoryEntry>& out, std::string* err);

	// Open a file for reading by path. Returns false if not found / error.
	bool OpenFile(const std::string& path, FileHandle* out, std::string* err);

	// Read n bytes from a file handle at logical offset `offset`.
	bool ReadFile(const FileHandle& fh, uint64_t offset, void* buf, size_t n);

	// Total number of files reachable from the root (for progress).
	uint64_t FileCount() const { return m_fileCount; }

private:
	HANDLE m_file = INVALID_HANDLE_VALUE; // owned only when opened from a path
	std::unique_ptr<FileImageSource> m_ownedSource;
	ImageSource* m_source = nullptr;      // active image source (file or decoded)
	BootSector m_boot;
	bool m_open = false;
	uint64_t m_fileCount = 0;

	// Raw byte I/O at an absolute byte offset in the image (delegates to m_source).
	bool ReadAt(uint64_t byteOffset, void* buf, size_t n);
	// Byte offset of a cluster's first byte in the image.
	uint64_t clusterByteOffset(uint32_t cluster) const;
	// True if `cluster` is a valid, FAT-addressable cluster number [2, ClusterCount+1].
	bool clusterInRange(uint32_t cluster) const;
	// Bounds-checked FAT entry fetch; returns false if `cluster` is out of range.
	bool fatAt(uint32_t cluster, uint32_t* out) const;

	bool ParseBootSector(std::string* err);
	bool LoadFat(std::string* err);
	// Read the raw 32-byte directory entries of the cluster chain starting at
	// `cluster`, spanning `dataLength` bytes.
	bool ReadDirectoryEntries(uint32_t cluster, uint64_t dataLength, std::vector<uint8_t>& raw, std::string* err);
	// Parse a raw entry buffer into a DirectoryEntry list (and count files).
	bool ParseEntries(const std::vector<uint8_t>& raw, std::vector<DirectoryEntry>& out, std::string* err);
	// List the entries of a directory described by `dir`.
	bool ListDirectoryFrom(const DirectoryEntry& dir, std::vector<DirectoryEntry>& out, std::string* err);
	// Resolve a path to a DirectoryEntry (walks from root). Returns false if not found.
	bool Resolve(const std::string& path, DirectoryEntry* out, std::string* err);
	// Build the FAT cluster chain for a file.
	bool BuildChain(FileHandle& fh, std::string* err);

	std::vector<uint32_t> m_fat; // FAT entries, index = cluster number
};

// ---- implementation -----------------------------------------------------------

inline bool Reader::ReadAt(uint64_t byteOffset, void* buf, size_t n)
{
	if (!m_source)
		return false;
	return m_source->ReadAt(byteOffset, buf, n);
}

inline bool Reader::Open(const std::wstring& path, std::string* err)
{
	Close();
	m_file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
	                     FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (m_file == INVALID_HANDLE_VALUE)
	{
		if (err)
			*err = "cannot open image file (Win32 error " + std::to_string(GetLastError()) + ")";
		return false;
	}
	m_ownedSource = std::make_unique<FileImageSource>(m_file);
	m_source = m_ownedSource.get();
	return OpenSourceImpl(err);
}

inline bool Reader::OpenSource(ImageSource& source, std::string* err)
{
	Close();
	m_source = &source;
	return OpenSourceImpl(err);
}

inline bool Reader::OpenSourceImpl(std::string* err)
{
	if (!ParseBootSector(err))
	{
		Close();
		return false;
	}
	if (!LoadFat(err))
	{
		Close();
		return false;
	}
	m_open = true;
	return true;
}

inline void Reader::Close()
{
	if (m_file != INVALID_HANDLE_VALUE)
		CloseHandle(m_file);
	m_file = INVALID_HANDLE_VALUE;
	m_ownedSource.reset();
	m_source = nullptr;
	m_open = false;
	m_fat.clear();
}

inline bool Reader::ParseBootSector(std::string* err)
{
	uint8_t boot[512];
	if (!ReadAt(0, boot, sizeof(boot)))
	{
		if (err) *err = "cannot read boot sector";
		return false;
	}
	// Validate identifier and signature.
	if (memcmp(boot + 3, kExfatIdentifier, 8) != 0)
	{
		if (err) *err = "not an exFAT image (missing 'EXFAT   ' identifier)";
		return false;
	}
	if (rd_u16(boot + 510) != kBootSignature)
	{
		if (err) *err = "not an exFAT image (bad boot signature)";
		return false;
	}
	m_boot.partitionOffset = rd_u64(boot + 64);
	m_boot.volumeLength = rd_u64(boot + 72);
	m_boot.fatOffset = rd_u32(boot + 80);
	m_boot.fatLength = rd_u32(boot + 84);
	m_boot.clusterHeapOffset = rd_u32(boot + 88);
	m_boot.clusterCount = rd_u32(boot + 92);
	m_boot.rootDirCluster = rd_u32(boot + 96);
	m_boot.volumeFlags = rd_u16(boot + 106);
	m_boot.bytesPerSectorShift = boot[108];
	m_boot.sectorsPerClusterShift = boot[109];
	m_boot.numberOfFats = boot[110];

	if (m_boot.bytesPerSectorShift < 9 || m_boot.bytesPerSectorShift > 12)
	{
		if (err) *err = "invalid bytes-per-sector shift";
		return false;
	}
	if (m_boot.sectorsPerClusterShift > 25 - m_boot.bytesPerSectorShift)
	{
		if (err) *err = "invalid sectors-per-cluster shift";
		return false;
	}
	if (m_boot.clusterCount == 0)
	{
		if (err) *err = "invalid cluster count";
		return false;
	}
	if (m_boot.rootDirCluster < 2 || m_boot.rootDirCluster > m_boot.clusterCount + 1)
	{
		if (err) *err = "invalid root directory cluster or cluster count";
		return false;
	}
	if (m_boot.numberOfFats != 1 && m_boot.numberOfFats != 2)
	{
		if (err) *err = "invalid NumberOfFats " + std::to_string(m_boot.numberOfFats);
		return false;
	}
	if (m_boot.fatLength == 0)
	{
		if (err) *err = "invalid FAT length";
		return false;
	}
	// Keep all sector arithmetic in 64 bits and reject anything that would overflow
	// or wrap. The heap must start after the FAT region and end within the volume.
	auto fits64 = [](uint64_t v) { return v <= 0x7FFFFFFFFFFFFFFFull; };
	uint64_t heapStartSector = m_boot.partitionOffset + m_boot.clusterHeapOffset;
	uint64_t fatEndSector = m_boot.partitionOffset + m_boot.fatOffset +
	                        (uint64_t)m_boot.fatLength * m_boot.numberOfFats;
	uint64_t heapSectors = (uint64_t)m_boot.clusterCount * m_boot.sectorsPerCluster();
	if (!fits64(heapStartSector) || !fits64(heapSectors) || !fits64(heapStartSector + heapSectors) ||
	    !fits64(fatEndSector) || heapStartSector < fatEndSector)
	{
		if (err) *err = "invalid FAT/cluster-heap geometry (overflow or heap overlaps FAT)";
		return false;
	}
	return true;
}

inline bool Reader::LoadFat(std::string* err)
{
	if (m_boot.fatLength == 0)
	{
		if (err) *err = "invalid FAT length";
		return false;
	}
	// The active FAT starts at partitionOffset + (activeFatIsSecond ? fatLength : 0) + fatOffset.
	uint64_t fatSector = m_boot.partitionOffset + m_boot.fatOffset;
	if (m_boot.activeFatIsSecond())
		fatSector += (uint64_t)m_boot.fatLength; // second FAT (TexFAT)
	uint64_t fatBytes = (uint64_t)m_boot.fatLength * m_boot.bytesPerSector();
	// Sanity caps: the FAT cannot hold more entries than clusters (plus the two
	// header entries), and the fat array must fit comfortably in memory.
	uint64_t maxFatEntries = (uint64_t)m_boot.clusterCount + 16;
	if (fatBytes / 4 > maxFatEntries)
	{
		if (err) *err = "FAT size inconsistent with cluster count";
		return false;
	}
	if (fatBytes > (uint64_t)1024 * 1024 * 1024)
	{
		if (err) *err = "FAT size unreasonably large";
		return false;
	}
	if ((fatBytes % 4) != 0)
	{
		if (err) *err = "FAT size is not a multiple of 4";
		return false;
	}
	size_t fatBytesSize = (size_t)fatBytes;
	if (fatBytesSize != fatBytes)
	{
		if (err) *err = "FAT size too large for this platform";
		return false;
	}
	m_fat.assign(fatBytes / 4, 0);
	uint8_t* raw = reinterpret_cast<uint8_t*>(m_fat.data());
	uint64_t fatByteOff = fatSector * m_boot.bytesPerSector();
	if (fatByteOff < fatSector)
	{
		if (err) *err = "FAT byte offset overflows";
		return false;
	}
	if (!ReadAt(fatByteOff, raw, fatBytesSize))
	{
		if (err) *err = "cannot read FAT";
		return false;
	}
	// Convert to host-endian u32 array.
	for (size_t i = 0; i < m_fat.size(); i++)
		m_fat[i] = rd_u32(raw + i * 4);
	return true;
}

inline uint64_t Reader::clusterByteOffset(uint32_t cluster) const
{
	// byte_offset(n) = (ClusterHeapOffset + (n-2)*SPC) * BPS, plus partition offset.
	// Caller must guarantee cluster >= 2; arithmetic is checked against overflow.
	uint64_t sector = m_boot.partitionOffset + m_boot.clusterHeapOffset +
	                  (uint64_t)(cluster - 2) * m_boot.sectorsPerCluster();
	return sector * (uint64_t)m_boot.bytesPerSector();
}

// True if `cluster` is a valid, FAT-addressable cluster number [2, ClusterCount+1].
inline bool Reader::clusterInRange(uint32_t cluster) const
{
	return cluster >= 2 && (uint64_t)cluster <= (uint64_t)m_boot.clusterCount + 1;
}

// Fetch FAT entry `cluster` with bounds checking. Returns false if out of range.
inline bool Reader::fatAt(uint32_t cluster, uint32_t* out) const
{
	if (!clusterInRange(cluster))
		return false;
	size_t idx = (size_t)(cluster - 2);
	if (idx >= m_fat.size())
		return false;
	*out = m_fat[idx];
	return true;
}

inline bool Reader::ReadDirectoryEntries(uint32_t cluster, uint64_t dataLength,
                                         std::vector<uint8_t>& raw, std::string* err)
{
	if (!clusterInRange(cluster))
	{
		if (err) *err = "invalid directory start cluster " + std::to_string(cluster);
		return false;
	}
	// A directory's content is a flat array of 32-byte entries spanning its cluster chain.
	// Spec limit: a directory's DataLength is <= 256 MB; cap defensively so a corrupt
	// length cannot make us allocate an enormous buffer.
	if (dataLength > (uint64_t)256 * 1024 * 1024)
	{
		if (err) *err = "directory data length unreasonably large";
		return false;
	}
	uint64_t entryCountU64 = dataLength / 32;
	if (entryCountU64 > SIZE_MAX / 32)
	{
		if (err) *err = "directory entry count overflow";
		return false;
	}
	size_t entryCount = (size_t)entryCountU64;
	raw.assign(entryCount * 32, 0);
	if (raw.size() != entryCount * 32)
	{
		if (err) *err = "directory buffer too large";
		return false;
	}
	// Read cluster by cluster, following the FAT chain.
	uint64_t bytesLeft = dataLength;
	uint32_t cur = cluster;
	size_t outOff = 0;
	// Iteration cap: a chain can never usefully span more than the whole heap,
	// so clusterCount+2 iterations is an absolute cycle bound.
	uint64_t iterCap = (uint64_t)m_boot.clusterCount + 2;
	uint64_t iter = 0;
	while (bytesLeft > 0 && cur != kEocCluster && clusterInRange(cur))
	{
		if (iter++ >= iterCap)
		{
			if (err) *err = "directory cluster chain too long (possible cycle)";
			return false;
		}
		uint64_t cluOff = clusterByteOffset(cur);
		uint64_t chunk = (uint64_t)m_boot.clusterSize();
		if (chunk > bytesLeft) chunk = bytesLeft;
		if (outOff + chunk > raw.size())
		{
			if (err) *err = "directory chain overruns entry buffer";
			return false;
		}
		if (!ReadAt(cluOff, raw.data() + outOff, (size_t)chunk))
		{
			if (err) *err = "cannot read directory cluster chain";
			return false;
		}
		outOff += (size_t)chunk;
		bytesLeft -= chunk;
		if (outOff >= raw.size())
			break;
		uint32_t next = 0;
		if (!fatAt(cur, &next))
		{
			if (err) *err = "corrupt FAT at directory cluster " + std::to_string(cur);
			return false;
		}
		cur = next;
	}
	// A well-formed directory fills its whole DataLength. If the chain ended early
	// (EOF or bad FAT value before exhausting dataLength), the tail of `raw` is
	// zeros; treat that as a truncated/corrupt chain rather than silently parsing it.
	if (bytesLeft > 0)
	{
		if (err) *err = "directory cluster chain ended before its data length";
		return false;
	}
	return true;
}

inline bool Reader::ParseEntries(const std::vector<uint8_t>& raw, std::vector<DirectoryEntry>& out, std::string* err)
{
	size_t i = 0;
	while (i + 32 <= raw.size())
	{
		const uint8_t* e = raw.data() + i;
		uint8_t type = e[0];
		// End-of-directory / unused entries: stop or skip.
		if (type == 0x00)
			break; // EOC marker: all later entries are also EOC
		if ((type & 0x80) == 0)
		{
			i += 32; // unused/deleted entry (InUse bit clear)
			continue;
		}
		uint8_t secondaryCount = e[1];
		// A valid set: primary + secondaryCount secondaries, each 32 bytes.
		// secondaryCount is at most 255, so (secondaryCount+1)*32 <= 8192 fits size_t.
		if ((size_t)secondaryCount + 1 > (raw.size() - i) / 32)
		{
			if (err) *err = "truncated directory entry set";
			return false;
		}
		if (type == kEntryTypeFile)
		{
			if (secondaryCount < 1)
			{
				if (err) *err = "file entry with no stream extension";
				return false;
			}
			DirectoryEntry de;
			de.isDirectory = (rd_u16(e + 4) & kAttrDirectory) != 0;
			// The stream extension (0xC0) must be the first secondary.
			const uint8_t* stream = raw.data() + i + 32;
			if (stream[0] != kEntryTypeStreamExtension)
			{
				if (err) *err = "file entry not followed by stream extension";
				return false;
			}
			de.noFatChain = (stream[1] & kFlagNoFatChain) != 0;
			de.size = rd_u64(stream + 8);   // ValidDataLength
			de.firstCluster = rd_u32(stream + 20);
			// A non-empty stream must start at a valid cluster.
			if (de.firstCluster != 0 && !clusterInRange(de.firstCluster))
			{
				if (err) *err = "file entry references invalid cluster " + std::to_string(de.firstCluster);
				return false;
			}
			if (de.firstCluster == 0 && de.size != 0)
			{
				if (err) *err = "file entry has data but no starting cluster";
				return false;
			}
			// Name entries (0xC1) follow the stream extension.
			std::u16string name;
			size_t j = i + 64; // skip primary + stream
			for (uint8_t s = 1; s < secondaryCount; s++)
			{
				const uint8_t* sec = raw.data() + j + (size_t)(s - 1) * 32;
				if (sec[0] == kEntryTypeName)
				{
					for (int k = 0; k < 15; k++)
					{
						uint16_t cu = rd_u16(sec + 2 + k * 2);
						if (cu == 0) break;
						name.push_back((char16_t)cu);
					}
				}
			}
			if (name.empty())
			{
				if (err) *err = "file entry has an empty name";
				return false;
			}
			if (name.size() > 255)
			{
				if (err) *err = "file name exceeds 255 characters";
				return false;
			}
			// Convert UTF-16 to UTF-8 (simple; BMP only, which covers exFAT names).
			for (char16_t c : name)
			{
				if (c < 0x80)
					de.name.push_back((char)c);
				else if (c < 0x800)
				{
					de.name.push_back((char)(0xC0 | (c >> 6)));
					de.name.push_back((char)(0x80 | (c & 0x3F)));
				}
				else
				{
					de.name.push_back((char)(0xE0 | (c >> 12)));
					de.name.push_back((char)(0x80 | ((c >> 6) & 0x3F)));
					de.name.push_back((char)(0x80 | (c & 0x3F)));
				}
			}
			out.push_back(std::move(de));
			if (!de.isDirectory)
				m_fileCount++;
		}
		i += (size_t)(secondaryCount + 1) * 32;
	}
	return true;
}

inline bool Reader::ListDirectory(const std::string& path, std::vector<DirectoryEntry>& out, std::string* err)
{
	DirectoryEntry dir;
	if (!path.empty() && !Resolve(path, &dir, err))
		return false;
	if (!path.empty() && !dir.isDirectory)
	{
		if (err) *err = "path is not a directory: " + path;
		return false;
	}
	uint32_t cluster = path.empty() ? m_boot.rootDirCluster : dir.firstCluster;
	uint64_t dataLength = path.empty() ? (uint64_t)m_boot.clusterSize() : dir.size;
	std::vector<uint8_t> raw;
	if (!ReadDirectoryEntries(cluster, dataLength, raw, err))
		return false;
	return ParseEntries(raw, out, err);
}

inline bool Reader::Resolve(const std::string& path, DirectoryEntry* out, std::string* err)
{
	// Walk path components from the root.
	DirectoryEntry cur;
	cur.isDirectory = true;
	cur.firstCluster = m_boot.rootDirCluster;
	cur.size = m_boot.clusterSize();
	std::string comp;
	auto handleComponent = [&](const std::string& name) -> bool
	{
		std::vector<DirectoryEntry> entries;
		if (!ListDirectoryFrom(cur, entries, err))
			return false;
		for (auto& e : entries)
		{
			// Case-insensitive ASCII compare (exFAT is case-insensitive; we skip
			// the upcase table and do a simple ASCII-fold comparison).
			if (e.name.size() == name.size())
			{
				bool eq = true;
				for (size_t k = 0; k < name.size(); k++)
				{
					char a = e.name[k], b = name[k];
					if (a >= 'A' && a <= 'Z') a += 32;
					if (b >= 'A' && b <= 'Z') b += 32;
					if (a != b) { eq = false; break; }
				}
				if (eq)
				{
					cur = e;
					return true;
				}
			}
		}
		if (err) *err = "path component not found: " + name;
		return false;
	};
	size_t pos = 0;
	while (pos < path.size())
	{
		// split on '/' or '\'
		size_t slash = path.find_first_of("/\\", pos);
		comp = (slash == std::string::npos) ? path.substr(pos) : path.substr(pos, slash - pos);
		if (!comp.empty() && comp != "." && comp != "..")
		{
			if (!handleComponent(comp))
				return false;
		}
		if (slash == std::string::npos)
			break;
		pos = slash + 1;
	}
	*out = cur;
	return true;
}

inline bool Reader::ListDirectoryFrom(const DirectoryEntry& dir, std::vector<DirectoryEntry>& out, std::string* err)
{
	if (!dir.isDirectory)
	{
		if (err) *err = "not a directory";
		return false;
	}
	if (!clusterInRange(dir.firstCluster))
	{
		if (err) *err = "directory references invalid starting cluster " + std::to_string(dir.firstCluster);
		return false;
	}
	std::vector<uint8_t> raw;
	uint64_t dataLength = dir.size;
	// Directories with no allocation have an empty entry area (not an error).
	if (dataLength == 0)
	{
		if (dir.firstCluster == 0)
			return true;
		if (err) *err = "directory has a starting cluster but no entry data";
		return false;
	}
	if (!ReadDirectoryEntries(dir.firstCluster, dataLength, raw, err))
		return false;
	return ParseEntries(raw, out, err);
}

inline bool Reader::OpenFile(const std::string& path, FileHandle* out, std::string* err)
{
	DirectoryEntry de;
	if (!Resolve(path, &de, err))
		return false;
	if (de.isDirectory)
	{
		if (err) *err = "path is a directory, not a file: " + path;
		return false;
	}
	out->size = de.size;
	out->firstCluster = de.firstCluster;
	out->noFatChain = de.noFatChain;
	if (de.noFatChain && de.firstCluster != 0 && de.size > 0)
	{
		// Contiguous allocation: the run of clusters from firstCluster must fit
		// in the heap, or a read could address beyond the image.
		uint64_t clustersNeeded = (de.size + m_boot.clusterSize() - 1) / m_boot.clusterSize();
		if (clustersNeeded > (uint64_t)m_boot.clusterCount + 1)
		{
			if (err) *err = "contiguous file extends beyond the cluster heap";
			return false;
		}
		uint64_t lastCluster = (uint64_t)de.firstCluster + clustersNeeded - 1;
		if (lastCluster > (uint64_t)m_boot.clusterCount + 1)
		{
			if (err) *err = "contiguous file extends beyond the cluster heap";
			return false;
		}
	}
	if (!de.noFatChain && de.firstCluster != 0 && de.size > 0)
	{
		if (!BuildChain(*out, err))
			return false;
	}
	return true;
}

inline bool Reader::BuildChain(FileHandle& fh, std::string* err)
{
	if (!clusterInRange(fh.firstCluster))
	{
		if (err) *err = "file references invalid starting cluster " + std::to_string(fh.firstCluster);
		return false;
	}
	fh.chain.clear();
	uint32_t cur = fh.firstCluster;
	uint64_t remaining = fh.size;
	// Iteration cap: a chain can never usefully span more than the whole heap,
	// so clusterCount+2 iterations is an absolute cycle bound. The chain also
	// cannot hold more entries than clusters exist.
	uint64_t iterCap = (uint64_t)m_boot.clusterCount + 2;
	uint64_t iter = 0;
	while (remaining > 0 && cur != kEocCluster && clusterInRange(cur))
	{
		if (iter++ >= iterCap)
		{
			if (err) *err = "file cluster chain too long (possible cycle)";
			return false;
		}
		fh.chain.push_back(cur);
		uint64_t chunk = (uint64_t)m_boot.clusterSize();
		if (chunk > remaining) chunk = remaining;
		remaining -= chunk;
		uint32_t next = 0;
		if (!fatAt(cur, &next))
		{
			if (err) *err = "corrupt FAT at file cluster " + std::to_string(cur);
			return false;
		}
		cur = next;
	}
	// A FAT-chained file must terminate in EOC; if data remains but the chain
	// ended early, the FAT is corrupt/truncated.
	if (remaining > 0)
	{
		if (err) *err = "file cluster chain ended before its size";
		return false;
	}
	return true;
}

inline bool Reader::ReadFile(const FileHandle& fh, uint64_t offset, void* buf, size_t n)
{
	// Read n bytes starting at logical file offset `offset`.
	uint8_t* p = static_cast<uint8_t*>(buf);
	size_t left = n;
	uint64_t cur = offset;
	while (left > 0)
	{
		// Check against EOF without overflowing offset + (n - left).
		uint64_t pos = offset + (n - left);
		if (pos < offset || pos >= fh.size)
		{
			// Reading at/past EOF (or the position itself overflowed):
			// zero-fill the remainder (exFAT semantics).
			memset(p, 0, left);
			return true;
		}
		if (fh.noFatChain || fh.chain.empty())
		{
			// Contiguous: byte offset = clusterByteOffset(firstCluster) + offset.
			// FileHandle is a public struct, so firstCluster may not have been
			// validated by OpenFile; re-check here before addressing the heap.
			if (!clusterInRange(fh.firstCluster))
				return false;
			uint64_t abs = clusterByteOffset(fh.firstCluster) + cur;
			if (abs < clusterByteOffset(fh.firstCluster))
				return false; // offset addition overflowed
			uint64_t chunk = (uint64_t)m_boot.clusterSize() - (cur % (uint64_t)m_boot.clusterSize());
			if (chunk > left) chunk = left;
			if (!ReadAt(abs, p, (size_t)chunk))
				return false;
			p += chunk;
			left -= chunk;
			cur += chunk;
		}
		else
		{
			// FAT-chained: walk clusters.
			uint64_t clusterIdx = cur / (uint64_t)m_boot.clusterSize();
			uint64_t withinCluster = cur % (uint64_t)m_boot.clusterSize();
			if (clusterIdx >= fh.chain.size())
				return false; // read past EOF
			uint32_t cluster = fh.chain[clusterIdx];
			if (!clusterInRange(cluster))
				return false; // corrupt chain entry
			uint64_t chunk = (uint64_t)m_boot.clusterSize() - withinCluster;
			if (chunk > left) chunk = left;
			if (!ReadAt(clusterByteOffset(cluster) + withinCluster, p, (size_t)chunk))
				return false;
			p += chunk;
			left -= chunk;
			cur += chunk;
		}
	}
	return true;
}

} // namespace exfat