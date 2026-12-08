// Minimal read-only PFS (Package File System) reader for kyl4conv.
//
// PFS is the filesystem used inside PS5 debug/finalized packages (.pkg). A package's
// "outer" PFS image holds a nested file `pfs_image.dat` (the inner image) plus optional
// metadata; the inner image holds the actual game file tree (uroot: sce_sys/, eboot.bin,
// data...). This reader implements the outer-PFS walk from docs/specs/ps5-pkg-spec.md §5
// and §7, ported faithfully from Packwright's ProsperoPfsReader.cs (GPL-3.0-or-later,
// SvenGDK / LibProsperoPkg — see third_party/Kraken-NOTICE.md for attribution).
//
// Two distinct PFS layouts exist and are kept SEPARATE here:
//   - Outer PFS  = Reader below: superblock -> dinode table -> recursive dirent walk ->
//     file data via block lists (direct + indirect). Inode variant chosen by mode
//     (Signed+Is64Bit -> S64 0x310, Signed -> S32 0x2C8, else D32 0xA8).
//   - Inner PFS  = InnerReader (simplified): always 0xA8 inodes, files carry a direct
//     LogicalOffset (no block list), inode table at superblockOffset + blockSize.
//
// The reader is random-access over an ImageSource (a file on disk, or an XTS-decrypting
// source for encrypted outer images), so a multi-gigabyte image can be walked and streamed
// without unpacking. It is designed to feed kyl4conv's streaming LZ4-HC/KYL4 pipeline.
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

namespace pfs
{

// ---- on-disk constants (from docs/specs/ps5-pkg-spec.md §5) -------------------

constexpr int64_t kMagic = 20130315;        // PFS magic (0x01334A0B)
constexpr int64_t kVersionPs5 = 2;          // PS5 PFS version
constexpr size_t kSeedOffset = 0x370;       // per-image XTS seed offset in the superblock

// Superblock mode flags (ProsperoPfsMode).
constexpr uint16_t kModeSigned = 0x1;
constexpr uint16_t kModeIs64Bit = 0x2;
constexpr uint16_t kModeEncrypted = 0x4;
constexpr uint16_t kModeUnknownAlwaysSet = 0x8;

// Inode mode bits (ProsperoInodeMode) — only the file/dir distinction matters here.
constexpr uint16_t kInodeModeDir = 0x4000;  // 16384
constexpr uint16_t kInodeModeFile = 0x8000; // 32768

// Inode flags (ProsperoInodeFlags).
constexpr uint32_t kInodeFlagCompressed = 0x1;

// Dirent types (ProsperoDirentType).
constexpr int32_t kDirentFile = 2;
constexpr int32_t kDirentDirectory = 3;
constexpr int32_t kDirentDot = 4;
constexpr int32_t kDirentDotDot = 5;

// Inode variant sizes (bytes).
constexpr size_t kDinodeD32Size = 0xA8;
constexpr size_t kDinodeS32Size = 0x2C8;
constexpr size_t kDinodeS64Size = 0x310;

// ---- little-endian readers ----------------------------------------------------

inline uint16_t rd_u16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint32_t)p[1] << 8)); }
inline int16_t rd_i16(const uint8_t* p) { return (int16_t)rd_u16(p); }
inline uint32_t rd_u32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
inline int32_t rd_i32(const uint8_t* p) { return (int32_t)rd_u32(p); }
inline uint64_t rd_u64(const uint8_t* p)
{
	return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32);
}
inline int64_t rd_i64(const uint8_t* p) { return (int64_t)rd_u64(p); }

// ---- abstract image source ----------------------------------------------------
//
// The reader reads the PFS image through an ImageSource so it can be backed by either
// a file on disk (FileImageSource) or a decrypted/streamed image (e.g. an XTS-decrypting
// source for an encrypted outer PFS). Mirrors exfat::ImageSource.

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

// ---- superblock ----------------------------------------------------------------

struct Superblock
{
	int64_t version = 0;
	int64_t magic = 0;
	int64_t id = 0;
	uint8_t fmode = 0, clean = 0, readOnly = 0, rsv = 0;
	uint16_t mode = 0;
	uint16_t unk1 = 0;
	uint32_t blockSize = 0;
	uint32_t nBackup = 0;
	int64_t nBlock = 0;
	int64_t dinodeCount = 0;
	int64_t ndblock = 0;
	int64_t dinodeBlockCount = 0;
	uint8_t seed[16]{};

	// Parse a 0x400-byte superblock buffer. Returns false if version/magic are wrong.
	bool Parse(const uint8_t* buf);
	bool IsSigned() const { return (mode & kModeSigned) != 0; }
	bool Is64Bit() const { return (mode & kModeIs64Bit) != 0; }
	bool IsEncrypted() const { return (mode & kModeEncrypted) != 0; }
};

// ---- dirents -------------------------------------------------------------------

struct Dirent
{
	uint32_t inodeNumber = 0;
	int32_t type = 0;   // kDirentFile / Directory / Dot / DotDot
	int32_t nameLength = 0;
	int32_t entSize = 0;
	std::string name;
};

// Parse one dirent at `p` (must have >= 16 bytes). Returns entSize, or 0 on a zero/invalid
// record. `out` receives the parsed fields.
inline int32_t ParseDirent(const uint8_t* p, size_t avail, Dirent& out)
{
	if (avail < 16)
		return 0;
	out.inodeNumber = rd_u32(p);
	out.type = rd_i32(p + 4);
	out.nameLength = rd_i32(p + 8);
	out.entSize = rd_i32(p + 12);
	if (out.entSize <= 0 || out.entSize > 280 || (size_t)out.entSize > avail)
		return 0;
	out.name.clear();
	if (out.nameLength > 0 && (size_t)out.nameLength <= out.entSize - 16)
		out.name.assign(reinterpret_cast<const char*>(p + 16), (size_t)out.nameLength);
	return out.entSize;
}

