// Windows port of KytyPS5-Native's tools/kyl4conv/ztest.cpp
// Supports:
//   kyl4-ztest <a.zar> <b.zar> [path1 path2 ...]   (compares listed files, or all files if none given)
//   kyl4-ztest --verify-dir <folder> <archive.zar>   (verifies every file on disk matches archive)
//
// Both archives are integrity-verified (SHA-256 footer hash) before comparison, so a
// corrupt archive is reported as such instead of silently producing mismatches.

#include "zarchive/zarchivereader.h"

#include "platform.h"
#include "sha_256.h"

#ifdef _WIN32
#include <windows.h>
#else
typedef wchar_t* LPWSTR;
#define LocalFree(p) ((void)(p))
#endif
#ifdef _WIN32
#include <shellapi.h>
#endif

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include "platform.h"
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace _ZARCHIVE;

static std::string wide_to_utf8(std::wstring_view w)
{
#ifdef _WIN32
	if (w.empty())
		return {};
	int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
	if (len <= 0)
		return {};
	std::string out((size_t)len, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), out.data(), len, nullptr, nullptr);
	return out;
#else
	return plat::w2u8v(w);
#endif
}

// Read a ZArchive's footer and verify its SHA-256 integrity hash, replicating the
// scheme used by ZArchiveWriter: the writer hashes every byte it outputs from offset 0
// (compressed data, padding, offset records, name table, file tree, metadata sections),
// then hashes the serialized footer with integrityHash zeroed and closes. So the
// verified range is [0, fsize - sizeof(Footer)) plus the zeroed-hash footer.
// Returns true if the footer is valid and the hash matches.
static bool verify_archive_integrity(const fs::path& path, Footer& footerOut)
{
	std::ifstream f(path, std::ios::binary | std::ios::ate);
	if (!f.is_open())
		return false;
	uint64_t fsize = (uint64_t)f.tellg();
	if (fsize < sizeof(Footer))
		return false;
	f.seekg((std::streamoff)(fsize - sizeof(Footer)), std::ios::beg);
	Footer f2{};
	f.read(reinterpret_cast<char*>(&f2), sizeof(f2));
	if (!f)
		return false;
	Footer::Deserialize(&f2, &f2);
	if (f2.magic != Footer::kMagic || f2.totalSize != fsize)
		return false;

	Sha_256 sha{};
	uint8_t hash[SIZE_OF_SHA_256_HASH]{};
	sha_256_init(&sha, hash);

	// Hash everything before the footer.
	uint64_t footerOff = fsize - sizeof(Footer);
	std::vector<uint8_t> chunk(std::min<uint64_t>(footerOff, 16u * 1024u * 1024u));
	for (uint64_t off = 0; off < footerOff; off += chunk.size())
	{
		size_t n = (size_t)std::min<uint64_t>(chunk.size(), footerOff - off);
		f.seekg((std::streamoff)off, std::ios::beg);
		f.read(reinterpret_cast<char*>(chunk.data()), (std::streamsize)n);
		if (f.gcount() != (std::streamsize)n)
			return false;
		sha_256_write(&sha, chunk.data(), n);
	}

	// Hash footer with zeroed integrity hash.
	Footer fz = f2;
	memset(fz.integrityHash, 0, sizeof(fz.integrityHash));
	Footer tmp{};
	Footer::Serialize(&fz, &tmp);
	sha_256_write(&sha, &tmp, sizeof(tmp));
	sha_256_close(&sha);

	if (memcmp(hash, f2.integrityHash, sizeof(hash)) != 0)
		return false;

	footerOut = f2;
	return true;
}

static uint64_t fnv1a_update(uint64_t x, const uint8_t* data, size_t n)
{
	for (size_t i = 0; i < n; i++)
		x = (x ^ data[i]) * 1099511628211ull;
	return x;
}

static uint64_t sum_zar(ZArchiveReader* r, const char* p, uint64_t& size, bool& ok)
{
	auto h = r->LookUp(p, true, false);
	if (h == ZARCHIVE_INVALID_NODE)
	{
		size = ~0ull;
		ok = false;
		return 0;
	}
	size = r->GetFileSize(h);
	std::vector<uint8_t> b(1 << 20);
	uint64_t x = 14695981039346656037ull;
	uint64_t off = 0;
	while (off < size)
	{
		uint64_t n = r->ReadFromFile(h, off, b.size(), b.data());
		if (!n)
			break;
		x = fnv1a_update(x, b.data(), (size_t)n);
		off += n;
	}
	ok = (off == size);
	return x;
}

