// Probe: can the outer PFS of a debug .pkg be XTS-decrypted? Tries key-derivation and
// tweak-indexing variants and reports which yields a sane root-inode startBlock.
#include "pkg.h"
#include "pkg_crypto.h"
#include "pfs.h"
#include <cstdio>
#include <cstring>
#include <vector>

int main(int argc, char** argv)
{
	if (argc < 2) { fprintf(stderr, "usage: outer_xts_test <pkg>\n"); return 2; }
	std::wstring wp; for(char*p=argv[1];*p;++p) wp.push_back((wchar_t)(unsigned char)*p);
	pkg::Reader r;
	std::string err;
	if (!r.Open(wp, &err)) { fprintf(stderr, "open: %s\n", err.c_str()); return 1; }
	uint64_t pfsOff = r.fih().pfsOffset, sbOff = r.fih().superblockOffset;
	uint64_t blockSize = 65536;
	std::string cid = r.contentId();
	fprintf(stderr, "pfsOff=%llu sbOff=%llu cid=%s\n", (unsigned long long)pfsOff, (unsigned long long)sbOff, cid.c_str());

	// read superblock to get blockSize + seed
	uint8_t sb[0x400]{};
	plat::Handle h = plat::open_ro(wp);
	plat::read_at(h, sb, sizeof(sb), sbOff);
	blockSize = *(const uint32_t*)(sb + 0x20);
	uint8_t seedA[16]{}, seedB[16]{}, seedZ[16]{};
	plat::read_at(h, seedA, sizeof(seedA), sbOff + 0x370);
	plat::read_at(h, seedB, sizeof(seedB), pfsOff + 0x370);
	fprintf(stderr, "blockSize=%u seedA@sb+370=", blockSize);
	for (int i = 0; i < 16; i++) fprintf(stderr, "%02x", seedA[i]);
	fprintf(stderr, " seedB@pfs+370=");
	for (int i = 0; i < 16; i++) fprintf(stderr, "%02x", seedB[i]);
	fprintf(stderr, "\n");

	// dinode table position (positiveIndirect from InodeBlockSig at sb+0x50)
	int posInd = 0;
	for (int i = 0; i < 5; i++) { int64_t b; memcpy(&b, sb + 0x50 + 0x244 + i * 40 + 32, 8); if (b > 0) posInd++; }
	uint64_t dinodeStart = sbOff + blockSize + (uint64_t)blockSize * posInd;
	fprintf(stderr, "posInd=%d dinodeStart=%llu\n", posInd, (unsigned long long)dinodeStart);

	// Scan blocks 0..N: decrypt each under the documented key (sha3+newCrypt, signed metadata
	// tweak) and report zero-count, to locate the dinode table and confirm the key.
	plat::close(h);
	{
		std::array<uint8_t, 32> ekpfs{};
		pkgcrypto::DeriveEkpfs(cid, pkgcrypto::kDefaultDebugPasscode, true, 1, ekpfs);
		pkgcrypto::XtsKeys keys{};
		pkgcrypto::DeriveXtsKeys(ekpfs, seedA, true, keys);
		pkgcrypto::AesXtsDecrypt xts;
		xts.Open(keys.tweakKey.data(), keys.dataKey.data());
		plat::Handle h2 = plat::open_ro(wp);
		std::vector<uint8_t> blk(blockSize);
		uint64_t sbBlock = (sbOff - pfsOff) / blockSize;
		for (uint64_t b = sbBlock - 3; b < sbBlock + 4; ++b)
		{
			uint64_t pos = pfsOff + b * blockSize;
			for (int mode = 0; mode < 2; ++mode)
			{
				plat::read_at(h2, blk.data(), blk.size(), pos);
				uint64_t sn = mode == 0 ? (b | 0x800000000000ull) : b;
				xts.DecryptSector(blk.data(), blk.size(), sn);
				fprintf(stderr, "block %llu %s first16=", (unsigned long long)b, mode ? "plain" : "signed");
				for (int i = 0; i < 16; i++) fprintf(stderr, "%02x", blk[i]);
				fprintf(stderr, "\n");
			}
		}
		plat::close(h2);
	}
	return 0;
}