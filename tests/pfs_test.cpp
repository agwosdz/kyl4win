// Test the outer-PFS walker in src/pfs.h against a real PS5 debug package.
//
// Opens the GTA VI .pkg, opens its OUTER PFS (plaintext seed "PPRPLAIN-NOAUTH!"), and
// verifies the walker finds pfs_image.dat + naps_pkg_layout.dat in uroot with sane sizes.
// This proves the dinodeStartPos / inode-variant / dirent-walk logic without any conversion.
//
// The package path is taken from argv[1] (defaults to the known location on this machine).
#include <cstdio>
#include <string>
#include <vector>

#include "../src/pfs.h"

static int g_pass = 0, g_fail = 0;
static void check(bool cond, const std::string& name)
{
	if (cond) { ++g_pass; printf("  [PASS] %s\n", name.c_str()); }
	else { ++g_fail; printf("  [FAIL] %s\n", name.c_str()); }
}

int main(int argc, char** argv)
{
	std::wstring pkgPath = argc > 1
		? std::wstring(argv[1], argv[1] + strlen(argv[1]))
		: std::wstring(L"M:/MAP_PS5/Grand Theft Auto VI [PPSA38500] [v01.002]/Grand Theft Auto VI [PPSA38500] [v01.002]/Grand Theft Auto VI [PPSA38500] [v01.002].pkg");

	printf("== pfs_test: outer-PFS walk ==\n");
	printf("package: %ls\n", pkgPath.c_str());

	// Open the package file and locate the outer PFS via the FIH header. We reuse pkg::Reader
	// for the FIH/CNT layer, then hand the raw file + pfsOffset to pfs::Reader.
	// For this test we open the PFS directly: the outer PFS starts at pfsOffset (0x10000 for
	// GTA VI) and the superblock is at superblockOffset. We read those from the FIH manually
	// to avoid a pkg.h dependency in this test.
	HANDLE f = CreateFileW(pkgPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
	                       FILE_ATTRIBUTE_NORMAL, nullptr);
	if (f == INVALID_HANDLE_VALUE)
	{
		printf("  [SKIP] cannot open package (Win32 error %lu)\n", GetLastError());
		printf("\n==== %d passed, %d failed ====\n", g_pass, g_fail);
		return g_fail == 0 ? 0 : 1;
	}

	// Read the FIH header (first 0x60 bytes) to get pfsOffset / superblockOffset.
	uint8_t fih[0x60] = {};
	DWORD got = 0;
	if (!ReadFile(f, fih, sizeof(fih), &got, nullptr) || got < 0x60)
	{
		printf("  [SKIP] cannot read FIH header\n");
		CloseHandle(f);
		printf("\n==== %d passed, %d failed ====\n", g_pass, g_fail);
		return g_fail == 0 ? 0 : 1;
	}
	auto rd64 = [&](int off) { int64_t v; memcpy(&v, fih + off, 8); return v; };
	uint64_t pfsOffset = (uint64_t)rd64(0x10);
	uint64_t pfsSize = (uint64_t)rd64(0x18);
	uint64_t sbOffset = (uint64_t)rd64(0x20);
	printf("FIH: pfsOffset=0x%llX pfsSize=0x%llX superblockOffset=0x%llX\n",
	       (unsigned long long)pfsOffset, (unsigned long long)pfsSize, (unsigned long long)sbOffset);

	check(pfsOffset == 0x10000, "pfsOffset is 0x10000");
	check(sbOffset > pfsOffset, "superblockOffset is after pfsOffset");

	// The superblock offset WITHIN the PFS source: the source is backed by the whole file,
	// and the PFS image starts at pfsOffset. The superblock is at superblockOffset (absolute
	// file offset), so within the file-backed source it is simply superblockOffset.
	pfs::FileImageSource src(f);
	pfs::Reader reader;
	std::string err;
	bool opened = reader.OpenSource(src, pfsOffset, sbOffset, /*skipDecryption=*/true, &err);
	if (!opened)
	{
		printf("  [FAIL] OpenSource: %s\n", err.c_str());
		++g_fail;
		CloseHandle(f);
		printf("\n==== %d passed, %d failed ====\n", g_pass, g_fail);
		return 1;
	}
	++g_pass;
	printf("  [PASS] outer PFS opened\n");

	check(reader.header().version == 2, "superblock version == 2");
	check(reader.header().magic == 20130315, "superblock magic == 20130315");
	check(reader.IsPlainSeed(), "outer seed is the plaintext PPRPLAIN-NOAUTH! marker");
	printf("  mode=0x%X blockSize=0x%X dinodeCount=%lld dinodeBlockCount=%lld\n",
	       reader.header().mode, reader.header().blockSize,
	       (long long)reader.header().dinodeCount, (long long)reader.header().dinodeBlockCount);

	// uroot should contain pfs_image.dat and naps_pkg_layout.dat.
	std::vector<pfs::Dirent> entries;
	bool listed = reader.ListDirectory("", entries, &err);
	check(listed, "ListDirectory(uroot) succeeded");
	if (!listed)
	{
		printf("  %s\n", err.c_str());
		CloseHandle(f);
		printf("\n==== %d passed, %d failed ====\n", g_pass, g_fail);
		return 1;
	}
	printf("  uroot entries:\n");
	bool foundImage = false, foundNaps = false;
	uint64_t imageSize = 0;
	for (const auto& d : entries)
	{
		const char* tn = d.type == pfs::kDirentFile ? "FILE" : d.type == pfs::kDirentDirectory ? "DIR" : "?";
		printf("    [%s] %s\n", tn, d.name.c_str());
		if (d.name == "pfs_image.dat") { foundImage = true; }
		if (d.name == "naps_pkg_layout.dat") { foundNaps = true; }
	}
	check(foundImage, "uroot contains pfs_image.dat");
	check(foundNaps, "uroot contains naps_pkg_layout.dat");

	// Resolve pfs_image.dat and check its size is sane (GTA VI: ~220 GB).
	pfs::Node imgFile;
	if (reader.GetFile("pfs_image.dat", &imgFile))
	{
		++g_pass;
		printf("  [PASS] GetFile(pfs_image.dat)\n");
		printf("    size=%llu bytes (%.2f GB) compressedSize=%llu blockSize=%u\n",
		       (unsigned long long)imgFile.size, imgFile.size / 1e9,
		       (unsigned long long)imgFile.compressedSize, imgFile.blockSize);
		imageSize = imgFile.size;
		check(imgFile.size > 1ull << 30, "pfs_image.dat size > 1 GB (real game image)");
	}
	else
	{
		printf("  [FAIL] GetFile(pfs_image.dat): not found\n");
		++g_fail;
	}

	// Resolve naps_pkg_layout.dat and check it is readable.
	pfs::Node napsFile;
	if (reader.GetFile("naps_pkg_layout.dat", &napsFile))
	{
		++g_pass;
		printf("  [PASS] GetFile(naps_pkg_layout.dat)\n");
		printf("    size=%llu bytes (%.2f MB)\n",
		       (unsigned long long)napsFile.size, napsFile.size / 1e6);
		// Read the first 16 bytes (NAPS header) to confirm the file is readable.
		uint8_t head[16] = {};
		if (reader.ReadFile(napsFile, 0, head, sizeof(head)))
		{
			++g_pass;
			printf("  [PASS] ReadFile(naps_pkg_layout.dat, 0, 16)\n");
			printf("    naps header: ");
			for (int i = 0; i < 16; i++) printf("%02x", head[i]);
			printf("\n");
		}
		else
		{
			printf("  [FAIL] ReadFile(naps_pkg_layout.dat) failed\n");
			++g_fail;
		}
	}
	else
	{
		printf("  [FAIL] GetFile(naps_pkg_layout.dat): not found\n");
		++g_fail;
	}

	CloseHandle(f);
	printf("\n==== %d passed, %d failed ====\n", g_pass, g_fail);
	return g_fail == 0 ? 0 : 1;
}