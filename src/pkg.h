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
#include "pkg_crypto.h"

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
	uint32_t nameTableOffset = 0; // record[4]: offset into the entry-names table
	uint32_t flags1 = 0;   // record[8]; bit 0x80000000 = encrypted
	uint32_t flags2 = 0;   // record[12]; bits 12..15 = key index
	uint32_t dataOffset = 0; // record[16]: offset from cntOffset
	uint32_t dataSize = 0;        // record[20]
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

	// Read one metadata entry's plaintext bytes (decrypting with `passcode` when protected).
	// Returns false on I/O or decryption failure.
	bool ReadEntryData(const MetadataEntry& e, const std::string& passcode, std::vector<uint8_t>& out);

	// The sce_sys-relative file name a metadata entry is exposed as, or empty when the id
	// has no known name (caller falls back to entry_0xIDID.bin). Mirrors Packwright's
	// PkgEntryTable.FileNameOf.
	static std::string EntryFileName(uint32_t id);

	// True for container-bookkeeping ids that are not title content (skipped on extraction).
	static bool IsSystemEntryId(uint32_t id);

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
		auto be32 = [&](int o) {
			return ((uint32_t)e[o] << 24) | ((uint32_t)e[o + 1] << 16) | ((uint32_t)e[o + 2] << 8) | e[o + 3];
		};
		MetadataEntry me;
		me.id = be32(0);
		me.nameTableOffset = be32(4);
		me.flags1 = be32(8);
		me.flags2 = be32(12);
		me.dataOffset = be32(16);
		me.dataSize = be32(20);
		me.encrypted = (me.flags1 & 0x80000000u) != 0;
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

// ---- metadata entry extraction (mirrors Packwright PkgEntryTable / PkgEntryCipher) -------

inline bool Reader::IsSystemEntryId(uint32_t id)
{
	switch (id)
	{
	case 0x0001: case 0x0010: case 0x0020: case 0x0080: case 0x0100: case 0x0200: case 0x040A:
		return true;
	}
	return false;
}

inline std::string Reader::EntryFileName(uint32_t id)
{
	// sce_sys-relative names, by entry id (LibProsperoPKG table).
	switch (id)
	{
	case 0x0400: return "license.dat";
	case 0x0401: return "license.info";
	case 0x0402: return "nptitle.dat";
	case 0x0403: return "npbind.dat";
	case 0x0404: return "selfinfo.dat";
	case 0x0406: return "imageinfo.dat";
	case 0x0407: return "target-deltainfo.dat";
	case 0x0408: return "origin-deltainfo.dat";
	case 0x0409: return "psreserved.dat";
	case 0x1000: return "param.sfo";
	case 0x1001: return "playgo-chunk.dat";
	case 0x1002: return "playgo-chunk.sha";
	case 0x1003: return "playgo-manifest.xml";
	case 0x1004: return "pronunciation.xml";
	case 0x1005: return "pronunciation.sig";
	case 0x1006: return "pic1.png";
	case 0x1007: return "pubtoolinfo.dat";
	case 0x1008: return "app/playgo-chunk.dat";
	case 0x1009: return "app/playgo-chunk.sha";
	case 0x100A: return "app/playgo-manifest.xml";
	case 0x100B: return "shareparam.json";
	case 0x100C: return "shareoverlayimage.png";
	case 0x100D: return "save_data.png";
	case 0x100E: return "shareprivacyguardimage.png";
	case 0x1200: return "icon0.png";
	case 0x1220: return "pic0.png";
	case 0x1240: return "snd0.at9";
	case 0x1260: return "changeinfo/changeinfo.xml";
	case 0x1280: return "icon0.dds";
	case 0x12A0: return "pic0.dds";
	case 0x12C0: return "pic1.dds";
	case 0x1480: return "trophy2/trophy00.ucp";
	case 0x14A0: return "uds/uds00.ucp";
	case 0x2000: return "param.json";
	case 0x2010: return "playgo-hash-table.dat";
	case 0x2011: return "playgo-ficm.dat";
	case 0x2020: return "uds/npbind.dat";
	case 0x2021: return "trophy2/npbind.dat";
	case 0x2040: return "pic2.png";
	case 0x2060: return "pic2.dds";
	case 0x3000: return "playgo-scenario.json";
	default: break;
	}
	// Numbered variants.
	char buf[64];
	if (id >= 0x1201 && id <= 0x121F) { snprintf(buf, sizeof buf, "icon0_%02u.png", id - 0x1201); return buf; }
	if (id >= 0x1241 && id <= 0x125F) { snprintf(buf, sizeof buf, "pic1_%02u.png", id - 0x1241); return buf; }
	if (id >= 0x1261 && id <= 0x127F) { snprintf(buf, sizeof buf, "changeinfo/changeinfo_%02u.xml", id - 0x1261); return buf; }
	if (id >= 0x1281 && id <= 0x129F) { snprintf(buf, sizeof buf, "icon0_%02u.dds", id - 0x1281); return buf; }
	if (id >= 0x12C1 && id <= 0x12DF) { snprintf(buf, sizeof buf, "pic1_%02u.dds", id - 0x12C1); return buf; }
	return std::string();
}

