// Minimal read-only UFS2 reader for kyl4conv (FFPKG images).
//
// Implements the minimal-read path from docs/specs/ufs2-ffpkg-spec.md §7:
//   superblock (0x10000) -> root inode (2) -> recursive dirent walk ->
//   inode + block-pointer resolver (direct/indirect/double/triple).
//
// UFS2 is the stock FreeBSD/NetBSD Fast File System; FFPKG images are bare UFS2
// filesystems carrying a game dump. All on-disk integers are little-endian.
//
// Deliberately SKIPS (not needed to read regular files and directories):
//   - journaling, ACLs, snapshots, soft-dependency journals, external attributes
//   - cylinder-group summary areas, UFS1 (only UFS2 magic accepted)
//
// The reader is random-access: files are read block-by-block through the FFS
// pointer tree, so a multi-gigabyte image streams without unpacking.

#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <windows.h>

namespace ufs2
{

// ---- on-disk constants (from docs/specs/ufs2-ffpkg-spec.md, FreeBSD headers) ---

constexpr uint64_t kSuperblockOffset = 65536; // SBLOCK_UFS2
constexpr uint32_t kSuperblockSize = 8192;    // SBLOCKSIZE
constexpr uint32_t kUfs2Magic = 0x19540119;
constexpr uint32_t kUfs1Magic = 0x00011954;

constexpr uint32_t kRootInode = 2; // UFS_ROOTINO
constexpr uint32_t kInodeSize = 256; // ufs2_dinode
constexpr uint32_t kNDirect = 12;  // UFS_NDADDR
constexpr uint32_t kNIndirect = 3; // UFS_NIADDR

// di_mode type bits
constexpr uint16_t kIFDIR = 0x4000;
constexpr uint16_t kIFREG = 0x8000;
constexpr uint16_t kIFLNK = 0xA000;

// d_type values
constexpr uint8_t kDT_DIR = 4;
constexpr uint8_t kDT_REG = 8;
constexpr uint8_t kDT_LNK = 10;

// ---- little-endian readers ----------------------------------------------------

inline uint16_t rd_u16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint32_t)p[1] << 8)); }
inline uint32_t rd_u32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
inline uint64_t rd_u64(const uint8_t* p)
{
	return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32);
}

// ---- superblock fields we need ------------------------------------------------

struct Superblock
{
	uint32_t iblkno = 0;   // 0x10: inode-block offset within a CG (fragments)
	uint32_t ncg = 0;      // 0x2C: number of cylinder groups
	uint32_t bsize = 0;    // 0x30: block size in bytes
	uint32_t fsize = 0;    // 0x34: fragment size in bytes
	uint32_t frag = 0;     // 0x38: fragments per block
	uint32_t nindir = 0;   // 0x74: pointers per indirect block
	uint32_t inopb = 0;    // 0x78: inodes per block
	uint32_t ipg = 0;      // 0xB8: inodes per cylinder group
	uint32_t fpg = 0;      // 0xBC: fragments per cylinder group
	uint64_t size = 0;     // 0x438: total fragments in filesystem
	uint32_t magic = 0;    // 0x55C
	std::string volname;   // 0x2A8: volume name (title ID on PS5)
};

// ---- directory entry ----------------------------------------------------------

struct DirectoryEntry
{
	std::string name;
	bool isDirectory = false;
	uint64_t size = 0;     // di_size (for files)
	uint32_t inode = 0;    // inode number
};

// ---- a handle to an open file -------------------------------------------------

struct FileHandle
{
	uint64_t size = 0;
	uint32_t inode = 0;
};

// ---- the reader ---------------------------------------------------------------

class Reader
{
public:
	~Reader() { Close(); }

	// Open a UFS2 (FFPKG) image file. Returns false and sets *err on failure.
	bool Open(const std::wstring& path, std::string* err);
	void Close();

	bool IsValid() const { return m_open; }
	const Superblock& sb() const { return m_sb; }

	// Enumerate the entries of a directory (by path, "" or "/" = root). Returns
	// false on error. "." and ".." are not returned.
	bool ListDirectory(const std::string& path, std::vector<DirectoryEntry>& out, std::string* err);