// ---- inodes --------------------------------------------------------------------
//
// Three variants, chosen by the superblock mode. All share the leading fields
// (mode, nlink, flags, size, sizeCompressed, ...); the block-pointer arrays differ:
//   D32: 12 direct + 5 indirect plain int32 block numbers.
//   S32: 12 direct + 5 indirect block SIGNATURES (32-byte digest + int32 block).
//   S64: 12 direct + 5 indirect block SIGNATURES (32-byte digest + int64 block).

struct Inode
{
	uint16_t mode = 0;
	uint16_t nlink = 0;
	uint32_t flags = 0;
	int64_t size = 0;
	int64_t sizeCompressed = 0;
	uint32_t blocks = 0;          // number of data blocks
	int32_t startBlock = 0;       // db[0]
	int32_t direct[12]{};         // direct block numbers
	int32_t indirect[5]{};        // indirect block numbers
	bool isDir() const { return (mode & kInodeModeDir) != 0; }
	bool isFile() const { return (mode & kInodeModeFile) != 0; }
	bool isCompressed() const { return (flags & kInodeFlagCompressed) != 0; }
};

// Parse an inode of the given variant size from `p`. Returns false if not enough bytes.
inline bool ParseInode(const uint8_t* p, size_t avail, size_t variantSize, Inode& out)
{
	// Leading fields are common to all variants (offsets from ProsperoInode):
	//   mode u16@0, nlink u16@2, flags u32@4, size i64@8, sizeCompressed i64@0x10,
	//   Time1..4_sec i64@0x18 (4*8), Time1..4_nsec u32@0x38 (4*4), Uid u32@0x48,
	//   Gid u32@0x4c, Unk1 u64@0x50, Unk2 u64@0x58, Blocks u32@0x60.
	if (avail < 0x64)
		return false;
	out.mode = rd_u16(p);
	out.nlink = rd_u16(p + 2);
	out.flags = rd_u32(p + 4);
	out.size = rd_i64(p + 8);
	out.sizeCompressed = rd_i64(p + 0x10);
	out.blocks = rd_u32(p + 0x60);

	if (variantSize == kDinodeD32Size)
	{
		// D32: db[12] int32 @0x64, ib[5] int32 @0x94.
		if (avail < kDinodeD32Size)
			return false;
		for (int i = 0; i < 12; i++) out.direct[i] = rd_i32(p + 0x64 + i * 4);
		for (int i = 0; i < 5; i++) out.indirect[i] = rd_i32(p + 0x94 + i * 4);
	}
	else if (variantSize == kDinodeS32Size)
	{
		// S32: after Blocks (u32@0x60) there is NO padding (reader behavior); db[12] block
		// signatures (32-byte sig + int32 block, stride 36) @0x64, ib[5] @0x64+12*36=0x214.
		if (avail < kDinodeS32Size)
			return false;
		for (int i = 0; i < 12; i++) out.direct[i] = rd_i32(p + 0x64 + i * 36 + 32);
		for (int i = 0; i < 5; i++) out.indirect[i] = rd_i32(p + 0x214 + i * 36 + 32);
	}
	else if (variantSize == kDinodeS64Size)
	{
		// S64: the WRITER inserts 4 bytes of padding after Blocks, but the READER does not
		// skip it (ProsperoDinodeS64.ReadFromStream reads db immediately after Blocks).
		// Port the READER behavior: db[12] signatures (32-byte sig + int64 block, stride 40)
		// @0x64, ib[5] @0x64+12*40=0x244. (This matches Packwright's reader, which is what
		// reads real packages.)
		if (avail < kDinodeS64Size)
			return false;
		for (int i = 0; i < 12; i++) out.direct[i] = (int32_t)rd_i64(p + 0x64 + i * 40 + 32);
		for (int i = 0; i < 5; i++) out.indirect[i] = (int32_t)rd_i64(p + 0x244 + i * 40 + 32);
	}
	else
	{
		return false;
	}
	out.startBlock = out.direct[0];
	return true;
}

// ---- tree nodes ----------------------------------------------------------------
//
// The tree is stored as a FLAT array of nodes with parent/child INDICES, not a nested
// structure. This avoids the lifetime/casting problems of storing Dir children inline
// (a directory child needs its own children vector, which a value-typed Node cannot hold).
// Node 0 is always the superroot (inode 0); the "uroot" child is tracked by index.

struct Node
{
	std::string name;
	uint32_t ino = 0;          // dinode index
	int32_t parent = -1;       // index of the parent node, -1 for the root
	std::vector<int32_t> children; // indices of child nodes
	uint64_t offset = 0;       // file: byte offset of data (startBlock * blockSize)
	uint64_t size = 0;         // logical size
	uint64_t compressedSize = 0;
	uint32_t flags = 0;        // inode flags (compressed bit, etc.)
	uint32_t blockSize = 0;
	std::vector<int32_t> blocks; // file: expanded block list (filled lazily on first read)
	uint32_t blockCount = 0;   // file: total data blocks (from the inode)
	bool isFile = false;
	bool needsBlockList = false; // file: true if non-contiguous (blocks must be expanded on read)
	bool hasBlockList() const { return !blocks.empty(); }
};

// ---- the outer-PFS reader ------------------------------------------------------

class Reader
{
public:
	~Reader() { Close(); }

