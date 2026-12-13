// OS abstraction for the primitives kyl4conv needs: positional file I/O over a
// handle, size, flush, remove, free space. Windows keeps its Win32 implementation
// (OVERLAPPED-free positional reads); POSIX uses fd + pread/pwrite so the same
// code builds on Linux. Handles are opaque: never compare to INVALID_HANDLE_VALUE
// directly, use plat::kInvalid.
#pragma once

#include <cstdint>
#include <string>

#ifdef _WIN32
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A00000E // bcrypt SHA3 handles need this before windows.h
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#endif

namespace plat
{

#ifdef _WIN32
using Handle = HANDLE;
inline const Handle kInvalid = (Handle)(intptr_t)-1;
#else
using Handle = int;
inline constexpr Handle kInvalid = -1;
#endif

// Open an existing file for read+write (creates nothing). Returns kInvalid on failure.
Handle open_rw(const std::wstring& path);
// Open an existing file for read only. Returns kInvalid on failure.
Handle open_ro(const std::wstring& path);
// Create/truncate a file for write. Returns kInvalid on failure.
Handle create_rw(const std::wstring& path);

// Positional read/write at `off`. False on short I/O or error.
bool read_at(Handle h, void* buf, size_t n, uint64_t off);
bool write_at(Handle h, const void* buf, size_t n, uint64_t off);

bool close(Handle h);
bool file_size(Handle h, uint64_t& out);
bool flush(Handle h);
bool remove_file(const std::wstring& path);
// Free bytes on the volume containing `path`.
bool free_space(const std::wstring& path, uint64_t& out);

#ifdef _WIN32
#else
// UTF-16 -> UTF-8 and UTF-8 -> UTF-16 for the wide-char helpers.
inline std::string w2u8v(std::wstring_view w)
{
	std::string out;
	out.reserve(w.size());
	for (size_t i = 0; i < w.size(); )
	{
		uint32_t cp = w[i];
		if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < w.size())
		{
			uint32_t lo = w[i + 1];
			if (lo >= 0xDC00 && lo <= 0xDFFF)
			{
				cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
				i += 2;
			}
			else i += 1;
		}
		else i += 1;
		if (cp < 0x80) out.push_back((char)cp);
		else if (cp < 0x800) { out.push_back((char)(0xC0 | (cp >> 6))); out.push_back((char)(0x80 | (cp & 0x3F))); }
		else if (cp < 0x10000) { out.push_back((char)(0xE0 | (cp >> 12))); out.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); out.push_back((char)(0x80 | (cp & 0x3F))); }
		else { out.push_back((char)(0xF0 | (cp >> 18))); out.push_back((char)(0x80 | ((cp >> 12) & 0x3F))); out.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); out.push_back((char)(0x80 | (cp & 0x3F))); }
	}
	return out;
}

inline std::wstring u82w(std::string_view s)
{
	std::wstring out;
	size_t i = 0;
	while (i < s.size())
	{
		unsigned char c = (unsigned char)s[i];
		uint32_t cp = 0;
		int extra = 0;
		if (c < 0x80) { cp = c; extra = 0; }
		else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
		else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
		else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
		else { cp = c; extra = 0; }
		for (int k = 1; k <= extra && i + k < s.size(); ++k)
			cp = (cp << 6) | ((unsigned char)s[i + k] & 0x3F);
		i += extra + 1;
		if (cp < 0x10000) out.push_back((char16_t)cp);
		else { cp -= 0x10000; out.push_back((char16_t)(0xD800 + (cp >> 10))); out.push_back((char16_t)(0xDC00 + (cp & 0x3FF))); }
	}
	return out;
}
#endif

// UTF-16 <-> UTF-8 conversion (both platforms).
std::string w2u8v(std::wstring_view w);
std::wstring u82w(std::string_view s);

// Last OS error as a number, and its text (Win32 error code / errno string).
inline int last_error();
inline std::string err_str(int e);

// True when fd/stdout is an interactive console (termios on POSIX, GetConsoleMode on Win).
bool is_console();

} // namespace plat

#ifdef _WIN32
#include <cstdio>

inline plat::Handle plat::open_rw(const std::wstring& path)
{
	return ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
	                     nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

inline plat::Handle plat::open_ro(const std::wstring& path)
{
	return ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
	                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
}

inline plat::Handle plat::create_rw(const std::wstring& path)
{
	return ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
	                     FILE_ATTRIBUTE_NORMAL, nullptr);
}

inline bool plat::read_at(plat::Handle h, void* buf, size_t n, uint64_t off)
{
	OVERLAPPED ov{};
	ov.Offset = (DWORD)(off & 0xFFFFFFFFull);
	ov.OffsetHigh = (DWORD)(off >> 32);
	DWORD got = 0;
	return ::ReadFile(h, buf, (DWORD)n, &got, &ov) && got == (DWORD)n;
}

inline bool plat::write_at(plat::Handle h, const void* buf, size_t n, uint64_t off)
{
	OVERLAPPED ov{};
	ov.Offset = (DWORD)(off & 0xFFFFFFFFull);
	ov.OffsetHigh = (DWORD)(off >> 32);
	DWORD wrote = 0;
	return ::WriteFile(h, buf, (DWORD)n, &wrote, &ov) && wrote == (DWORD)n;
}