static uint64_t sum_disk(const fs::path& p, uint64_t& size, bool& ok)
{
	std::ifstream f(p, std::ios::binary);
	if (!f.is_open())
	{
		size = ~0ull;
		ok = false;
		return 0;
	}
	std::vector<uint8_t> b(1 << 20);
	uint64_t x = 14695981039346656037ull;
	size = 0;
	while (true)
	{
		f.read(reinterpret_cast<char*>(b.data()), (std::streamsize)b.size());
		std::streamsize n = f.gcount();
		if (n <= 0)
			break;
		x = fnv1a_update(x, b.data(), (size_t)n);
		size += (uint64_t)n;
	}
	ok = !f.bad();
	return x;
}

static void collect_zar_files(ZArchiveReader* r, ZArchiveNodeHandle dir, const std::string& prefix, std::vector<std::string>& out)
{
	uint32_t cnt = r->GetDirEntryCount(dir);
	for (uint32_t i = 0; i < cnt; i++)
	{
		ZArchiveReader::DirEntry e{};
		if (!r->GetDirEntry(dir, i, e))
			continue;
		std::string full = prefix.empty() ? std::string(e.name) : (prefix + "/" + std::string(e.name));
		if (e.isDirectory)
		{
			ZArchiveNodeHandle sub = r->LookUp(full, false, true);
			if (sub != ZARCHIVE_INVALID_NODE)
				collect_zar_files(r, sub, full, out);
		}
		else if (e.isFile)
		{
			out.push_back(full);
		}
	}
}