	// Open a PFS image from a file on disk. Returns false and sets *err on failure.
	bool Open(const std::wstring& path, std::string* err);
	// Open a PFS image from an already-open image source (e.g. an XTS-decrypting source).
	// The source must outlive the Reader. `baseOffset` is the byte offset of the PFS image
	// base WITHIN the source (the PFS "block 0"); all PFS block numbers are relative to this.
	// For a bare PFS file this is 0; for a PS5 package's outer PFS it is the FIH pfsOffset.
	// `superblockByteOffset` is the byte offset of the superblock WITHIN the source (baseOffset
	// for a normal superblock-first PFS; for a PS5 data-first outer PFS the superblock sits
	// near the end, so the caller passes that absolute offset).
	// `skipDecryption` = true means the image is already plaintext (the caller decrypted it
	// up-front), so the reader must NOT re-apply XTS even if mode has the Encrypted flag.
	bool OpenSource(ImageSource& source, uint64_t baseOffset, uint64_t superblockByteOffset, bool skipDecryption, std::string* err);
	void Close();

	bool IsValid() const { return m_open; }
	const Superblock& header() const { return m_hdr; }

	// Enumerate the entries of a directory (by path, "" = uroot). Returns false on error.
	// Each entry's `name`/`type`/`ino` are filled; `entSize`/`nameLength` are synthetic.
	bool ListDirectory(const std::string& path, std::vector<Dirent>& out, std::string* err);

	// Resolve a file by path (relative to uroot). Returns false if not found / not a file.
	// The returned Node is valid while the Reader is alive.
	bool GetFile(const std::string& path, Node* out);

	// Read n bytes from a file node at logical offset `offset`.
	bool ReadFile(const Node& fh, uint64_t offset, void* buf, size_t n);

	// True if the image carries the plaintext "PPRPLAIN-NOAUTH!" seed marker (outer PFS
	// built without passcode encryption).
	bool IsPlainSeed() const;

	// Index of the uroot node (for enumeration from the game root).
	int32_t urootIndex() const { return m_uroot; }
	const std::vector<Node>& nodes() const { return m_nodes; }

	// Diagnostic: access the parsed dinode table (for block-list debugging).
	const std::vector<Inode>& dinodes() const { return m_dinodes; }
	uint32_t dinodeSize() const { return m_dinodeSize; }
	void setDebugRead(bool v) { m_debugRead = v; }

private:
	bool OpenSourceImpl(uint64_t baseOffset, uint64_t superblockByteOffset, bool skipDecryption, std::string* err);
	bool LoadDinodeTable(std::string* err);
	// Recursively build the node tree from dinode `dino`. Returns the new node's index.
	int32_t BuildNode(uint32_t dino, int32_t parent, const std::string& name, std::string* err);
	// Expand a file's block list (direct + indirect + double-indirect) per LoadFile.
	bool ExpandBlockList(const Inode& ino, std::vector<int32_t>& blocks, std::string* err);
	// Resolve a path (relative to uroot) to a node index. Returns -1 if not found.
	int32_t ResolvePath(const std::string& path) const;

	ImageSource* m_source = nullptr;      // active image source (borrowed)
	std::unique_ptr<FileImageSource> m_ownedSource;
	HANDLE m_file = INVALID_HANDLE_VALUE; // owned only when opened from a path
	Superblock m_hdr;
	std::vector<Inode> m_dinodes;
	std::vector<Node> m_nodes;            // flat node array; index 0 = superroot
	int32_t m_uroot = -1;                 // index of the "uroot" node
	uint32_t m_dinodeSize = 0;
	uint64_t m_sbOffset = 0; // byte offset of the superblock within the source
	uint64_t m_baseOffset = 0; // byte offset of the PFS image base within the source (pfsOffset)
	bool m_open = false;
	bool m_debugRead = false;  // diagnostic: log ExpandBlockList failures to stderr

	bool ReadAt(uint64_t byteOffset, void* buf, size_t n);
};

// ---- implementation -----------------------------------------------------------

inline bool Superblock::Parse(const uint8_t* buf)
{
	// Layout from ProsperoPfsHeader.ReadFromStream:
	//   Version i64@0, Magic i64@8, Id i64@0x10, Fmode u8@0x18, Clean u8@0x19,
	//   ReadOnly u8@0x1a, Rsv u8@0x1b, Mode u16@0x1c, Unk1 u16@0x1e,
	//   BlockSize u32@0x20, NBackup u32@0x24, NBlock i64@0x28, DinodeCount i64@0x30,
	//   Ndblock i64@0x38, DinodeBlockCount i64@0x40, [8 bytes zero @0x48],
	//   InodeBlockSig (S64) @0x50, Seed[16] @0x370.
	if (rd_i64(buf) != kVersionPs5 || rd_i64(buf + 8) != kMagic)
		return false;
	version = rd_i64(buf);
	magic = rd_i64(buf + 8);
	id = rd_i64(buf + 0x10);
	fmode = buf[0x18];
	clean = buf[0x19];
	readOnly = buf[0x1a];
	rsv = buf[0x1b];
	mode = rd_u16(buf + 0x1c);
	unk1 = rd_u16(buf + 0x1e);
	blockSize = rd_u32(buf + 0x20);
	nBackup = rd_u32(buf + 0x24);
	nBlock = rd_i64(buf + 0x28);
	dinodeCount = rd_i64(buf + 0x30);
	ndblock = rd_i64(buf + 0x38);
	dinodeBlockCount = rd_i64(buf + 0x40);
	std::memcpy(seed, buf + kSeedOffset, 16);
	return true;
}


inline bool Reader::ReadAt(uint64_t byteOffset, void* buf, size_t n)
{
	if (!m_source)
		return false;
	return m_source->ReadAt(byteOffset, buf, n);
}

