// Minimal read-only PS5 debug-package (.pkg / FPKG) structure reader for kyl4conv.
//
// Implements the structure/metadata layer from docs/specs/ps5-pkg-spec.md:
//   FIH header (container type, debug/retail, format version, PFS/CNT offsets)
//   -> CNT metadata container (entry count, content-id, entry table)
//   -> metadata entry enumeration (well-known IDs: param.json, entry-names, ...).
//
// SCOPE (important): this reader handles the CONTAINER STRUCTURE and METADATA.
// It does NOT decrypt or extract game content:
//   - The outer PFS image is XTS-encrypted (debug packages); decrypting it needs
//     the EKPFS key ladder (SHA3-256 from content-id + passcode) and AES-XTS.
//   - The inner image may be PFSC (zlib) or Oodle Kraken compressed; Kraken needs
//     the ooz decoder (GPL-3.0).
//   Both are deferred until validated against a real game-dump package. This reader
//   therefore reports the package's structure and metadata entries, and whether it
//   carries extractable game content.
//
// Retail packages (signed byte 0x80) are recognized but refused: their contents are
// encrypted with a console-provisioned key that is not available.
//
// All FIH/CNT header integers are little-endian; CNT entry-table ids are big-endian.

#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "platform.h"

namespace pkg
{

// ---- container magics (offset 0) ----------------------------------------------

constexpr uint8_t kFihMagic[4] = {0x7F, 'F', 'I', 'H'}; // finalized image
constexpr uint8_t kLihMagic[4] = {0x7F, 'L', 'I', 'H'}; // debug patch
constexpr uint8_t kCntMagic[4] = {0x7F, 'C', 'N', 'T'}; // metadata-only container

// ---- FIH header fields (little-endian) ----------------------------------------

struct FihHeader
{
	uint8_t magic[4]{};
	uint8_t signedFlag = 0;   // byte 5: 0x00 = debug, 0x80 = retail
	uint8_t formatVersion = 0; // byte 6: must be 3
	uint64_t pfsOffset = 0;   // 0x10
	uint64_t pfsSize = 0;     // 0x18
	uint64_t superblockOffset = 0; // 0x20: absolute file offset of the OUTER-PFS superblock
	                               // (plaintext PFS block 0; the seed for the XTS key ladder
	                               //  lives at superblockOffset + 0x370). This is NOT pfsOffset:
	                               //  the region at pfsOffset is the encrypted outer image.
	uint64_t cntOffset = 0;   // 0x58 (embedded CNT)
	bool isRetail() const { return signedFlag == 0x80; }
	bool isDebug() const { return signedFlag == 0x00; }
};

// ---- a CNT metadata entry -----------------------------------------------------

struct MetadataEntry
{
	uint32_t id = 0;       // big-endian entry id (e.g. 0x2000 = param.json)
	uint32_t dataOffset = 0;
	uint32_t dataSize = 0;
	bool encrypted = false; // flags1 bit 0x80000000
};

// ---- the reader ---------------------------------------------------------------

class Reader
{
public:
	~Reader() { Close(); }

	// Open a .pkg file. Returns false and sets *err on failure (including retail).
	bool Open(const std::wstring& path, std::string* err);
	void Close();

	bool IsValid() const { return m_open; }
	const FihHeader& fih() const { return m_fih; }

	// Content ID from the CNT (36 bytes, NUL-padded ASCII), or empty.
	const std::string& contentId() const { return m_contentId; }

	// Metadata entries from the CNT entry table.
	const std::vector<MetadataEntry>& entries() const { return m_entries; }

	// True if the CNT lists any entry that looks like game content (a file entry
	// beyond the well-known metadata ids). For metadata-only packages this is false.
	bool HasGameContent() const { return m_hasGameContent; }
	uint64_t cntOffset() const { return m_fih.cntOffset; }

	// Human-readable container type: "FIH" / "LIH" / "CNT" / "unknown".
	std::string ContainerType() const;

private:
	plat::Handle m_file = plat::kInvalid;
	FihHeader m_fih;
	std::string m_contentId;
	std::vector<MetadataEntry> m_entries;
	bool m_hasGameContent = false;
	bool m_open = false;

