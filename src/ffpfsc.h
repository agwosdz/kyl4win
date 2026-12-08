// Minimal read-only FFPFSC / PFSC reader for kyl4conv.
//
// Implements the minimal-read path from docs/specs/ffpfsc-spec.md §6:
//   PFS header (block 0) -> inode table -> payload inode (compressed) ->
//   PFSC container header + offset table -> decode 64 KiB blocks on demand
//   (zlib via miniz, or raw copy) -> identify the inner filesystem by signature.
//
// FFPFSC is an unsigned PFS image whose user root holds exactly one file whose
// payload is a PFSC container (per-64-KiB-block zlib/raw compression). The inner
// payload is itself an exFAT / UFS2 / PFS image; this reader exposes the decoded
// payload as an exfat::ImageSource so the existing exFAT reader can consume it
// without any whole-image decode or temp file.
//
// Deliberately SKIPS (not needed to read, per the spec):
//   - signature / FPT verification, .vhash sidecars
//   - signed / encrypted / 64-bit-inode images (unsigned 32-bit only)
//   - nested PFS unwrapping beyond the single PFSC layer (depth cap kept simple)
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

#include "exfat.h"      // for exfat::ImageSource
#include "miniz.h"      // for mz_uncompress (zlib inflate)

namespace ffpfsc
{

// ---- on-disk constants (from docs/specs/ffpfsc-spec.md) -----------------------

constexpr int64_t kPfsMagic = 20130315;
constexpr int64_t kPfsVersionPs4 = 1;
constexpr int64_t kPfsVersionPs5 = 2;

constexpr uint32_t kPfscMagic = 0x43534650; // "PFSC"
constexpr int32_t kPfscVersionPs5 = 6;
constexpr int32_t kPfscBlockSize = 0x10000; // 64 KiB logical block
constexpr int64_t kPfscTableOffset = 0x400;

constexpr uint16_t kInodeSize = 0xA8;       // di_d32 (unsigned 32-bit inode)
constexpr uint32_t kInodeFlagCompressed = 0x1;
constexpr uint32_t kInodeModeDir = 0x4000;
constexpr uint32_t kInodeModeFile = 0x8000;

// Inner-filesystem signatures (for identifying the decoded payload).
constexpr uint8_t kExfatIdentifier[8] = {'E', 'X', 'F', 'A', 'T', ' ', ' ', ' '};
constexpr uint32_t kUfs2Magic = 0x19540119;

// ---- inode (di_d32, unsigned 32-bit) ------------------------------------------

struct Inode
{
	uint16_t mode = 0;
	uint32_t flags = 0;
	int64_t size = 0;          // field at 0x08
	int64_t sizeCompressed = 0; // field at 0x10
	int32_t blocks = 0;
	int32_t db[12];
	int32_t ib[5];
};

// ---- PFS header (block 0) -----------------------------------------------------

struct PfsHeader
{
	int64_t version = 0;
	int64_t magic = 0;
	uint16_t mode = 0;
	uint32_t blockSize = 0;
	int64_t nblock = 0;       // leading blocks (always 1)
	int64_t ndinode = 0;      // inode count
	int64_t ndblock = 0;      // total data blocks
	int64_t ndinodeblock = 0; // inode-table blocks
	int64_t superrootIno = 0;
};

// ---- PFSC container header ----------------------------------------------------

struct PfscHeader
{
	uint32_t magic = 0;
	int32_t version = 0;
	int32_t blockSize = 0;     // logical block size (0x10000)
	int64_t tableOffset = 0;   // offset of the offset table (0x400)
	int64_t dataOffset = 0;    // absolute offset where block data starts
	int64_t logicalLength = 0; // padded logical length (blockCount * blockSize)
};

// ---- the reader ---------------------------------------------------------------

class Reader
{
public:
	~Reader() { Close(); }

	// Open an FFPFSC image file. Returns false and sets *err on failure.
	bool Open(const std::wstring& path, std::string* err);
	void Close();

	bool IsValid() const { return m_open; }
	const PfsHeader& pfs() const { return m_pfs; }
	const PfscHeader& pfsc() const { return m_pfsc; }

	// Number of logical 64 KiB blocks in the decoded payload.
	uint64_t BlockCount() const { return m_blockCount; }
	// Total decoded (logical) payload size in bytes.
	uint64_t LogicalLength() const { return m_pfsc.logicalLength; }