inline bool Reader::Open(const std::wstring& path, std::string* err)
{
	Close();
	m_file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
	                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (m_file == INVALID_HANDLE_VALUE)
	{
		if (err) *err = "cannot open package file (Win32 error " + std::to_string(::GetLastError()) + ")";
		return false;
	}
	m_ownedSource = std::make_unique<FileImageSource>(m_file);
	m_source = m_ownedSource.get();
	// A bare PFS image (no FIH wrapper): base and superblock both at offset 0.
	return OpenSourceImpl(0, 0, false, err);
}

inline bool Reader::OpenSource(ImageSource& source, uint64_t baseOffset, uint64_t superblockByteOffset, bool skipDecryption, std::string* err)
{
	Close();
	m_source = &source;
	return OpenSourceImpl(baseOffset, superblockByteOffset, skipDecryption, err);
}

inline void Reader::Close()
{
	m_open = false;
	m_source = nullptr;
	m_ownedSource.reset();
	if (m_file != INVALID_HANDLE_VALUE)
	{
		::CloseHandle(m_file);
		m_file = INVALID_HANDLE_VALUE;
	}
	m_dinodes.clear();
	m_nodes.clear();
	m_uroot = -1;
}

inline bool Reader::OpenSourceImpl(uint64_t baseOffset, uint64_t superblockByteOffset, bool skipDecryption, std::string* err)
{
	m_baseOffset = baseOffset;
	// Read + parse the superblock.
	uint8_t sbBuf[0x400];
	if (!ReadAt(superblockByteOffset, sbBuf, sizeof(sbBuf)))
	{
		if (err) *err = "cannot read PFS superblock";
		return false;
	}
	if (!m_hdr.Parse(sbBuf))
	{
		if (err) *err = "not a PFS image (bad version/magic)";
		return false;
	}
	m_sbOffset = superblockByteOffset;
	if (m_hdr.blockSize < 0x1000 || m_hdr.blockSize > 0x100000)
	{
		if (err) *err = "PFS block size out of range";
		return false;
	}
	if ((m_hdr.blockSize & (m_hdr.blockSize - 1)) != 0)
	{
		if (err) *err = "PFS block size is not a power of two";
		return false;
	}
	if (m_hdr.dinodeCount <= 0 || m_hdr.dinodeCount > 0x7FFFFFFF)
	{
		if (err) *err = "PFS dinode count out of range";
		return false;
	}
	if (m_hdr.dinodeBlockCount <= 0 || m_hdr.dinodeBlockCount > 0x7FFFFFFF)
	{
		if (err) *err = "PFS dinode block count out of range";
		return false;
	}

	// Choose the inode variant (ProsperoPfsReader constructor):
	//   Signed && Is64Bit -> S64 (0x310); Signed && !Is64Bit -> S32 (0x2C8); else D32 (0xA8).
	if (m_hdr.IsSigned())
		m_dinodeSize = m_hdr.Is64Bit() ? kDinodeS64Size : kDinodeS32Size;
	else
		m_dinodeSize = kDinodeD32Size;

	// NOTE: XTS decryption for encrypted outer images is handled by wrapping the ImageSource
	// (XtsImageSource, phase 2) BEFORE calling OpenSource with skipDecryption=true. This reader
	// never applies XTS itself, so `skipDecryption` is effectively always true here; the flag is
	// kept for interface parity with the reference and to document intent.
	(void)skipDecryption;

	if (!LoadDinodeTable(err))
		return false;

	// Build the node tree from inode 0 (the superroot). BuildNode appends the superroot as
	// node 0 (m_nodes was cleared, so the first emplace_back is index 0).
	m_nodes.clear();
	std::string innerErr;
	int32_t rootIdx = BuildNode(0, -1, "", &innerErr);
	if (rootIdx != 0)
	{
		if (err) *err = "superroot build failed (rootIdx=" + std::to_string(rootIdx) + "): " + innerErr;
		return false;
	}
	// Locate "uroot" among the superroot's children.
	m_uroot = -1;
	for (int32_t ci : m_nodes[0].children)
	{
		if (m_nodes[ci].name == "uroot" && !m_nodes[ci].isFile)
		{
			m_uroot = ci;
			break;
		}
	}
	if (m_uroot < 0)
	{
		if (err) *err = "invalid PFS image (no uroot)";
		return false;
	}

	m_open = true;
	return true;
}