	bool ReadAt(uint64_t byteOffset, void* buf, size_t n);
	bool ParseFih(std::string* err);
	bool ParseCnt(std::string* err);
};

// ---- implementation -----------------------------------------------------------

inline bool Reader::ReadAt(uint64_t byteOffset, void* buf, size_t n)
{
	if (m_file == plat::kInvalid)
		return false;
	return plat::read_at(m_file, buf, n, byteOffset);
}

inline bool Reader::Open(const std::wstring& path, std::string* err)
{
	Close();
	m_file = plat::open_ro(path);
	if (m_file == plat::kInvalid)
	{
		if (err)
			*err = "cannot open package file (Win32 error " + std::to_string(plat::last_error()) + ")";
		return false;
	}
	if (!ParseFih(err))
	{
		Close();
		return false;
	}
	// Retail packages are refused: contents encrypted with an unavailable key.
	if (m_fih.isRetail())
	{
		if (err) *err = "retail package: contents are encrypted with a key that is not available";
		Close();
		return false;
	}
	if (!ParseCnt(err))
	{
		// A missing/unparsable CNT is not fatal for structure reporting, but note it.
		if (err) *err = "cannot parse CNT metadata container: " + *err;
		// Continue opened so ContainerType()/fih() still work.
	}
	m_open = true;
	return true;
}

inline void Reader::Close()
{
	if (m_file != plat::kInvalid)
		plat::close(m_file);
	m_file = plat::kInvalid;
	m_open = false;
	m_entries.clear();
	m_contentId.clear();
}

inline bool Reader::ParseFih(std::string* err)
{
	uint8_t hdr[0x60];
	if (!ReadAt(0, hdr, sizeof(hdr)))
	{
		if (err) *err = "cannot read FIH header";
		return false;
	}
	memcpy(m_fih.magic, hdr, 4);
	if (memcmp(hdr, kFihMagic, 4) != 0 && memcmp(hdr, kLihMagic, 4) != 0)
	{
		if (err) *err = "not a PS5 package (bad container magic)";
		return false;
	}
	m_fih.signedFlag = hdr[5];
	m_fih.formatVersion = hdr[6];
	auto rd64 = [&](int off) { uint64_t v; memcpy(&v, hdr + off, 8); return v; };
	m_fih.pfsOffset = rd64(0x10);
	m_fih.pfsSize = rd64(0x18);
	m_fih.superblockOffset = rd64(0x20);
	m_fih.cntOffset = rd64(0x58);

	if (m_fih.formatVersion != 3 && m_fih.formatVersion != 1)
	{
		if (err) *err = "unsupported package format version " + std::to_string(m_fih.formatVersion);
		return false;
	}
	// Version-1 LIH containers nest a version-3 FIH at u32@0x10; follow the chain
	// and adopt the inner header's offsets.
	if (m_fih.formatVersion == 1)
	{
		uint32_t inner = 0;
		memcpy(&inner, hdr + 0x10, 4);
		uint8_t ih[64]{};
		if (!ReadAt(inner, ih, sizeof(ih)))
		{
			if (err) *err = "version-1 container: cannot read nested FIH";
			return false;
		}
		m_fih.formatVersion = ih[6];
		auto rd64i = [&](int off) { uint64_t v; memcpy(&v, ih + off, 8); return v; };
		m_fih.pfsOffset = rd64i(0x10);
		m_fih.pfsSize = rd64i(0x18);
		m_fih.superblockOffset = rd64i(0x20);
		m_fih.cntOffset = rd64i(0x58);
	}
	return true;
}

inline bool Reader::ParseCnt(std::string* err)
{
	// The embedded CNT sits at cntOffset; verify its magic. Version-1 containers
	// carry no CNT at all — treat a zero offset as "no metadata", not an error.
	if (m_fih.cntOffset == 0)
		return true;
	uint8_t magic[4];
	if (!ReadAt(m_fih.cntOffset, magic, sizeof(magic)))
	{
		if (err) *err = "cannot read CNT magic";
		return false;
	}
	if (memcmp(magic, kCntMagic, 4) != 0)
	{
		if (err) *err = "CNT magic mismatch at offset " + std::to_string(m_fih.cntOffset);
		return false;
	}
	// CNT header: entry count @0x10 (BE), entry-table offset @0x18 (BE),
	// content-id @0x40 (up to 48 bytes, NUL-padded). Read the first 0x70 bytes.
	uint8_t hdr[0x70];
	if (!ReadAt(m_fih.cntOffset, hdr, sizeof(hdr)))
	{
		if (err) *err = "cannot read CNT header";
		return false;
	}
	auto rd32be = [&](int off) {
		return ((uint32_t)hdr[off] << 24) | ((uint32_t)hdr[off + 1] << 16) |
		       ((uint32_t)hdr[off + 2] << 8) | (uint32_t)hdr[off + 3];
	};
	uint32_t entryCount = rd32be(0x10);
	uint32_t entryTableOff = rd32be(0x18);
	// Content ID: read up to 48 bytes from 0x40, stop at the first NUL.
	{
		const uint8_t* cid = hdr + 0x40;
		size_t len = 0;
		while (len < 48 && cid[len] != '\0')
			len++;
		m_contentId.assign(reinterpret_cast<const char*>(cid), len);
	}

	if (entryCount == 0 || entryCount > 100000)
	{
		if (err) *err = "implausible CNT entry count " + std::to_string(entryCount);
		return false;
	}

	// Read the entry table: fixed 0x20-byte records (big-endian id).
	std::vector<uint8_t> table((size_t)entryCount * 0x20);
	if (!ReadAt(m_fih.cntOffset + entryTableOff, table.data(), table.size()))
	{
		if (err) *err = "cannot read CNT entry table";
		return false;
	}
	m_entries.clear();
	m_hasGameContent = false;
	for (uint32_t i = 0; i < entryCount; i++)
	{
		const uint8_t* e = table.data() + (size_t)i * 0x20;
		MetadataEntry me;
		me.id = ((uint32_t)e[0] << 24) | ((uint32_t)e[1] << 16) | ((uint32_t)e[2] << 8) | e[3];
		uint32_t flags1 = ((uint32_t)e[8] << 24) | ((uint32_t)e[9] << 16) | ((uint32_t)e[10] << 8) | e[11];
		me.encrypted = (flags1 & 0x80000000u) != 0;
		me.dataOffset = ((uint32_t)e[20] << 24) | ((uint32_t)e[21] << 16) | ((uint32_t)e[22] << 8) | e[23];
		me.dataSize = ((uint32_t)e[24] << 24) | ((uint32_t)e[25] << 16) | ((uint32_t)e[26] << 8) | e[27];
		m_entries.push_back(me);
		// Well-known metadata ids are not game content. Anything else with a data
		// size is treated as potential game content.
		bool isMetadataId = (me.id <= 0x040a); // metadata id range per the spec
		if (!isMetadataId && me.dataSize > 0)
			m_hasGameContent = true;
	}
	return true;
}

inline std::string Reader::ContainerType() const
{
	if (memcmp(m_fih.magic, kFihMagic, 4) == 0) return "FIH";
	if (memcmp(m_fih.magic, kLihMagic, 4) == 0) return "LIH";
	return "unknown";
}

} // namespace pkg