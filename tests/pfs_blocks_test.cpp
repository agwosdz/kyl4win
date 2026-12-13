// Synthetic block-list test for pfs::Reader::ExpandBlockList (the port of Packwright 1.5.1's
// ReadIndirectBlocks fix: walk every indirect level, validate pointers against Ndblock).
//
// Builds a tiny in-memory PFS image (blockSize 0x1000 -> 113 entries per 36-byte signature
// slot) with a four-level indirect tree and verifies:
//   - the full tree is walked in order (direct, single, double, triple, quadruple indirect),
//   - a pointer outside the image is rejected,
//   - a missing level block is rejected,
//   - a negative direct block is rejected,
//   - an over-int32-max block count is rejected.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../src/pfs.h"

static int g_pass = 0, g_fail = 0;
static void check(bool cond, const std::string& name)
{
	if (cond) { ++g_pass; printf("  [PASS] %s\n", name.c_str()); }
	else { ++g_fail; printf("  [FAIL] %s\n", name.c_str()); }
}

// In-memory image source over a byte vector.
class MemSource : public pfs::ImageSource
{
public:
	std::vector<uint8_t> img;
	bool ReadAt(uint64_t off, void* buf, size_t n) override
	{
		if (off + n > img.size()) return false;
		memcpy(buf, img.data() + off, n);
		return true;
	}
};

int main()
{
	printf("== pfs_blocks_test: ExpandBlockList deep tree ==\n");

	constexpr uint32_t kBS = 0x1000;          // PFS block size
	constexpr int kEPB = (int)(kBS / 36);     // 113 signature entries per block
	constexpr int32_t kNDBLOCK = 1000;        // valid block numbers: [0, 1000)

	// Block layout (PFS block numbers):
	//   1 = B0  level-1 data block      (entries: 20+i)
	//   2 = B1  level-1 data block      (entries: 30+i)
	//   3 = B1t level-2 pointer table   (entries -> B1)
	//   4 = B2  level-2 pointer table   (entries -> B1)
	//   5 = B2t level-3 pointer table   (entries -> B2)
	//   6 = B3  level-3 pointer table   (entries -> B2)
	//   7 = B3t level-4 pointer table   (entry 0 -> B3)
	MemSource src;
	src.img.assign(8 * kBS, 0);
	auto putEntry = [&](int block, int idx, int32_t val) {
		uint8_t* p = src.img.data() + (uint64_t)block * kBS + idx * 36 + 32;
		memcpy(p, &val, 4);
	};
	for (int i = 0; i < kEPB; i++)
	{
		putEntry(1, i, 20 + i);   // B0 data
		putEntry(2, i, 30 + i);   // B1 data
		putEntry(3, i, 2);        // B1t -> B1
		putEntry(4, i, 2);        // B2  -> B1
		putEntry(5, i, 4);        // B2t -> B2
		putEntry(6, i, 4);        // B3  -> B2
	}
	putEntry(7, 0, 6);            // B3t[0] -> B3

	pfs::Superblock hdr;
	hdr.blockSize = kBS;
	hdr.ndblock = kNDBLOCK;
	pfs::Reader r;
	r.SetImageForTest(src, 0, hdr);

	// A file consuming all four levels plus one extra block:
	// 12 direct + 113 (L1) + 113*113 (L2) + 113^3 (L3) + 1 (L4).
	pfs::Inode ino;
	ino.blocks = 12 + kEPB + (uint32_t)kEPB * kEPB + (uint32_t)kEPB * kEPB * kEPB + 1;
	for (int i = 0; i < 12; i++) ino.direct[i] = 10 + i;
	ino.indirect[0] = 1; // B0
	ino.indirect[1] = 3; // B1t
	ino.indirect[2] = 5; // B2t
	ino.indirect[3] = 7; // B3t

	std::vector<int32_t> blocks;
	std::string err;
	bool ok = r.ExpandBlockList(ino, blocks, &err);
	check(ok, "four-level expansion succeeds");
	if (!ok) { printf("    err: %s\n", err.c_str()); }
	check(blocks.size() == ino.blocks, "expanded list has exactly blocks.size() entries");

	// Verify the expected sequence.
	bool seqOk = blocks.size() == ino.blocks;
	auto expect = [&](size_t at, int32_t v) { if (seqOk && blocks[at] != v) seqOk = false; };
	for (int i = 0; i < 12; i++) expect(i, 10 + i);                       // direct
	size_t at = 12;
	for (int i = 0; i < kEPB; i++) expect(at + i, 20 + i);                // L1: B0
	at += kEPB;
	for (int j = 0; j < kEPB; j++)
		for (int i = 0; i < kEPB; i++) expect(at + j * kEPB + i, 30 + i); // L2: B1t -> B1
	at += (size_t)kEPB * kEPB;
	for (size_t k = 0; k < (size_t)kEPB * kEPB; k++) expect(at + k, 30 + (int)(k % kEPB)); // L3
	at += (size_t)kEPB * kEPB * kEPB;
	expect(at, 30);                                                       // L4: one block
	check(seqOk, "block sequence matches the four-level tree");

	// Error: pointer outside the image.
	putEntry(1, 5, 5000);
	err.clear();
	ok = r.ExpandBlockList(ino, blocks, &err);
	check(!ok && err.find("outside PFS image") != std::string::npos, "out-of-image pointer rejected");
	putEntry(1, 5, 25); // restore

	// Error: missing level-2 block.
	ino.blocks = 12 + kEPB + 1;
	ino.indirect[1] = 0;
	err.clear();
	ok = r.ExpandBlockList(ino, blocks, &err);
	check(!ok && err.find("missing level-2") != std::string::npos, "missing level block rejected");
	ino.indirect[1] = 3;

	// Error: negative direct block.
	ino.blocks = 12;
	ino.direct[0] = -1;
	err.clear();
	ok = r.ExpandBlockList(ino, blocks, &err);
	check(!ok && err.find("outside PFS image") != std::string::npos, "negative direct block rejected");
	ino.direct[0] = 10;

	// Error: block count over int32 max.
	ino.blocks = 0x80000000u;
	err.clear();
	ok = r.ExpandBlockList(ino, blocks, &err);
	check(!ok && err.find("too many blocks") != std::string::npos, "over-int32-max block count rejected");

	printf("\n==== %d passed, %d failed ====\n", g_pass, g_fail);
	return g_fail == 0 ? 0 : 1;
}