inline bool Reader::LoadDinodeTable(std::string* err)
{
	// dinodeStartPos = superblockByteOffset + blockSize + blockSize * count(InodeBlockSig.indirect > 0).
	// The InodeBlockSig is an S64 inode at superblock+0x50; count positive indirect entries.
	// (Block signatures are never checked, so we only need the COUNT of positive indirects.)
	uint8_t sbBuf[0x400];
	// The superblock offset within the source is whatever was passed to OpenSourceImpl; we
	// re-read it here. To avoid storing it, we recompute from the dinode table location: the
	// superblock is at m_sbOffset. We store it during Open. For now, read the InodeBlockSig
	// from the superblock we already parsed — but we didn't keep the buffer. Re-read it.
	// (m_sbOffset is set by the caller via OpenSourceImpl; see below.)
	// For simplicity, re-read the superblock at the stored offset.
	if (!ReadAt(m_sbOffset, sbBuf, sizeof(sbBuf)))
	{
		if (err) *err = "cannot re-read superblock for dinode table location";
		return false;
	}
	int positiveIndirect = 0;
	// InodeBlockSig (S64) at superblock+0x50; ib[5] block ints at 0x50 + 0x244 + i*40 + 32.
	const uint8_t* ibsig = sbBuf + 0x50;
	for (int i = 0; i < 5; i++)
	{
		int64_t blk = rd_i64(ibsig + 0x244 + i * 40 + 32);
		if (blk > 0)
			positiveIndirect++;
	}
	uint64_t dinodeStartPos = m_sbOffset + m_hdr.blockSize + (uint64_t)m_hdr.blockSize * (uint64_t)positiveIndirect;

	m_dinodes.resize((size_t)m_hdr.dinodeCount);
	size_t maxPerSector = m_hdr.blockSize / m_dinodeSize;
	std::vector<uint8_t> sectorBuf(m_hdr.blockSize);
	size_t total = 0;
	for (int64_t i = 0; i < m_hdr.dinodeBlockCount && total < (size_t)m_hdr.dinodeCount; i++)
	{
		uint64_t position = dinodeStartPos + (uint64_t)m_hdr.blockSize * (uint64_t)i;
		if (!ReadAt(position, sectorBuf.data(), sectorBuf.size()))
		{
			if (err) *err = "cannot read dinode block " + std::to_string(i);
			return false;
		}
		for (size_t j = 0; j < maxPerSector && total < (size_t)m_hdr.dinodeCount; j++)
		{
			const uint8_t* p = sectorBuf.data() + j * m_dinodeSize;
			if (!ParseInode(p, sectorBuf.size() - j * m_dinodeSize, m_dinodeSize, m_dinodes[total]))
			{
				if (err) *err = "cannot parse dinode " + std::to_string(total);
				return false;
			}
			total++;
		}
	}
	return true;
}

inline int32_t Reader::BuildNode(uint32_t dino, int32_t parent, const std::string& name, std::string* err)
{
	if (dino >= m_dinodes.size())
	{
		if (err) *err = "dinode index out of range";
		return -1;
	}
	const Inode& ino = m_dinodes[dino];
	int32_t idx = (int32_t)m_nodes.size();
	m_nodes.emplace_back();
	Node& node = m_nodes[idx];
	node.name = name;
	node.ino = dino;
	node.parent = parent;
	node.isFile = ino.isFile();
	node.flags = ino.flags;
	node.blockSize = m_hdr.blockSize;
	node.offset = (uint64_t)ino.startBlock * m_hdr.blockSize;
	node.size = (uint64_t)ino.size;
	node.compressedSize = (uint64_t)ino.sizeCompressed;

	if (parent >= 0 && parent < (int32_t)m_nodes.size())
		m_nodes[parent].children.push_back(idx);

	if (node.isFile)
	{
		// Block lists are expanded LAZILY on first read (see ReadFile), not here. The outer-PFS
		// walk only needs file sizes; expanding a multi-million-block list (e.g. pfs_image.dat)
		// during tree building would be pointless work and a failure point. Record whether the
		// file is non-contiguous so ReadFile knows to expand.
		node.needsBlockList = (ino.blocks > 1 && ino.direct[1] != -1);
		node.blockCount = ino.blocks;
		return idx;
	}

	// Directory: read its dirent blocks.
	uint32_t blocks = ino.blocks;
	if (blocks < 1 || ino.startBlock < 1)
	{
		if (err) *err = "directory inode " + std::to_string(dino) + " is corrupt (startBlock=" + std::to_string(ino.startBlock) + ")";
		return -1;
	}
	std::vector<uint8_t> sectorBuf(m_hdr.blockSize);
	// Collect sub-directories to build after this level (children vector stays stable).
	std::vector<std::pair<uint32_t, std::string>> pendingDirs;
	for (uint32_t b = 0; b < blocks; b++)
	{
		uint64_t blockNum = (uint64_t)ino.startBlock + b;
		uint64_t position = m_baseOffset + (uint64_t)m_hdr.blockSize * blockNum;
		if (!ReadAt(position, sectorBuf.data(), sectorBuf.size()))
		{
			if (err) *err = "cannot read directory block";
			return -1;
		}
		size_t pos = 0;
		while (pos + 16 <= sectorBuf.size())
		{
			Dirent d;
			int32_t entSize = ParseDirent(sectorBuf.data() + pos, sectorBuf.size() - pos, d);
			if (entSize == 0)
				break;
			if (d.type == kDirentFile)
			{
				if (BuildNode(d.inodeNumber, idx, d.name, err) < 0)
					return -1;
			}
			else if (d.type == kDirentDirectory)
			{
				pendingDirs.emplace_back(d.inodeNumber, d.name);
			}
			// Dot / DotDot: skip.
			pos += (size_t)entSize;
		}
	}
	// Build sub-directories (recursive).
	for (auto& [inoNum, dirName] : pendingDirs)
	{
		if (BuildNode(inoNum, idx, dirName, err) < 0)
			return -1;
	}
	return idx;
}

inline int32_t Reader::ResolvePath(const std::string& path) const
{
	if (m_uroot < 0)
		return -1;
	int32_t cur = m_uroot;
	size_t pos = 0;
	std::string clean = path;
	while (!clean.empty() && clean.back() == '/')
		clean.pop_back();
	while (pos < clean.size())
	{
		size_t nxt = clean.find('/', pos);
		std::string seg = (nxt == std::string::npos) ? clean.substr(pos) : clean.substr(pos, nxt - pos);
		pos = (nxt == std::string::npos) ? clean.size() : nxt + 1;
		if (seg.empty() || seg == ".")
			continue;
		if (seg == "..")
			return -1; // parent traversal not tracked
		int32_t next = -1;
		for (int32_t ci : m_nodes[cur].children)
		{
			if (m_nodes[ci].name == seg)
			{
				next = ci;
				break;
			}
		}
		if (next < 0)
			return -1;
		cur = next;
	}
	return cur;
}