// AES-128-CBC decrypt (no padding) built on the ECB primitive: P[i] = ECBdec(C[i]) xor C[i-1].
static inline bool AesCbcDecryptNoPad(const uint8_t* key, const uint8_t* iv,
                                      const uint8_t* in, size_t len, std::vector<uint8_t>& out)
{
	if (len == 0 || (len % 16) != 0)
		return false;
	pkgcrypto::AesEcb aes;
	if (!aes.Open(key))
		return false;
	out.resize(len);
	uint8_t prev[16], dec[16];
	memcpy(prev, iv, 16);
	for (size_t o = 0; o < len; o += 16)
	{
		aes.DecryptBlock(in + o, dec);
		for (int i = 0; i < 16; i++)
			out[o + i] = (uint8_t)(dec[i] ^ prev[i]);
		memcpy(prev, in + o, 16);
	}
	return true;
}

inline bool Reader::ReadEntryData(const MetadataEntry& e, const std::string& passcode,
                                  std::vector<uint8_t>& out)
{
	if (passcode.size() != 32 || m_contentId.size() != 36)
		return false;
	size_t stored = (size_t)((e.dataSize + 15) & ~15u);
	std::vector<uint8_t> buf(stored);
	if (!ReadAt(m_fih.cntOffset + e.dataOffset, buf.data(), stored))
		return false;
	if (!e.encrypted)
	{
		out.assign(buf.data(), buf.data() + e.dataSize);
		return true;
	}
	// The 32-byte table row the entry key is bound to: six BE fields then 8 zero bytes.
	uint8_t row[32]{};
	auto put = [&](int o, uint32_t v) {
		row[o] = (uint8_t)(v >> 24); row[o + 1] = (uint8_t)(v >> 16);
		row[o + 2] = (uint8_t)(v >> 8); row[o + 3] = (uint8_t)v;
	};
	put(0, e.id); put(4, e.nameTableOffset); put(8, e.flags1);
	put(12, e.flags2); put(16, e.dataOffset); put(20, e.dataSize);
	uint32_t keyIndex = (e.flags2 >> 12) & 0xF;
	// Publisher profile (SHA3) when an entry-key table of >= 0xB80 bytes is present.
	bool publisher = false;
	for (const auto& x : m_entries)
		if (x.id == 0x0010 && x.dataSize >= 2944) { publisher = true; break; }

	auto knownMagic = [&](const std::vector<uint8_t>& p) -> int {
		// 1 = matches, 0 = mismatch, -1 = no known magic.
		if (e.id == 0x0402)
			return p.size() >= 4 && p[0] == 'N' && p[1] == 'P' && p[2] == 'T' && p[3] == 'D' ? 1 : 0;
		if (e.id == 0x0403 || e.id == 0x2020 || e.id == 0x2021)
			return p.size() >= 4 && p[0] == 0xD2 && p[1] == 0x94 && p[2] == 0xA0 && p[3] == 0x18 ? 1 : 0;
		return -1;
	};

	for (int attempt = 0; attempt < 2; attempt++)
	{
		bool pub = attempt == 0 ? publisher : !publisher;
		std::array<uint8_t, 32> keySeed{};
		if (!pkgcrypto::DeriveEkpfs(m_contentId, passcode, pub, keyIndex, keySeed))
			return false;
		std::vector<uint8_t> material(row, row + 32);
		material.insert(material.end(), keySeed.begin(), keySeed.end());
		std::array<uint8_t, 32> digest{};
		if (pub)
		{
			if (!pkgcrypto::Sha3_256(material.data(), material.size(), digest))
				return false;
		}
		else
		{
			if (!pkgcrypto::Sha256Raw(material.data(), material.size(), digest))
				return false;
		}
		std::vector<uint8_t> plain;
		if (!AesCbcDecryptNoPad(digest.data() + 16, digest.data(), buf.data(), stored, plain))
			return false;
		int km = knownMagic(plain);
		if (km == 0)
			continue; // wrong profile
		out.assign(plain.data(), plain.data() + e.dataSize);
		return true;
	}
	return false;
}

} // namespace pkg