int main(int argc, char** argv)
{
#ifdef _WIN32
	SetConsoleOutputCP(CP_UTF8);
	int wargc = 0;
	LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
	if (!wargv)
		return 1;
#else
	std::vector<std::wstring> wargvV;
	for (int i = 1; i < argc; ++i)
		wargvV.push_back(plat::u82w(argv[i]));
	std::vector<const wchar_t*> wargvP;
	for (const std::wstring& w : wargvV)
		wargvP.push_back(w.c_str());
	LPWSTR* wargv = wargvP.empty() ? nullptr : const_cast<LPWSTR*>(wargvP.data());
	int wargc = (int)wargvV.size();
#endif
	if (wargc < 3)
	{
		fprintf(stderr, "usage:\n  kyl4-ztest <a.zar> <b.zar> [file1 ...]\n  kyl4-ztest --verify-dir <folder> <archive.zar>\n");
#ifdef _WIN32
		LocalFree(wargv);
#endif
		return 2;
	}

	if (wcscmp(wargv[1], L"--verify-dir") == 0)
	{
		if (wargc < 4)
		{
			fprintf(stderr, "usage: kyl4-ztest --verify-dir <folder> <archive.zar>\n");
			LocalFree(wargv);
			return 2;
		}
		fs::path dir(wargv[2]);
		fs::path zarPath(wargv[3]);
		LocalFree(wargv);

		Footer footer{};
		if (!verify_archive_integrity(zarPath, footer))
		{
			printf("integrity check failed or invalid archive: %s\n", wide_to_utf8(zarPath.wstring()).c_str());
			return 1;
		}

		ZArchiveReader* r = ZArchiveReader::OpenFromFile(zarPath);
		if (!r)
		{
			printf("open failed: %s\n", wide_to_utf8(zarPath.wstring()).c_str());
			return 1;
		}
		ZArchiveNodeHandle root = r->LookUp("", false, true);
		std::vector<std::string> zarFiles;
		collect_zar_files(r, root, "", zarFiles);

		int bad = 0;
		size_t diskCount = 0;
		size_t scanSkips = 0;
		std::error_code ec;
		for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
		     it != fs::recursive_directory_iterator(); it.increment(ec))
		{
			if (ec)
			{
				// skip_permission_denied is set: errors mean "skip this entry".
				scanSkips++;
				continue;
			}
			if (it->is_symlink() || !it->is_regular_file())
				continue;
			diskCount++;
			fs::path rel = fs::relative(it->path(), dir, ec);
			if (ec)
			{
				fprintf(stderr, "relative path error: %s\n", ec.message().c_str());
				delete r;
				return 1;
			}
			auto u8 = rel.generic_u8string();
			std::string relStr(reinterpret_cast<const char*>(u8.data()), u8.size());
			uint64_t sd = 0, sz = 0;
			bool okd = false, okz = false;
			uint64_t hd = sum_disk(it->path(), sd, okd);
			uint64_t hz = sum_zar(r, relStr.c_str(), sz, okz);
			bool match = okd && okz && sd == sz && hd == hz;
			if (!match)
			{
				const char* reason = !okz ? "missing-or-unreadable-in-archive"
				                     : (!okd ? "disk-read-error"
				                             : (sd != sz ? "size-mismatch" : "hash-mismatch"));
				printf("%-60s %12llu %016llx %016llx MISMATCH (%s)\n",
				       relStr.c_str(), (unsigned long long)sd, (unsigned long long)hd, (unsigned long long)hz, reason);
				bad++;
			}
		}
		if (scanSkips > 0)
			fprintf(stderr, "note: skipped %zu inaccessible entries during scan\n", scanSkips);
		if (diskCount != zarFiles.size())
		{
			printf("file count mismatch: disk=%zu archive=%zu\n", diskCount, zarFiles.size());
			bad++;
		}
		if (bad == 0)
			printf("ALL %zu FILES OK\n", diskCount);
		delete r;
		return bad ? 1 : 0;
	}

	fs::path pathA(wargv[1]);
	fs::path pathB(wargv[2]);
	std::vector<std::string> files;
	for (int i = 3; i < wargc; i++)
		files.push_back(wide_to_utf8(wargv[i]));
	LocalFree(wargv);

	Footer fa{}, fb{};
	bool okA = verify_archive_integrity(pathA, fa);
	bool okB = verify_archive_integrity(pathB, fb);
	if (!okA || !okB)
	{
		printf("integrity check failed: %s%s%s\n",
		       okA ? "" : wide_to_utf8(pathA.wstring()).c_str(),
		       (okA && !okB) ? " and " : "",
		       okB ? "" : wide_to_utf8(pathB.wstring()).c_str());
		return 1;
	}

	ZArchiveReader* a = ZArchiveReader::OpenFromFile(pathA);
	ZArchiveReader* b = ZArchiveReader::OpenFromFile(pathB);
	if (!a || !b)
	{
		printf("open failed: %s%s%s\n", a ? "" : wide_to_utf8(pathA.wstring()).c_str(),
		       (a && !b) ? " and " : "",
		       b ? "" : wide_to_utf8(pathB.wstring()).c_str());
		delete a;
		delete b;
		return 1;
	}

	if (files.empty())
	{
		ZArchiveNodeHandle ra = a->LookUp("", false, true);
		ZArchiveNodeHandle rb = b->LookUp("", false, true);
		std::vector<std::string> fb2;
		collect_zar_files(a, ra, "", files);
		collect_zar_files(b, rb, "", fb2);
		if (files.size() != fb2.size())
		{
			printf("file count mismatch: a=%zu b=%zu\n", files.size(), fb2.size());
			delete a;
			delete b;
			return 1;
		}
	}

	int bad = 0;
	for (const auto& f : files)
	{
		uint64_t sa = 0, sb = 0;
		bool oka = false, okb = false;
		uint64_t ha = sum_zar(a, f.c_str(), sa, oka);
		uint64_t hb = sum_zar(b, f.c_str(), sb, okb);
		bool ok = oka && okb && sa == sb && ha == hb;
		if (!ok || files.size() <= 32)
		{
			printf("%-60s %12llu %016llx %016llx %s\n",
			       f.c_str(), (unsigned long long)sa, (unsigned long long)ha, (unsigned long long)hb,
			       ok ? "OK" : "MISMATCH");
		}
		if (!ok)
			bad++;
	}
	if (bad == 0 && files.size() > 32)
		printf("ALL %zu FILES OK\n", files.size());

	delete a;
	delete b;
	return bad ? 1 : 0;
}