inline bool Reader::ExpandBlockList(const Inode& ino, std::vector<int32_t>& blocks, std::string* err)
{
	// Block-list expansion: 12 direct blocks, then a tree of indirect levels. Each indirect block
	// holds block-signature entries: a 32-byte signature followed by an int32 block number (stride
	// 36, block number at +32), so a block holds
	//     entriesPerBlock = blockSize / 36
	// entries (for blockSize 0x10000: 65536/36 = 1820). Verified against GTA VI's pfs_image.dat:
	// the single-indirect block (3362466) and the double-indirect pointer table (3362467) both hold
	// exactly 1820 entries; entry 1820 onward is garbage.
	//
	// Tree shape (GTA VI's 3.3M-block pfs_image.dat): indirect[0] = single indirect (block numbers
	// directly), indirect[1] = double indirect (pointer table -> blocks of block numbers), indirect[2]
	// = triple indirect (pointer table -> double-indirect pointer tables). The reference
	// ProsperoPfsReader.LoadFile only walks two levels, so large files fail there; this handles the
	// full tree.
	//
	// Block numbers are PFS-relative: add the image base (m_baseOffset) to every read.
	uint64_t remaining = ino.blocks;
	blocks.clear();
	blocks.resize((size_t)remaining);
	uint64_t takeDirect = std::min<uint64_t>(remaining, 12);
	for (uint64_t i = 0; i < takeDirect; i++)
		blocks[i] = ino.direct[i];
	uint64_t blockIndexOffset = takeDirect;
	remaining -= takeDirect;

	// Entries per indirect block.
	uint64_t entriesPerBlock = m_hdr.blockSize / 36;

	std::vector<uint8_t> sigBlock(m_hdr.blockSize);

	// Read one int32 entry (block number or pointer) from `tableBlock` at entry index `idx`.
	auto readEntry = [&](int32_t tableBlock, uint64_t idx, int32_t* out) -> bool {
		uint64_t pos = m_baseOffset + (uint64_t)tableBlock * m_hdr.blockSize + idx * 36 + 32;
		if (!ReadAt(pos, sigBlock.data(), 4))
			return false;
		*out = rd_i32(sigBlock.data());
		return true;
	};

	// Single indirect (depth 1): indirect[0] holds block numbers directly.
	if (remaining > 0 && ino.indirect[0] > 0)
	{
		uint64_t n = std::min<uint64_t>(remaining, entriesPerBlock);
		for (uint64_t i = 0; i < n; i++)
		{
			int32_t val = 0;
			if (!readEntry(ino.indirect[0], i, &val))
			{
				if (err) *err = "cannot read single-indirect block index";
				return false;
			}
			blocks[blockIndexOffset + i] = val;
		}
		blockIndexOffset += n;
		remaining -= n;
	}

	// Double indirect (depth 2): indirect[1] is a pointer table holding up to entriesPerBlock
	// pointers; each pointer names a block of block numbers. Bounded by the table capacity — if the
	// table is exhausted but blocks remain, the triple-indirect level takes over.
	if (remaining > 0 && ino.indirect[1] > 0)
	{
		uint64_t dCap = std::min<uint64_t>(remaining, entriesPerBlock);
		for (uint64_t j = 0; j < dCap && remaining > 0; j++)
		{
			int32_t childBlock = 0;
			if (!readEntry(ino.indirect[1], j, &childBlock))
			{
				if (err) *err = "cannot read double-indirect pointer";
				return false;
			}
			uint64_t n = std::min<uint64_t>(remaining, entriesPerBlock);
			for (uint64_t i = 0; i < n; i++)
			{
				int32_t val = 0;
				if (!readEntry(childBlock, i, &val))
				{
					if (err) *err = "cannot read double-indirect block entry";
					return false;
				}
				blocks[blockIndexOffset + i] = val;
			}
			blockIndexOffset += n;
			remaining -= n;
		}
	}

	// Triple indirect (depth 3): indirect[2] is a pointer table holding up to entriesPerBlock
	// pointers; each pointer names a block that is itself a depth-2 pointer table (each of whose
	// entries names a block of block numbers).
	if (remaining > 0 && ino.indirect[2] > 0)
	{
		uint64_t tCap = std::min<uint64_t>(remaining, entriesPerBlock);
		for (uint64_t j = 0; j < tCap && remaining > 0; j++)
		{
			int32_t midTable = 0;
			if (!readEntry(ino.indirect[2], j, &midTable))
			{
				if (err) *err = "cannot read triple-indirect pointer";
				return false;
			}
			// midTable is a depth-2 pointer table: walk its entries, each naming a block of block
			// numbers.
			for (uint64_t k = 0; k < entriesPerBlock && remaining > 0; k++)
			{
				int32_t childBlock = 0;
				if (!readEntry(midTable, k, &childBlock))
				{
					if (err) *err = "cannot read triple-indirect mid pointer";
					return false;
				}
				uint64_t n = std::min<uint64_t>(remaining, entriesPerBlock);
				for (uint64_t i = 0; i < n; i++)
				{
					int32_t val = 0;
					if (!readEntry(childBlock, i, &val))
					{
						if (err) *err = "cannot read triple-indirect block entry";
						return false;
					}
					blocks[blockIndexOffset + i] = val;
				}
				blockIndexOffset += n;
				remaining -= n;
			}
		}
	}

	// NOTE: the reference reader collapses a sequential block list to null (blocks=null) and reads
	// such files contiguously. Here we do NOT collapse: ReadFile chooses the contiguous fast path
	// from Node.needsBlockList (set at tree-build time), not from the expanded list, so clearing the
	// list would leave ReadFile indexing into an empty vector. Keep the expanded list as-is.
	return true;
}

