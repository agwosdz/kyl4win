// Windows port of KytyPS5-Native's tools/kyl4conv/ztest.cpp
// Supports:
//   kyl4-ztest <a.zar> <b.zar> [path1 path2 ...]   (compares listed files, or all files if none given)
//   kyl4-ztest --verify-dir <folder> <archive.zar>   (verifies every file on disk matches archive)

#include "zarchive/zarchivereader.h"

#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static std::string wide_to_utf8(std::wstring_view w)
{
	if (w.empty())
		return {};
	int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
	if (len <= 0)
		return {};
	std::string out((size_t)len, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), out.data(), len, nullptr, nullptr);
	return out;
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

int main()
{
	SetConsoleOutputCP(CP_UTF8);
	int wargc = 0;
	LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
	if (!wargv)
		return 1;
	if (wargc < 3)
	{
		fprintf(stderr, "usage:\n  kyl4-ztest <a.zar> <b.zar> [file1 ...]\n  kyl4-ztest --verify-dir <folder> <archive.zar>\n");
		LocalFree(wargv);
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
		std::error_code ec;
		for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
		     it != fs::recursive_directory_iterator(); it.increment(ec))
		{
			if (it->is_symlink() || !it->is_regular_file())
				continue;
			diskCount++;
			fs::path rel = fs::relative(it->path(), dir, ec);
			auto u8 = rel.generic_u8string();
			std::string relStr(reinterpret_cast<const char*>(u8.data()), u8.size());
			uint64_t sd = 0, sz = 0;
			bool okd = false, okz = false;
			uint64_t hd = sum_disk(it->path(), sd, okd);
			uint64_t hz = sum_zar(r, relStr.c_str(), sz, okz);
			bool match = okd && okz && sd == sz && hd == hz;
			if (!match)
			{
				printf("%-60s %12llu %016llx %016llx MISMATCH\n",
				       relStr.c_str(), (unsigned long long)sd, (unsigned long long)hd, (unsigned long long)hz);
				bad++;
			}
		}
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

	ZArchiveReader* a = ZArchiveReader::OpenFromFile(pathA);
	ZArchiveReader* b = ZArchiveReader::OpenFromFile(pathB);
	if (!a || !b)
	{
		printf("open failed: %s %s\n", a ? "" : wide_to_utf8(pathA.wstring()).c_str(),
		       b ? "" : wide_to_utf8(pathB.wstring()).c_str());
		delete a;
		delete b;
		return 1;
	}

	if (files.empty())
	{
		ZArchiveNodeHandle ra = a->LookUp("", false, true);
		ZArchiveNodeHandle rb = b->LookUp("", false, true);
		std::vector<std::string> fb;
		collect_zar_files(a, ra, "", files);
		collect_zar_files(b, rb, "", fb);
		if (files.size() != fb.size())
		{
			printf("file count mismatch: a=%zu b=%zu\n", files.size(), fb.size());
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