inline bool plat::close(plat::Handle h) { return ::CloseHandle(h) != 0; }

inline bool plat::file_size(plat::Handle h, uint64_t& out)
{
	LARGE_INTEGER li{};
	if (!::GetFileSizeEx(h, &li))
		return false;
	out = (uint64_t)li.QuadPart;
	return true;
}

inline bool plat::flush(plat::Handle h) { return ::FlushFileBuffers(h) != 0; }

inline bool plat::remove_file(const std::wstring& path) { return ::DeleteFileW(path.c_str()) != 0; }

inline bool plat::free_space(const std::wstring& path, uint64_t& out)
{
	ULARGE_INTEGER freeBytes{}, total{}, unit{};
	if (!::GetDiskFreeSpaceExW(path.c_str(), &freeBytes, &total, &unit))
		return false;
	out = (uint64_t)freeBytes.QuadPart;
	return true;
}

inline std::string plat::w2u8v(std::wstring_view w)
{
	if (w.empty())
		return {};
	int len = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
	if (len <= 0)
		return {};
	std::string out((size_t)len, '\0');
	::WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), out.data(), len, nullptr, nullptr);
	return out;
}

inline std::wstring plat::u82w(std::string_view s)
{
	if (s.empty())
		return {};
	int len = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
	if (len <= 0)
		return {};
	std::wstring out((size_t)len, L'\0');
	::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), len);
	return out;
}

inline int plat::last_error() { return (int)::GetLastError(); }
inline std::string plat::err_str(int e) { return "Win32 error " + std::to_string(e); }

inline bool plat::is_console()
{
	HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
	DWORD mode = 0;
	return h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode);
}

#else // POSIX

// UTF-16 -> UTF-8 for open(2)/statvfs/unlink.
inline std::string w2u8(const std::wstring& w)
{
	std::string out;
	out.reserve(w.size());
	for (size_t i = 0; i < w.size(); )
	{
		uint32_t cp = w[i];
		if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < w.size())
		{
			uint32_t lo = w[i + 1];
			if (lo >= 0xDC00 && lo <= 0xDFFF)
			{
				cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
				i += 2;
			}
			else
				i += 1;
		}
		else
			i += 1;
		if (cp < 0x80)
			out.push_back((char)cp);
		else if (cp < 0x800)
		{
			out.push_back((char)(0xC0 | (cp >> 6)));
			out.push_back((char)(0x80 | (cp & 0x3F)));
		}
		else if (cp < 0x10000)
		{
			out.push_back((char)(0xE0 | (cp >> 12)));
			out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
			out.push_back((char)(0x80 | (cp & 0x3F)));
		}
		else
		{
			out.push_back((char)(0xF0 | (cp >> 18)));
			out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
			out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
			out.push_back((char)(0x80 | (cp & 0x3F)));
		}
	}
	return out;
}

inline plat::Handle plat::open_rw(const std::wstring& path)
{
	std::string u8 = w2u8(path);
	int fd = ::open(u8.c_str(), O_RDWR);
	return fd < 0 ? kInvalid : fd;
}

inline plat::Handle plat::open_ro(const std::wstring& path)
{
	std::string u8 = w2u8(path);
	int fd = ::open(u8.c_str(), O_RDONLY);
	return fd < 0 ? kInvalid : fd;
}

inline plat::Handle plat::create_rw(const std::wstring& path)
{
	std::string u8 = w2u8(path);
	int fd = ::open(u8.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
	return fd < 0 ? kInvalid : fd;
}

inline bool plat::read_at(plat::Handle h, void* buf, size_t n, uint64_t off)
{
	size_t done = 0;
	char* p = (char*)buf;
	while (done < n)
	{
		ssize_t r = ::pread(h, p + done, n - done, (off_t)(off + done));
		if (r <= 0)
			return false;
		done += (size_t)r;
	}
	return true;
}

inline bool plat::write_at(plat::Handle h, const void* buf, size_t n, uint64_t off)
{
	size_t done = 0;
	const char* p = (const char*)buf;
	while (done < n)
	{
		ssize_t w = ::pwrite(h, p + done, n - done, (off_t)(off + done));
		if (w <= 0)
			return false;
		done += (size_t)w;
	}
	return true;
}

inline bool plat::close(plat::Handle h) { return ::close(h) == 0; }

inline bool plat::file_size(plat::Handle h, uint64_t& out)
{
	struct stat st{};
	if (::fstat(h, &st) != 0)
		return false;
	out = (uint64_t)st.st_size;
	return true;
}

inline bool plat::flush(plat::Handle h) { return ::fsync(h) == 0; }

inline bool plat::remove_file(const std::wstring& path)
{
	std::string u8 = w2u8(path);
	return ::unlink(u8.c_str()) == 0;
}

inline bool plat::free_space(const std::wstring& path, uint64_t& out)
{
	std::string u8 = w2u8(path);
	struct statvfs sv{};
	if (::statvfs(u8.c_str(), &sv) != 0)
		return false;
	out = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
	return true;
}

inline int plat::last_error() { return errno; }
inline std::string plat::err_str(int e) { return std::string(::strerror(e)); }

inline bool plat::is_console() { return ::isatty(1) != 0; }

#endif