inline bool Reader::ListDirectory(const std::string& path, std::vector<Dirent>& out, std::string* err)
{
	out.clear();
	int32_t dirIdx = (path.empty() || path == "/") ? m_uroot : ResolvePath(path);
	if (dirIdx < 0)
	{
		if (err) *err = "path not found: " + path;
		return false;
	}
	if (m_nodes[dirIdx].isFile)
	{
		if (err) *err = "path component is a file: " + path;
		return false;
	}
	// Emit one dirent per child.
	for (int32_t ci : m_nodes[dirIdx].children)
	{
		const Node& c = m_nodes[ci];
		Dirent d;
		d.inodeNumber = c.ino;
		d.type = c.isFile ? kDirentFile : kDirentDirectory;
		d.name = c.name;
		d.nameLength = (int32_t)c.name.size();
		out.push_back(std::move(d));
	}
	return true;
}

inline bool Reader::GetFile(const std::string& path, Node* out)
{
	int32_t idx = ResolvePath(path);
	if (idx < 0 || !m_nodes[idx].isFile)
		return false;
	*out = m_nodes[idx];
	return true;
}

inline bool Reader::ReadFile(const Node& fh, uint64_t offset, void* buf, size_t n)
{
	if (!m_source || n == 0)
		return (n == 0);
	if (offset >= fh.size)
		return false;
	size_t avail = (size_t)std::min<uint64_t>(n, fh.size - offset);
	uint8_t* p = static_cast<uint8_t*>(buf);
	size_t done = 0;
	if (!fh.needsBlockList)
	{
		// Contiguous: read from offset directly. fh.offset is a PFS block offset (startBlock *
		// blockSize), so add the image base to get the source offset.
		return ReadAt(m_baseOffset + fh.offset + offset, p, avail);
	}
	// Non-contiguous: expand the block list lazily on first read (the Node is const here, so we
	// cast away constness — the block list is derived cache, not semantic state). Block numbers
	// are PFS-relative; add the image base.
	Node& mutableFh = const_cast<Node&>(fh);
	if (mutableFh.blocks.empty())
	{
		// Rebuild the Inode view from the stored dinode index.
		if (mutableFh.ino >= m_dinodes.size())
			return false;
		std::string err;
		if (!ExpandBlockList(m_dinodes[mutableFh.ino], mutableFh.blocks, &err))
		{
			if (m_debugRead) fprintf(stderr, "[pfs] ExpandBlockList failed: %s\n", err.c_str());
			return false;
		}
	}
	uint64_t pos = offset;
	while (done < avail)
	{
		uint64_t chunkIdx = pos / fh.blockSize;
		uint64_t offsetIntoChunk = pos % fh.blockSize;
		if (chunkIdx >= mutableFh.blocks.size())
			return false;
		size_t toRead = (size_t)std::min<uint64_t>(fh.blockSize - offsetIntoChunk, avail - done);
		uint64_t srcOff = m_baseOffset + (uint64_t)mutableFh.blocks[chunkIdx] * fh.blockSize + offsetIntoChunk;
		if (!ReadAt(srcOff, p + done, toRead))
			return false;
		done += toRead;
		pos += toRead;
	}
	return true;
}

inline bool Reader::IsPlainSeed() const
{
	static const char kPlain[] = "PPRPLAIN-NOAUTH!";
	for (int i = 0; i < 16; i++)
		if (m_hdr.seed[i] != (uint8_t)kPlain[i])
			return false;
	return true;
}

// ---- the inner-PFS reader ---------------------------------------------------------
//
// The PS5 package's inner image is a SIMPLIFIED PFS: always 0xA8 inodes, every file carries a
// direct LogicalOffset (no block list — the NAPS layout already placed the bytes), and the inode
// table sits at superblockOffset + blockSize (no indirect-block skip). Port of Packwright's
// InnerFileTree.cs / ProsperoPs5InnerImageReader.ReadFileTree.
//
// The reader walks an ImageSource (typically a pkg_inner::InnerMount over the decoded spans) and
// exposes the file tree below uroot so the packer can enumerate and read game files.

constexpr size_t kInnerInodeSize = 0xA8;

// One inner-PFS inode: mode (dir bit), size, and the file's direct logical offset.
struct InnerInode
{
	uint16_t mode = 0;
	int64_t size = 0;
	int64_t logicalOffset = 0;
	bool isDir() const { return (mode & kInodeModeDir) != 0; }
};

// A regular file inside the inner image: its path, size, and logical offset in the mount.
struct InnerFile
{
	std::string path;
	uint64_t size = 0;
	uint64_t logicalOffset = 0;
};

class InnerReader
{
public:
	~InnerReader() = default;

	// Open the inner PFS from a decoded mount. `superblockOffset` is where the inner superblock
	// sits within the mount (pkg_inner::InnerMount::SuperblockOffset). Reads and validates the
	// superblock, loads the inode table, and walks the tree from the super-root.
	bool Open(ImageSource& mount, uint64_t superblockOffset, std::string* err);

	// All regular files below uroot, in walk order. Empty directories are recorded separately so
	// the tree builder can register them.
	const std::vector<InnerFile>& files() const { return m_files; }
	const std::vector<std::string>& directories() const { return m_directories; }

	// Read n bytes from inner file `f` at logical offset `off` into `buf`.
	bool ReadFile(const InnerFile& f, uint64_t off, void* buf, size_t n);