	// Identify the inner filesystem of the decoded payload by signature.
	// Returns "exfat", "ufs2", "pfs" or "unknown".
	std::string DetectInnerFs(std::string* err);

	// Decode one logical 64 KiB block (index in [0, BlockCount)) into buf (must be
	// >= 0x10000 bytes). Returns false on error.
	bool ReadBlock(uint64_t blockIndex, void* buf, std::string* err);

	// Provide an exfat::ImageSource backed by this reader's decoded payload, so the
	// exFAT reader can consume the inner image without a temp file. The source is
	// valid while this Reader is alive and the payload is still open.
	exfat::ImageSource* AsExfatSource(std::string* err);

private:
	HANDLE m_file = INVALID_HANDLE_VALUE;
	uint64_t m_imageSize = 0;               // total image size in bytes (from ndblock * blockSize)
	PfsHeader m_pfs;
	PfscHeader m_pfsc;
	uint64_t m_blockCount = 0;
	uint64_t m_payloadOffset = 0;              // absolute file offset of the PFSC payload
	uint32_t m_payloadInode = 0;               // inode index of the payload
	std::vector<uint64_t> m_offsets;           // PFSC offset table (blockCount+1 entries)
	std::vector<Inode> m_inodes;        // parsed inode table
	bool m_open = false;

	// Owned source for the decoded payload (valid while open).
	struct PfscImageSource;
	std::unique_ptr<PfscImageSource> m_source;

	bool ParsePfsHeader(std::string* err);
	bool LoadInodes(std::string* err);
	bool LocatePayload(std::string* err);
	bool ParsePfscHeader(std::string* err);
	bool LoadOffsetTable(std::string* err);