	// Open a file for reading by path. Returns false if not found / error.
	bool OpenFile(const std::string& path, FileHandle* out, std::string* err);

	// Read n bytes from a file handle at logical offset `offset`.
	bool ReadFile(const FileHandle& fh, uint64_t offset, void* buf, size_t n);

	// Total number of files reachable from the root (for progress).
	uint64_t FileCount() const { return m_fileCount; }

private:
	HANDLE m_file = INVALID_HANDLE_VALUE;
	Superblock m_sb;
	bool m_open = false;
	uint64_t m_fileCount = 0;

	// Raw byte I/O at an absolute byte offset in the image.
	bool ReadAt(uint64_t byteOffset, void* buf, size_t n);

	bool ParseSuperblock(std::string* err);
	// Read an inode by number into buf (kInodeSize bytes). Returns false on error.
	bool ReadInode(uint32_t ino, uint8_t* buf, std::string* err);
	// Resolve logical block L of an inode to a fragment number (0 = hole).
	bool ResolveBlock(const uint8_t* inodeBuf, uint64_t L, uint64_t* fragOut, std::string* err);
	// Read one block (bsize bytes) of an inode at logical block L into buf.
	bool ReadInodeBlock(const uint8_t* inodeBuf, uint64_t L, uint8_t* buf, std::string* err);
	// Read a whole file's data (via the pointer tree) into buf at offset.
	bool ReadFileData(const uint8_t* inodeBuf, uint64_t fileSize, uint64_t offset, void* buf, size_t n, std::string* err);
	// List a directory inode's entries.
	bool ListDirectoryInode(uint32_t ino, std::vector<DirectoryEntry>& out, std::string* err);
	// Resolve a path to an inode number + mode. Returns false if not found.
	bool Resolve(const std::string& path, uint32_t* inoOut, uint16_t* modeOut, std::string* err);

	std::vector<uint8_t> m_inodeCache; // scratch for inode reads
};

// ---- implementation -----------------------------------------------------------

inline bool Reader::ReadAt(uint64_t byteOffset, void* buf, size_t n)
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
	if (!ParseSuperblock(err))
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
	m_open = false;
}

inline bool Reader::ParseSuperblock(std::string* err)
{
	std::vector<uint8_t> sb(kSuperblockSize);
	if (!ReadAt(kSuperblockOffset, sb.data(), sb.size()))
	{
		if (err) *err = "cannot read superblock";
		return false;
	}
	m_sb.magic = rd_u32(sb.data() + 0x55C);
	if (m_sb.magic != kUfs2Magic)
	{
		if (err) *err = "not a UFS2 image (magic=0x" + std::to_string(m_sb.magic) + ", expected 0x19540119)";
		return false;
	}
	m_sb.iblkno = rd_u32(sb.data() + 0x10);
	m_sb.ncg = rd_u32(sb.data() + 0x2C);
	m_sb.bsize = rd_u32(sb.data() + 0x30);
	m_sb.fsize = rd_u32(sb.data() + 0x34);
	m_sb.frag = rd_u32(sb.data() + 0x38);
	m_sb.nindir = rd_u32(sb.data() + 0x74);
	m_sb.inopb = rd_u32(sb.data() + 0x78);
	m_sb.ipg = rd_u32(sb.data() + 0xB8);
	m_sb.fpg = rd_u32(sb.data() + 0xBC);
	m_sb.size = rd_u64(sb.data() + 0x438);
	m_sb.volname.assign(reinterpret_cast<const char*>(sb.data() + 0x2A8),
	                    strnlen(reinterpret_cast<const char*>(sb.data() + 0x2A8), 32));

	// Sanity-check geometry.
	if (m_sb.bsize < 4096 || m_sb.bsize > 65536 || (m_sb.bsize & (m_sb.bsize - 1)) != 0)
	{
		if (err) *err = "invalid block size " + std::to_string(m_sb.bsize);
		return false;
	}
	if (m_sb.fsize < 512 || m_sb.fsize > m_sb.bsize || (m_sb.fsize & (m_sb.fsize - 1)) != 0)
	{
		if (err) *err = "invalid fragment size " + std::to_string(m_sb.fsize);
		return false;
	}
	if (m_sb.frag != m_sb.bsize / m_sb.fsize)
	{
		if (err) *err = "fragment count inconsistent with block/fragment size";
		return false;
	}
	if (m_sb.ipg == 0 || m_sb.fpg == 0)
	{
		if (err) *err = "invalid cylinder-group geometry";
		return false;
	}
	return true;
}