	uint64_t superblockOffset() const { return m_superblockOffset; }

private:
	void Walk(uint32_t dirInode, const std::string& path, bool underUroot, std::vector<uint8_t>& seen, std::string* err);

	ImageSource* m_mount = nullptr;
	uint64_t m_superblockOffset = 0;
	uint32_t m_blockSize = 0;
	uint32_t m_perBlock = 0;
	std::vector<InnerInode> m_inodes;
	std::vector<InnerFile> m_files;
	std::vector<std::string> m_directories;
};

inline bool InnerReader::Open(ImageSource& mount, uint64_t superblockOffset, std::string* err)
{
	m_mount = &mount;
	m_superblockOffset = superblockOffset;

	// Superblock: a minimal 0x40-byte header (version@0, magic@8, blockSize@0x20, dinodeCount@0x30).
	// The inner image's superblock carries no seed / inode-block-signature region, so the fields are
	// read directly rather than through Superblock::Parse (which expects the full 0x400 layout).
	uint8_t sb[0x40] = {};
	if (!mount.ReadAt(superblockOffset, sb, sizeof(sb)))
	{ if (err) *err = "cannot read inner superblock"; return false; }
	auto rd_i64 = [](const uint8_t* p) { int64_t v = 0; for (int k = 0; k < 8; k++) v |= (int64_t)(uint64_t)p[k] << (8 * k); return v; };
	auto rd_u32 = [](const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); };
	if (rd_i64(sb) != 2 || rd_i64(sb + 8) != 20130315)
	{ if (err) *err = "inner image does not start with a PFS superblock"; return false; }
	m_blockSize = rd_u32(sb + 0x20);
	int64_t inodeCount = rd_i64(sb + 0x30);
	if (m_blockSize == 0 || inodeCount <= 0 || inodeCount > 1000000)
	{ if (err) *err = "inner image has an implausible superblock (block size or inode count)"; return false; }

	// Inode records never straddle a block: each block holds blockSize / 0xA8 of them, then padding.
	m_perBlock = m_blockSize / (uint32_t)kInnerInodeSize;
	if (m_perBlock == 0)
	{ if (err) *err = "inner block size too small for inode table"; return false; }
	uint64_t tableBlocks = ((uint64_t)inodeCount + m_perBlock - 1) / m_perBlock;
	std::vector<uint8_t> table((size_t)(tableBlocks * m_blockSize));
	if (!mount.ReadAt(superblockOffset + m_blockSize, table.data(), table.size()))
	{ if (err) *err = "cannot read inner inode table"; return false; }

	m_inodes.resize((size_t)inodeCount);
	for (int64_t i = 0; i < inodeCount; i++)
	{
		const uint8_t* e = table.data() + (size_t)(i / m_perBlock) * m_blockSize + (size_t)(i % m_perBlock) * kInnerInodeSize;
		InnerInode ino;
		ino.mode = (uint16_t)(e[0] | (e[1] << 8));
		ino.size = 0;
		for (int k = 0; k < 8; k++) ino.size |= (int64_t)(uint64_t)e[8 + k] << (8 * k);
		ino.logicalOffset = 0;
		for (int k = 0; k < 8; k++) ino.logicalOffset |= (int64_t)(uint64_t)e[0x60 + k] << (8 * k);
		m_inodes[(size_t)i] = ino;
	}

	// Walk from inode 0 (the super-root); only content at or below uroot is real package content.
	std::vector<uint8_t> seen((size_t)inodeCount, 0);
	Walk(0, std::string(), false, seen, err);
	return true;
}

inline void InnerReader::Walk(uint32_t dirInode, const std::string& path, bool underUroot,
                              std::vector<uint8_t>& seen, std::string* err)
{
	if (dirInode >= m_inodes.size() || seen[dirInode])
		return;
	seen[dirInode] = 1;
	const InnerInode& dir = m_inodes[dirInode];
	if (!dir.isDir() || dir.size <= 0 || dir.size > 64 * 1024 * 1024)
		return;

	std::vector<uint8_t> listing((size_t)dir.size);
	if (!m_mount->ReadAt((uint64_t)dir.logicalOffset, listing.data(), listing.size()))
		return; // unreadable directory listing: skip

	size_t pos = 0;
	while (pos + 0x10 <= listing.size())
	{
		Dirent d;
		int32_t entSize = ParseDirent(listing.data() + pos, listing.size() - pos, d);
		if (entSize <= 0)
			break;
		pos += (size_t)entSize;

		if (d.name.empty() || d.name == "." || d.name == ".." || d.inodeNumber >= m_inodes.size())
			continue;

		bool childUnderUroot = underUroot || d.name == "uroot";
		std::string childPath;
		if (path.empty())
			childPath = (d.name == "uroot") ? std::string() : d.name;
		else
			childPath = path + "/" + d.name;

		if (d.type == kDirentDirectory)
		{
			if (childUnderUroot && !childPath.empty())
				m_directories.push_back(childPath);
			Walk(d.inodeNumber, childPath, childUnderUroot, seen, err);
		}
		else if (d.type == kDirentFile && underUroot && !childPath.empty())
		{
			InnerFile f;
			f.path = childPath;
			f.size = (uint64_t)m_inodes[d.inodeNumber].size;
			f.logicalOffset = (uint64_t)m_inodes[d.inodeNumber].logicalOffset;
			m_files.push_back(std::move(f));
		}
	}
}

inline bool InnerReader::ReadFile(const InnerFile& f, uint64_t off, void* buf, size_t n)
{
	if (off + n > f.size)
		return false;
	return m_mount->ReadAt(f.logicalOffset + off, buf, n);
}

} // namespace pfs