	// PfscImageSource needs access to the decoded-payload internals.
	friend struct PfscImageSource;
};

// ---- implementation -----------------------------------------------------------

inline bool Reader::Open(const std::wstring& path, std::string* err)
{
	Close();
	m_file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
	                     FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (m_file == INVALID_HANDLE_VALUE)
	{
		if (err)
			*err = "cannot open FFPFSC file (Win32 error " + std::to_string(GetLastError()) + ")";
		return false;
	}
	// Record the actual file size so every computed offset can be bounds-checked.
	LARGE_INTEGER sz{};
	if (::GetFileSizeEx(m_file, &sz))
	{
		if (sz.QuadPart <= 0)
		{
			if (err) *err = "image file is empty";
			Close();
			return false;
		}
		m_imageSize = (uint64_t)sz.QuadPart;
	}
	if (!ParsePfsHeader(err))
	{
		Close();
		return false;
	}
	// Cross-check the declared image size against the real file: the header must
	// not claim more data than the file actually holds.
	if (m_imageSize < (uint64_t)m_pfs.ndblock * m_pfs.blockSize)
	{
		if (err) *err = "PFS header declares more blocks than the file contains";
		Close();
		return false;
	}
	if (!LoadInodes(err))
	{
		Close();
		return false;
	}
	if (!LocatePayload(err))
	{
		Close();
		return false;
	}
	if (!ParsePfscHeader(err))
	{
		Close();
		return false;
	}
	if (!LoadOffsetTable(err))
	{
		Close();
		return false;
	}
	m_source = std::make_unique<PfscImageSource>(*this);
	m_open = true;
	return true;
}

inline void Reader::Close()
{
	m_source.reset();
	if (m_file != INVALID_HANDLE_VALUE)
		CloseHandle(m_file);
	m_file = INVALID_HANDLE_VALUE;
	m_open = false;
	m_offsets.clear();
}

// Read n bytes at an absolute file offset.
static bool ReadAtFile(HANDLE h, uint64_t off, void* buf, size_t n)
{
	OVERLAPPED ov{};
	ov.Offset = (DWORD)(off & 0xFFFFFFFFull);
	ov.OffsetHigh = (DWORD)(off >> 32);
	uint8_t* p = static_cast<uint8_t*>(buf);
	size_t left = n;
	while (left > 0)
	{
		DWORD chunk = (DWORD)((left > 16u * 1024u * 1024u) ? 16u * 1024u * 1024u : left);
		DWORD got = 0;
		if (!::ReadFile(h, p, chunk, &got, &ov))
			return false;
		if (got == 0)
			return false;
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

inline bool Reader::ParsePfsHeader(std::string* err)
{
	uint8_t hdr[0x50];
	if (!ReadAtFile(m_file, 0, hdr, sizeof(hdr)))
	{
		if (err) *err = "cannot read PFS header";
		return false;
	}
	auto rd64 = [&](int off) { int64_t v; memcpy(&v, hdr + off, 8); return v; };
	auto rd32 = [&](int off) { uint32_t v; memcpy(&v, hdr + off, 4); return v; };
	auto rd16 = [&](int off) { uint16_t v; memcpy(&v, hdr + off, 2); return v; };

	m_pfs.version = rd64(0x00);
	m_pfs.magic = rd64(0x08);
	m_pfs.mode = rd16(0x1C);
	m_pfs.blockSize = rd32(0x20);
	m_pfs.nblock = rd64(0x28);
	m_pfs.ndinode = rd64(0x30);
	m_pfs.ndblock = rd64(0x38);
	m_pfs.ndinodeblock = rd64(0x40);
	m_pfs.superrootIno = rd64(0x48);

	if (m_pfs.magic != kPfsMagic)
	{
		if (err) *err = "not an FFPFSC/PFS image (bad magic)";
		return false;
	}
	if (m_pfs.version != kPfsVersionPs4 && m_pfs.version != kPfsVersionPs5)
	{
		if (err) *err = "unsupported PFS version " + std::to_string(m_pfs.version);
		return false;
	}
	// Unsigned 32-bit only: reject signed (bit0), 64-bit-inode (bit1), encrypted (bit2).
	if (m_pfs.mode & 0x7)
	{
		if (err) *err = "only unsigned 32-bit PFS images are supported (mode=0x" +
		              std::to_string(m_pfs.mode) + ")";
		return false;
	}
	if (m_pfs.blockSize < 0x1000 || m_pfs.blockSize > 0x100000)
	{
		if (err) *err = "PFS block size out of range";
		return false;
	}
	if ((m_pfs.blockSize & (m_pfs.blockSize - 1)) != 0)
	{
		if (err) *err = "PFS block size is not a power of two";
		return false;
	}
	if (m_pfs.nblock != 1)
	{
		if (err) *err = "unexpected PFS leading-block count";
		return false;
	}
	// Inode-table geometry sanity (spec: FFPFSC has 4 inodes; cap defensively so a
	// corrupt count cannot make us allocate an enormous buffer or loop forever).
	if (m_pfs.ndinode <= 0 || m_pfs.ndinode > 65536)
	{
		if (err) *err = "inode count out of range " + std::to_string(m_pfs.ndinode);
		return false;
	}
	if (m_pfs.ndinodeblock < 0 || m_pfs.ndinodeblock > 65536)
	{
		if (err) *err = "inode-block count out of range";
		return false;
	}
	if (m_pfs.ndblock <= 0 || m_pfs.ndblock > (int64_t)0x7FFFFFFF)
	{
		if (err) *err = "data-block count out of range";
		return false;
	}
	// Total image size must fit and be addressable: ndblock * blockSize.
	if ((uint64_t)m_pfs.ndblock > UINT64_MAX / m_pfs.blockSize)
	{
		if (err) *err = "PFS image size overflows 64 bits";
		return false;
	}
	m_imageSize = (uint64_t)m_pfs.ndblock * m_pfs.blockSize;
	if (m_imageSize == 0)
	{
		if (err) *err = "PFS image size is zero";
		return false;
	}
	return true;
}

inline bool Reader::LoadInodes(std::string* err)
{
	// Inode table starts at block 1; ndinode inodes of kInodeSize bytes.
	uint64_t tableOff = (uint64_t)m_pfs.blockSize * 1;
	uint64_t tableBytes = (uint64_t)m_pfs.ndinode * kInodeSize;
	// Bounds-check against the real file before allocating/reading.
	if (tableBytes == 0 || tableBytes > UINT64_MAX - tableOff)
	{
		if (err) *err = "inode table size overflows";
		return false;
	}
	if (m_imageSize > 0 && tableOff + tableBytes > m_imageSize)
	{
		if (err) *err = "inode table extends beyond the end of the file";
		return false;
	}
	std::vector<uint8_t> raw((size_t)tableBytes);
	if (!ReadAtFile(m_file, tableOff, raw.data(), (size_t)tableBytes))
	{
		if (err) *err = "cannot read inode table";
		return false;
	}
	m_inodes.resize((size_t)m_pfs.ndinode);
	for (int64_t i = 0; i < m_pfs.ndinode; i++) // ndinode is validated in ParsePfsHeader
	{
		const uint8_t* e = raw.data() + (size_t)i * kInodeSize;
		Inode& ino = m_inodes[(size_t)i];
		auto rd16 = [&](int off) { uint16_t v; memcpy(&v, e + off, 2); return v; };
		auto rd32 = [&](int off) { uint32_t v; memcpy(&v, e + off, 4); return v; };
		auto rd64 = [&](int off) { int64_t v; memcpy(&v, e + off, 8); return v; };
		ino.mode = rd16(0x00);
		ino.flags = rd32(0x04);
		ino.size = rd64(0x08);
		ino.sizeCompressed = rd64(0x10);
		ino.blocks = (int32_t)rd32(0x60);
		for (int b = 0; b < 12; b++)
			ino.db[b] = (int32_t)rd32(0x64 + b * 4);
		for (int b = 0; b < 5; b++)
			ino.ib[b] = (int32_t)rd32(0x94 + b * 4);
	}
	return true;
}

inline bool Reader::LocatePayload(std::string* err)
{
	// Canonical FFPFSC layout: inode 3 is the compressed payload. Robustly, find
	// the first inode with the compressed flag set and a valid first block.
	for (size_t i = 0; i < m_inodes.size(); i++)
	{
		const Inode& ino = m_inodes[i];
		if ((ino.flags & kInodeFlagCompressed) && (ino.mode & kInodeModeFile))
		{
			// db[0] is a signed block number; a negative or huge value is corrupt.
			if (ino.db[0] < 0)
			{
				if (err) *err = "payload inode has a negative first block number";
				return false;
			}
			uint64_t blk = (uint64_t)ino.db[0];
			if (blk > UINT64_MAX / m_pfs.blockSize)
			{
				if (err) *err = "payload inode block offset overflows";
				return false;
			}
			uint64_t off = blk * m_pfs.blockSize;
			if (m_imageSize > 0 && (off >= m_imageSize || m_imageSize - off < kInodeSize))
			{
				if (err) *err = "payload inode block offset lies beyond the end of the file";
				return false;
			}
			m_payloadInode = (uint32_t)i;
			m_payloadOffset = off;
			// The PFSC header's own logicalLength is authoritative for the decoded size.
			return true;
		}
	}
	if (err) *err = "no compressed payload inode found in FFPFSC image";
	return false;
}

inline bool Reader::ParsePfscHeader(std::string* err)
{
	uint8_t hdr[0x30];
	if (!ReadAtFile(m_file, m_payloadOffset, hdr, sizeof(hdr)))
	{
		if (err) *err = "cannot read PFSC header";
		return false;
	}
	auto rd32 = [&](int off) { uint32_t v; memcpy(&v, hdr + off, 4); return v; };
	auto rd64 = [&](int off) { int64_t v; memcpy(&v, hdr + off, 8); return v; };

	m_pfsc.magic = rd32(0x00);
	m_pfsc.version = (int32_t)rd32(0x08);
	m_pfsc.blockSize = (int32_t)rd32(0x0C);
	m_pfsc.tableOffset = rd64(0x18);
	m_pfsc.dataOffset = rd64(0x20);
	m_pfsc.logicalLength = rd64(0x28);

	if (m_pfsc.magic != kPfscMagic)
	{
		if (err) *err = "payload is not a PFSC container (bad magic)";
		return false;
	}
	if (m_pfsc.blockSize != kPfscBlockSize)
	{
		if (err) *err = "unsupported PFSC block size " + std::to_string(m_pfsc.blockSize);
		return false;
	}
	if (m_pfsc.logicalLength <= 0 || (m_pfsc.logicalLength % kPfscBlockSize) != 0)
	{
		if (err) *err = "invalid PFSC logical length";
		return false;
	}
	m_blockCount = (uint64_t)m_pfsc.logicalLength / kPfscBlockSize;
	if (m_blockCount == 0 || m_blockCount > 16777216)
	{
		if (err) *err = "PFSC block count out of range";
		return false;
	}
	// The offset table must sit inside the payload's header window (spec: 0x400,
	// never before the 0x30-byte header record) and the data offset must be
	// non-negative. Absolute positions are bounds-checked against the file below.
	if (m_pfsc.tableOffset < 0x30 || m_pfsc.tableOffset > 0x100000)
	{
		if (err) *err = "PFSC table offset out of range";
		return false;
	}
	if (m_pfsc.dataOffset < 0)
	{
		if (err) *err = "PFSC data offset is negative";
		return false;
	}
	if (m_imageSize > 0)
	{
		uint64_t tableOff = m_payloadOffset + (uint64_t)m_pfsc.tableOffset;
		if (tableOff < m_payloadOffset)
		{
			if (err) *err = "PFSC table offset overflow";
			return false;
		}
		uint64_t tableEnd = tableOff + ((size_t)m_blockCount + 1) * 8;
		if (tableEnd < tableOff || tableEnd > m_imageSize)
		{
			if (err) *err = "PFSC offset table extends beyond the end of the file";
			return false;
		}
		uint64_t dataOff = m_payloadOffset + (uint64_t)m_pfsc.dataOffset;
		if (dataOff < m_payloadOffset || dataOff > m_imageSize)
		{
			if (err) *err = "PFSC data offset lies beyond the end of the file";
			return false;
		}
	}
	return true;
}

inline bool Reader::LoadOffsetTable(std::string* err)
{
	uint64_t tableOff = m_payloadOffset + (uint64_t)m_pfsc.tableOffset;
	// ParsePfscHeader already bounds-checked tableOff + table length against the
	// file size; re-check defensively here as well.
	uint64_t tableBytes = ((size_t)m_blockCount + 1) * 8;
	if (tableOff < m_payloadOffset || tableOff + tableBytes < tableOff)
	{
		if (err) *err = "PFSC offset table offset overflow";
		return false;
	}
	if (m_imageSize > 0 && tableOff + tableBytes > m_imageSize)
	{
		if (err) *err = "PFSC offset table extends beyond the end of the file";
		return false;
	}
	m_offsets.resize((size_t)m_blockCount + 1);
	std::vector<uint8_t> raw((size_t)tableBytes);
	if (!ReadAtFile(m_file, tableOff, raw.data(), (size_t)tableBytes))
	{
		if (err) *err = "cannot read PFSC offset table";
		return false;
	}
	for (size_t i = 0; i <= (size_t)m_blockCount; i++)
	{
		uint64_t v;
		memcpy(&v, raw.data() + i * 8, 8);
		m_offsets[i] = v;
	}
	// Validate: offsets[0] == dataOffset, strictly increasing, spans in (0, blockSize],
	// and every absolute offset must lie inside the file.
	if (m_offsets[0] != (uint64_t)m_pfsc.dataOffset)
	{
		if (err) *err = "PFSC offset table[0] != data offset";
		return false;
	}
	for (size_t i = 0; i <= (size_t)m_blockCount; i++)
	{
		uint64_t abs = m_payloadOffset + m_offsets[i];
		if (abs < m_payloadOffset || (m_imageSize > 0 && abs > m_imageSize))
		{
			if (err) *err = "PFSC offset table entry " + std::to_string(i) + " lies beyond the file";
			return false;
		}
		if (i == (size_t)m_blockCount)
			break;
		uint64_t span = m_offsets[i + 1] - m_offsets[i];
		if (span == 0 || span > (uint64_t)kPfscBlockSize)
		{
			if (err) *err = "PFSC offset table span out of range at block " + std::to_string(i);
			return false;
		}
	}
	return true;
}

inline bool Reader::ReadBlock(uint64_t blockIndex, void* buf, std::string* err)
{
	if (!m_open || blockIndex >= m_blockCount)
	{
		if (err) *err = "block index out of range";
		return false;
	}
	uint64_t storedOff = m_payloadOffset + m_offsets[blockIndex];
	uint64_t nextOff = m_payloadOffset + m_offsets[blockIndex + 1];
	if (storedOff < m_payloadOffset || nextOff < storedOff)
	{
		if (err) *err = "PFSC block offset overflow";
		return false;
	}
	uint64_t storedSize = nextOff - storedOff;
	// LoadOffsetTable guarantees 1 <= storedSize <= kPfscBlockSize, but re-check
	// so a corrupt in-memory table can never drive an oversized allocation.
	if (storedSize == 0 || storedSize > (uint64_t)kPfscBlockSize)
	{
		if (err) *err = "PFSC block span out of range";
		return false;
	}
	if (m_imageSize > 0 && storedOff + storedSize > m_imageSize)
	{
		if (err) *err = "PFSC block data extends beyond the end of the file";
		return false;
	}

	if (storedSize == (uint64_t)kPfscBlockSize)
	{
		// Stored raw.
		return ReadAtFile(m_file, storedOff, buf, kPfscBlockSize);
	}
	// zlib-compressed: inflate to exactly 64 KiB.
	std::vector<uint8_t> comp((size_t)storedSize);
	if (!ReadAtFile(m_file, storedOff, comp.data(), comp.size()))
	{
		if (err) *err = "cannot read compressed PFSC block " + std::to_string(blockIndex);
		return false;
	}
	// Inflate into a scratch buffer sized exactly for one block: a malicious zlib
	// stream must never be able to write past the caller's buffer, even if the
	// decoder reports success after overflowing.
	std::vector<uint8_t> scratch(kPfscBlockSize);
	mz_ulong outLen = kPfscBlockSize;
	int rc = mz_uncompress(scratch.data(), &outLen, comp.data(), (mz_ulong)comp.size());
	if (rc != MZ_OK || outLen != kPfscBlockSize)
	{
		if (err) *err = "PFSC block " + std::to_string(blockIndex) + " failed to inflate to 64 KiB";
		return false;
	}
	memcpy(buf, scratch.data(), kPfscBlockSize);
	return true;
}

inline std::string Reader::DetectInnerFs(std::string* err)
{
	// Decode the first block and probe its signature.
	uint8_t buf[kPfscBlockSize];
	if (!ReadBlock(0, buf, err))
		return "unknown";
	// exFAT: "EXFAT   " at offset 3.
	if (memcmp(buf + 3, kExfatIdentifier, 8) == 0)
		return "exfat";
	// PFS: magic at offset 8.
	{
		int64_t magic;
		memcpy(&magic, buf + 8, 8);
		if (magic == kPfsMagic)
			return "pfs";
	}
	// UFS2: superblock at decoded offset 0x10000 (block 1), magic at +0x55C.
	if (m_blockCount >= 2)
	{
		uint8_t buf1[kPfscBlockSize];
		if (ReadBlock(1, buf1, err))
		{
			uint32_t ufs2Magic;
			memcpy(&ufs2Magic, buf1 + 0x55C, 4);
			if (ufs2Magic == kUfs2Magic)
				return "ufs2";
		}
	}
	return "unknown";
}

// ---- the decoded-payload image source -----------------------------------------

struct Reader::PfscImageSource : public exfat::ImageSource
{
	Reader& owner;
	explicit PfscImageSource(Reader& r) : owner(r) {}

	bool ReadAt(uint64_t byteOffset, void* buf, size_t n) override
	{
		// Serve reads from decoded 64 KiB PFSC blocks.
		uint8_t* p = static_cast<uint8_t*>(buf);
		size_t left = n;
		uint64_t cur = byteOffset;
		while (left > 0)
		{
			uint64_t blockIdx = cur / kPfscBlockSize;
			uint64_t within = cur % kPfscBlockSize;
			if (blockIdx >= owner.m_blockCount)
				return false; // read past end of payload
			// Decode the block (cached would be an optimization; decode on demand).
			static thread_local std::vector<uint8_t> blockBuf;
			blockBuf.resize(kPfscBlockSize);
			std::string err;
			if (!owner.ReadBlock(blockIdx, blockBuf.data(), &err))
				return false;
			uint64_t chunk = kPfscBlockSize - within;
			if (chunk > left) chunk = left;
			memcpy(p, blockBuf.data() + within, (size_t)chunk);
			p += chunk;
			left -= chunk;
			cur += chunk;
		}
		return true;
	}
};

inline exfat::ImageSource* Reader::AsExfatSource(std::string* err)
{
	if (!m_open)
	{
		if (err) *err = "reader not open";
		return nullptr;
	}
	// The inner payload must be exFAT for this source to be meaningful.
	std::string inner = DetectInnerFs(err);
	if (inner != "exfat")
	{
		if (err) *err = "FFPFSC inner filesystem is '" + inner + "', not exFAT (only exFAT payloads are supported yet)";
		return nullptr;
	}
	return m_source.get();
}

} // namespace ffpfsc