inline bool Reader::ReadInode(uint32_t ino, uint8_t* buf, std::string* err)
{
	// Inode number -> cylinder group + index.
	uint64_t cg = ino / m_sb.ipg;
	uint64_t idx = ino % m_sb.ipg;
	// Inode table start of CG (fragments -> bytes): cg * fpg * fsize + iblkno * fsize.
	uint64_t tableStart = cg * m_sb.fpg * (uint64_t)m_sb.fsize + (uint64_t)m_sb.iblkno * m_sb.fsize;
	uint64_t inoOff = tableStart + idx * kInodeSize;
	if (!ReadAt(inoOff, buf, kInodeSize))
	{
		if (err) *err = "cannot read inode " + std::to_string(ino);
		return false;
	}
	return true;
}

inline bool Reader::ResolveBlock(const uint8_t* inodeBuf, uint64_t L, uint64_t* fragOut, std::string* err)
{
	uint32_t P = m_sb.nindir; // pointers per indirect block
	if (L < kNDirect)
	{
		*fragOut = rd_u64(inodeBuf + 0x70 + L * 8);
		return true;
	}
	L -= kNDirect;
	// Single indirect.
	if (L < P)
	{
		uint64_t indFrag = rd_u64(inodeBuf + 0xD0);
		if (indFrag == 0) { *fragOut = 0; return true; } // hole
		std::vector<uint8_t> block(m_sb.bsize);
		if (!ReadAt(indFrag * (uint64_t)m_sb.fsize, block.data(), block.size()))
		{
			if (err) *err = "cannot read single-indirect block";
			return false;
		}
		*fragOut = rd_u64(block.data() + L * 8);
		return true;
	}
	L -= P;
	// Double indirect.
	if (L < (uint64_t)P * P)
	{
		uint64_t dFrag = rd_u64(inodeBuf + 0xD8);
		if (dFrag == 0) { *fragOut = 0; return true; }
		std::vector<uint8_t> block(m_sb.bsize);
		if (!ReadAt(dFrag * (uint64_t)m_sb.fsize, block.data(), block.size()))
		{
			if (err) *err = "cannot read double-indirect block";
			return false;
		}
		uint64_t singleIdx = L / P;
		uint64_t singleFrag = rd_u64(block.data() + singleIdx * 8);
		if (singleFrag == 0) { *fragOut = 0; return true; }
		std::vector<uint8_t> sblock(m_sb.bsize);
		if (!ReadAt(singleFrag * (uint64_t)m_sb.fsize, sblock.data(), sblock.size()))
		{
			if (err) *err = "cannot read single-indirect (double) block";
			return false;
		}
		*fragOut = rd_u64(sblock.data() + (L % P) * 8);
		return true;
	}
	L -= (uint64_t)P * P;
	// Triple indirect.
	if (L < (uint64_t)P * P * P)
	{
		uint64_t tFrag = rd_u64(inodeBuf + 0xE0);
		if (tFrag == 0) { *fragOut = 0; return true; }
		std::vector<uint8_t> block(m_sb.bsize);
		if (!ReadAt(tFrag * (uint64_t)m_sb.fsize, block.data(), block.size()))
		{
			if (err) *err = "cannot read triple-indirect block";
			return false;
		}
		uint64_t doubleIdx = L / ((uint64_t)P * P);
		uint64_t doubleFrag = rd_u64(block.data() + doubleIdx * 8);
		if (doubleFrag == 0) { *fragOut = 0; return true; }
		std::vector<uint8_t> dblock(m_sb.bsize);
		if (!ReadAt(doubleFrag * (uint64_t)m_sb.fsize, dblock.data(), dblock.size()))
		{
			if (err) *err = "cannot read double-indirect (triple) block";
			return false;
		}
		uint64_t singleIdx = (L / P) % P;
		uint64_t singleFrag = rd_u64(dblock.data() + singleIdx * 8);
		if (singleFrag == 0) { *fragOut = 0; return true; }
		std::vector<uint8_t> sblock(m_sb.bsize);
		if (!ReadAt(singleFrag * (uint64_t)m_sb.fsize, sblock.data(), sblock.size()))
		{
			if (err) *err = "cannot read single-indirect (triple) block";
			return false;
		}
		*fragOut = rd_u64(sblock.data() + (L % P) * 8);
		return true;
	}
	if (err) *err = "block index out of range";
	return false;
}

inline bool Reader::ReadInodeBlock(const uint8_t* inodeBuf, uint64_t L, uint8_t* buf, std::string* err)
{
	uint64_t frag = 0;
	if (!ResolveBlock(inodeBuf, L, &frag, err))
		return false;
	if (frag == 0)
	{
		// Hole: reads as zeros.
		memset(buf, 0, m_sb.bsize);
		return true;
	}
	return ReadAt(frag * (uint64_t)m_sb.fsize, buf, m_sb.bsize);
}

inline bool Reader::ReadFileData(const uint8_t* inodeBuf, uint64_t fileSize, uint64_t offset,
                                 void* buf, size_t n, std::string* err)
{
	uint8_t* p = static_cast<uint8_t*>(buf);
	size_t left = n;
	uint64_t cur = offset;
	std::vector<uint8_t> block(m_sb.bsize);
	while (left > 0)
	{
		if (cur >= fileSize)
		{
			// Reading at/past EOF: zero-fill.
			memset(p, 0, left);
			return true;
		}
		uint64_t L = cur / m_sb.bsize;
		uint64_t within = cur % m_sb.bsize;
		if (!ReadInodeBlock(inodeBuf, L, block.data(), err))
			return false;
		uint64_t chunk = m_sb.bsize - within;
		// Truncate the final block to the file size.
		uint64_t fileEnd = fileSize;
		if (within + chunk > fileEnd)
			chunk = fileEnd - within;
		if (chunk > left) chunk = left;
		memcpy(p, block.data() + within, (size_t)chunk);
		p += chunk;
		left -= chunk;
		cur += chunk;
	}
	return true;
}

inline bool Reader::ListDirectoryInode(uint32_t ino, std::vector<DirectoryEntry>& out, std::string* err)
{
	std::vector<uint8_t> inodeBuf(kInodeSize);
	if (!ReadInode(ino, inodeBuf.data(), err))
		return false;
	uint16_t mode = rd_u16(inodeBuf.data() + 0x00);
	if ((mode & 0xF000) != kIFDIR)
	{
		if (err) *err = "inode " + std::to_string(ino) + " is not a directory";
		return false;
	}
	uint64_t fileSize = rd_u64(inodeBuf.data() + 0x10);
	// Walk the directory's data blocks, parsing struct direct records.
	uint64_t off = 0;
	std::vector<uint8_t> block(m_sb.bsize);
	while (off < fileSize)
	{
		uint64_t L = off / m_sb.bsize;
		if (!ReadInodeBlock(inodeBuf.data(), L, block.data(), err))
			return false;
		uint64_t within = off % m_sb.bsize;
		uint64_t avail = m_sb.bsize - within;
		uint64_t pos = 0;
		while (pos + 8 <= avail)
		{
			uint32_t d_ino = rd_u32(block.data() + within + pos);
			uint16_t d_reclen = rd_u16(block.data() + within + pos + 4);
			uint8_t d_type = block.data()[within + pos + 6];
			uint8_t d_namlen = block.data()[within + pos + 7];
			if (d_reclen == 0)
				break; // malformed; stop
			if (d_ino != 0 && d_namlen > 0)
			{
				std::string name(reinterpret_cast<const char*>(block.data() + within + pos + 8), d_namlen);
				if (name != "." && name != "..")
				{
					DirectoryEntry de;
					de.name = std::move(name);
					de.inode = d_ino;
					de.isDirectory = (d_type == kDT_DIR);
					// Read the child inode to get its size (and confirm type).
					std::vector<uint8_t> childInode(kInodeSize);
					if (ReadInode(d_ino, childInode.data(), err))
					{
						uint16_t cmode = rd_u16(childInode.data() + 0x00);
						de.isDirectory = (cmode & 0xF000) == kIFDIR;
						if (!de.isDirectory)
							de.size = rd_u64(childInode.data() + 0x10);
					}
					out.push_back(std::move(de));
				}
			}
			pos += d_reclen;
		}
		off += avail;
	}
	return true;
}

inline bool Reader::ListDirectory(const std::string& path, std::vector<DirectoryEntry>& out, std::string* err)
{
	uint32_t ino = 0;
	uint16_t mode = 0;
	if (!path.empty() && path != "/" && !Resolve(path, &ino, &mode, err))
		return false;
	if (!path.empty() && path != "/" && (mode & 0xF000) != kIFDIR)
	{
		if (err) *err = "path is not a directory: " + path;
		return false;
	}
	uint32_t rootIno = path.empty() || path == "/" ? kRootInode : ino;
	return ListDirectoryInode(rootIno, out, err);
}

inline bool Reader::Resolve(const std::string& path, uint32_t* inoOut, uint16_t* modeOut, std::string* err)
{
	uint32_t curIno = kRootInode;
	std::string comp;
	size_t pos = 0;
	while (pos < path.size())
	{
		size_t slash = path.find_first_of("/\\", pos);
		comp = (slash == std::string::npos) ? path.substr(pos) : path.substr(pos, slash - pos);
		if (!comp.empty() && comp != "." && comp != "..")
		{
			// Search the current directory for comp.
			std::vector<DirectoryEntry> entries;
			if (!ListDirectoryInode(curIno, entries, err))
				return false;
			bool found = false;
			for (auto& e : entries)
			{
				// Case-insensitive ASCII compare.
				if (e.name.size() == comp.size())
				{
					bool eq = true;
					for (size_t k = 0; k < comp.size(); k++)
					{
						char a = e.name[k], b = comp[k];
						if (a >= 'A' && a <= 'Z') a += 32;
						if (b >= 'A' && b <= 'Z') b += 32;
						if (a != b) { eq = false; break; }
					}
					if (eq)
					{
						curIno = e.inode;
						found = true;
						break;
					}
				}
			}
			if (!found)
			{
				if (err) *err = "path component not found: " + comp;
				return false;
			}
		}
		if (slash == std::string::npos)
			break;
		pos = slash + 1;
	}
	// Read the final inode's mode.
	std::vector<uint8_t> inodeBuf(kInodeSize);
	if (!ReadInode(curIno, inodeBuf.data(), err))
		return false;
	*inoOut = curIno;
	*modeOut = rd_u16(inodeBuf.data() + 0x00);
	return true;
}

inline bool Reader::OpenFile(const std::string& path, FileHandle* out, std::string* err)
{
	uint32_t ino = 0;
	uint16_t mode = 0;
	if (!Resolve(path, &ino, &mode, err))
		return false;
	if ((mode & 0xF000) == kIFDIR)
	{
		if (err) *err = "path is a directory, not a file: " + path;
		return false;
	}
	std::vector<uint8_t> inodeBuf(kInodeSize);
	if (!ReadInode(ino, inodeBuf.data(), err))
		return false;
	out->size = rd_u64(inodeBuf.data() + 0x10);
	out->inode = ino;
	return true;
}

inline bool Reader::ReadFile(const FileHandle& fh, uint64_t offset, void* buf, size_t n)
{
	std::vector<uint8_t> inodeBuf(kInodeSize);
	std::string err;
	if (!ReadInode(fh.inode, inodeBuf.data(), &err))
		return false;
	return ReadFileData(inodeBuf.data(), fh.size, offset, buf, n, &err);
}

} // namespace ufs2