// Native Windows port of KytyPS5-Native's kyl4conv (tools/kyl4conv/kyl4conv.cpp).
//
// Input formats (auto-detected), all streaming straight to a KYL4 .lz4.zar with no
// temp files:
//   1. Converting a standard zstd ZArchive (.zar) -> KYL4 (.lz4.zar)
//   2. Packing a directory directly -> KYL4 (.lz4.zar) in a single multi-threaded pass
//   3. Packing an exFAT image (.exfat)         -> KYL4 (.lz4.zar)
//   4. Packing an FFPFSC image (.ffpfsc)       -> KYL4 (.lz4.zar)  (inner exFAT)
//   5. Packing a UFS2 / FFPKG image (.ffpkg)   -> KYL4 (.lz4.zar)
//
// Every 64 KiB block is compressed with LZ4-HC, decompressed and byte-compared before writing
// (disable with --no-verify). Conversions verify the input archive's SHA-256 integrity hash
// before converting (disable with --no-verify). On any error, the incomplete output file is
// closed and deleted.
//
// Flags (recognized anywhere on the command line):
//   hc_level=N      LZ4-HC compression level 2..12 (default 6)
//   threads=N|auto  worker threads for compression (default: all hardware threads)
//   --no-verify     skip input integrity verification and per-block round-trip checks
//   --help, -h, /?  show usage

#include <cstdint>
#include "zarchive/zarchivecommon.h"
#include "sha_256.h"
#include "platform.h"
#include "status.h"
#include "tui.h"
#include "tui_app.h"
#include "exfat.h"
#include "ffpfsc.h"
#include "ufs2.h"
#include "pkg.h"
#include "pkg_crypto.h"
#include "pfs.h"
#include "pkg_inner.h"
#include <lz4.h>
#include <lz4hc.h>
#include <zstd.h>

#ifdef _WIN32
#include <windows.h>
#else
typedef wchar_t* LPWSTR;
#define LocalFree(p) ((void)(p))
#define _wcsnicmp(a, b, n) wcsncasecmp((a), (b), (n))
#define _wtoi(a) (int)wcstol((a), nullptr, 10)
#define GetCurrentProcessId() ((int)getpid())
#endif
#ifdef _WIN32
#include <shellapi.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
using namespace _ZARCHIVE;

// The output archive path resolved by the most recent convert_one() call. Declared extern in
// tui_app.h so the Results screen can show the actual archive filename.
std::wstring tui_app::g_lastOutputPath;

static constexpr size_t BS = COMPRESSED_BLOCK_SIZE;
static constexpr uint64_t BATCH = 2048; // 128 MiB uncompressed per batch

// Full-screen TUI mode (--tui). When set, each pipeline creates a tui::Dashboard
// alongside its progress bar; the dashboard mirrors updates and replaces the
// single-line bar with a full-screen view. Set once in main() before dispatch.
static bool g_tui = false;

// Create the progress sink for a pipeline. In TUI mode it also creates a
// tui::Dashboard (returned via *outDash, owned by the caller); in plain mode
// the dashboard pointer stays null and the sink is just the ProgressBar.
static status::Progress<tui::Dashboard> make_progress(const std::string& label, double totalBytes,
                                                      tui::Dashboard** outDash)
{
	tui_app::tui_log("make_progress: g_tui=" + std::to_string(g_tui) + " live=" +
	        std::to_string((int)status::g_live.active.load()) + " label=" + label);
	if (g_tui)
	{
		*outDash = new tui::Dashboard(label);
		return status::Progress<tui::Dashboard>(label, totalBytes, *outDash);
	}
	*outDash = nullptr;
	return status::Progress<tui::Dashboard>(label, totalBytes, nullptr);
}

#ifdef _WIN32
#define plat_wcsicmp _wcsicmp
#else
#define plat_wcsicmp(a, b) wcsncasecmp((a), (b), (size_t)-1)
#endif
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

static void print_win_err(const char* prefix, const std::wstring& path, int err)
{
#ifdef _WIN32
	LPWSTR msg = nullptr;
	FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
	               nullptr, err, 0, (LPWSTR)&msg, 0, nullptr);
	std::string pathUtf8 = wide_to_utf8(path);
	std::string msgUtf8 = msg ? wide_to_utf8(msg) : "unknown error";
	if (msg)
		LocalFree(msg);
	while (!msgUtf8.empty() && (msgUtf8.back() == '\r' || msgUtf8.back() == '\n'))
		msgUtf8.pop_back();
	fprintf(stderr, "%s (%s): error %lu (%s)\n", prefix, pathUtf8.c_str(), (unsigned long)err, msgUtf8.c_str());

#else
	fprintf(stderr, "%s: %s (%s)\n", prefix, wide_to_utf8(path).c_str(), plat::err_str(err).c_str());
#endif
}

static bool pread_all(plat::Handle h, void* b, size_t n, uint64_t off)
{
	return plat::read_at(h, b, n, off);

}

// Output writer with a dedicated writer thread.
//
// The producer (compression loop) calls write_hashed/write_raw, which update the running
// SHA-256 and the logical position (opos) synchronously — both are order-dependent and cheap —
// then hand the bytes to a bounded queue. A single writer thread drains the queue and issues the
// WriteFile calls, so disk I/O overlaps with compression instead of stalling it. The queue is
// bounded (kQueueCap bytes): when it fills, the producer blocks until the writer catches up, which
// keeps memory in check and provides backpressure. finish() drains the queue, then flushes and
// closes. This turns a synchronous write path (~330 MB/s, I/O-stalled) into a pipelined one that
// can approach the drive's sequential ceiling.
struct WinOutWriter
{
	plat::Handle h = plat::kInvalid;
	std::wstring path;
	Sha_256 sha{};
	uint8_t shaHash[SIZE_OF_SHA_256_HASH]{};
	uint64_t opos = 0;

	// Writer-thread state.
	static constexpr size_t kQueueCap = 64u * 1024u * 1024u;  // 64 MiB of pending writes
	static constexpr size_t kWriteChunk = 16u * 1024u * 1024u; // flush granularity to the device
	std::deque<std::vector<uint8_t>> m_queue;   // pending write chunks, in order
	size_t m_queued = 0;                         // total bytes pending
	std::thread m_writer;
	std::mutex m_mutex;
	std::condition_variable m_cvWork;            // signaled when work arrives / stop set
	std::condition_variable m_cvSpace;           // signaled when queue drains below cap
	bool m_stop = false;
	bool m_writeFailed = false;
	uint64_t m_fileOff = 0;  // writer-thread position, independent of the producer's opos

	bool open(const std::wstring& outPath)
	{
		path = outPath;
		h = plat::create_rw(path);
		if (h == plat::kInvalid)
		{
			print_win_err("cannot open output", path, plat::last_error());
			return false;
		}
		sha_256_init(&sha, shaHash);
		m_writer = std::thread([this] { writerLoop(); });
		return true;
	}

	// Writer thread: pop chunks from the queue and WriteFile them in large aligned chunks.
	void writerLoop()
	{
		std::vector<uint8_t> staging;
		staging.reserve(kWriteChunk);
		for (;;)
		{
			std::vector<uint8_t> chunk;
			{
				std::unique_lock<std::mutex> lk(m_mutex);
				m_cvWork.wait(lk, [&] { return m_stop || !m_queue.empty(); });
				if (m_queue.empty())
				{
					if (m_stop)
						break;
					continue;
				}
				chunk = std::move(m_queue.front());
				m_queue.pop_front();
				m_queued -= chunk.size();
			}
			m_cvSpace.notify_all();

			// Append to the staging buffer and flush in kWriteChunk-sized pieces.
			staging.insert(staging.end(), chunk.begin(), chunk.end());
			size_t off = 0;
			uint64_t fileOff = m_fileOff;
			while (off < staging.size())
			{
				size_t want = std::min<size_t>(staging.size() - off, kWriteChunk);
				if (!plat::write_at(h, staging.data() + off, want, fileOff))
				{
					print_win_err("write failed", path, plat::last_error());
					{
						std::lock_guard<std::mutex> lk(m_mutex);
						m_writeFailed = true;
					}
					m_cvWork.notify_all();
					return;
				}
				off += want;
				fileOff += want;
			}
			m_fileOff = fileOff;
			staging.clear();
		}
		// Drain anything left (should be empty once m_stop is set after a finish()).
	}

	// Enqueue `n` bytes for the writer thread, blocking while the queue is at capacity.
	bool enqueue(const uint8_t* p, size_t n)
	{
		const size_t piece = 4u * 1024u * 1024u; // 4 MiB granularity keeps the queue coarse
		size_t off = 0;
		while (off < n)
		{
			{
				std::unique_lock<std::mutex> lk(m_mutex);
				m_cvSpace.wait(lk, [&] { return m_writeFailed || m_queued + piece <= kQueueCap; });
				if (m_writeFailed)
					return false;
				size_t take = std::min(n - off, piece);
				m_queue.emplace_back(p + off, p + off + take);
				m_queued += take;
				off += take;
			}
			m_cvWork.notify_one();
		}
		return true;
	}

	bool write_raw(const void* data, size_t n)
	{
		const uint8_t* p = static_cast<const uint8_t*>(data);
		opos += n; // logical position advances synchronously
		return enqueue(p, n);
	}

	bool write_hashed(const void* data, size_t n)
	{
		if (status::g_cancel.load())
		{
			// Cancellation choke point: every pack loop treats a false return as
			// a write failure and aborts + deletes the partial output.
			status::g_cancelled = true;
			return false;
		}
		sha_256_write(&sha, data, n);
		return write_raw(data, n);
	}

	// Stop the writer thread and wait for it to drain. Returns false if a write failed.
	bool drain()
	{
		{
			std::lock_guard<std::mutex> lk(m_mutex);
			m_stop = true;
		}
		m_cvWork.notify_all();
		if (m_writer.joinable())
			m_writer.join();
		{
			std::lock_guard<std::mutex> lk(m_mutex);
			return !m_writeFailed;
		}
	}

	bool finish()
	{
		if (!drain())
			return false;
		if (!plat::flush(h))
		{
			print_win_err("FlushFileBuffers failed", path, plat::last_error());
			return false;
		}
		if (!plat::close(h))
		{
			h = plat::kInvalid;
			print_win_err("CloseHandle failed", path, plat::last_error());
			return false;
		}
		h = plat::kInvalid;
		return true;
	}

	void abort_and_delete()
	{
		{
			std::lock_guard<std::mutex> lk(m_mutex);
			m_stop = true;
			m_queue.clear();
			m_queued = 0;
		}
		m_cvWork.notify_all();
		if (m_writer.joinable())
			m_writer.join();
		if (h != plat::kInvalid)
		{
			plat::close(h);
			h = plat::kInvalid;
		}
		if (!path.empty())
		{
			plat::remove_file(path);
			fprintf(stderr, "removed %s\n", wide_to_utf8(path).c_str());
		}
	}

	~WinOutWriter()
	{
		{
			std::lock_guard<std::mutex> lk(m_mutex);
			m_stop = true;
		}
		m_cvWork.notify_all();
		if (m_writer.joinable())
			m_writer.join();
		if (h != plat::kInvalid)
			plat::close(h);
	}
};

// Asynchronous batch reader: one worker thread fills a ring of preallocated buffers
// (ping-pong style) while the main thread consumes them. Avoids the per-batch
// std::async + fresh-allocation pattern of the original port.
//
// Protocol: the worker fills slot (n % ringSize) with batch n and marks it ready. The
// main thread waits for batch n to be ready, reads the returned pointer, and — only
// AFTER it is completely done with the buffer (compression finished) — calls release(n)
// to free the slot. The worker only refills a slot once it has been released, so the
// buffer is never overwritten while the main thread is still using it. Ring size >= 2
// lets the worker prefetch the next batch while the main thread compresses the current one.
class BatchReader
{
public:
	// readFn receives the starting BLOCK index (b0) and a destination buffer of
	// `batchBytes` bytes; it must fill exactly the bytes for blocks [b0, b0+batchBlocks).
	// The worker stops after enqueuing enough batches to cover `totalBlocks` blocks.
	BatchReader(std::function<bool(uint64_t b0, uint8_t* dst, size_t bytes)> readFn,
	            size_t batchBlocks, size_t batchBytes, size_t ringSize, uint64_t totalBlocks)
		: m_readFn(std::move(readFn)), m_batchBlocks(batchBlocks), m_batchBytes(batchBytes),
		  m_ringSize(ringSize), m_buffers(ringSize, std::vector<uint8_t>(batchBytes)),
		  m_ready(ringSize, UINT64_MAX), m_failed(ringSize, false), m_totalBlocks(totalBlocks)
	{
		m_worker = std::thread([this] { workerLoop(); });
	}

	~BatchReader()
	{
		{
			std::lock_guard<std::mutex> lk(m_mutex);
			m_stop = true;
		}
		m_cv.notify_all();
		if (m_worker.joinable())
			m_worker.join();
	}

	// Blocks until batch `n` is ready in its slot and returns the data pointer.
	// The caller MUST call release(n) once it is done with the buffer; until then the
	// worker will not overwrite that slot. Returns nullptr on read error / shutdown.
	const uint8_t* get(uint64_t n)
	{
		std::unique_lock<std::mutex> lk(m_mutex);
		m_cv.wait(lk, [&] { return m_stop || m_ready[n % m_ringSize] == n || m_failed[n % m_ringSize]; });
		if (m_stop || m_failed[n % m_ringSize])
			return nullptr;
		return m_buffers[n % m_ringSize].data();
	}

	// Marks batch `n`'s slot as consumed; the worker may now refill it.
	void release(uint64_t n)
	{
		{
			std::lock_guard<std::mutex> lk(m_mutex);
			m_ready[n % m_ringSize] = UINT64_MAX;
		}
		m_cv.notify_all();
	}

private:
	void workerLoop()
	{
		for (uint64_t n = 0; n * m_batchBlocks < m_totalBlocks; n++)
		{
			{
				std::unique_lock<std::mutex> lk(m_mutex);
				// Wait until this slot is free (never filled, or released by the main thread).
				m_cv.wait(lk, [&] { return m_stop || m_ready[n % m_ringSize] == UINT64_MAX; });
				if (m_stop)
					return;
			}
			uint64_t b0 = n * m_batchBlocks;
			bool ok = m_readFn(b0, m_buffers[n % m_ringSize].data(), m_batchBytes);
			{
				std::lock_guard<std::mutex> lk(m_mutex);
				if (ok)
					m_ready[n % m_ringSize] = n;
				else
					m_failed[n % m_ringSize] = true;
			}
			m_cv.notify_all();
		}
		// All batches enqueued; wake the main thread in case it is waiting on a slot.
		m_cv.notify_all();
	}

	std::function<bool(uint64_t, uint8_t*, size_t)> m_readFn;
	size_t m_batchBlocks; // blocks per batch
	size_t m_batchBytes;  // bytes per batch
	size_t m_ringSize;
	uint64_t m_totalBlocks;
	std::vector<std::vector<uint8_t>> m_buffers;
	std::thread m_worker;
	std::mutex m_mutex;
	std::condition_variable m_cv;
	bool m_stop = false;
	std::vector<uint64_t> m_ready; // per-slot: batch number ready for consumption, UINT64_MAX = empty
	std::vector<bool> m_failed;
};

// Verify a ZArchive's SHA-256 integrity hash using the same scheme as ZArchiveWriter:
// the writer hashes every byte it outputs from offset 0 (compressed data, padding,
// offset records, name table, file tree, metadata sections) via OutputData, then hashes
// the serialized footer with integrityHash zeroed and closes. So the verified range is
// [0, footerOffset) plus the zeroed-hash footer, where footerOffset = fsize - sizeof(Footer).
static bool verify_zar_integrity(plat::Handle h, const Footer& f, uint64_t fsize)
{
	uint64_t footerOff = fsize - sizeof(Footer);
	Sha_256 sha{};
	uint8_t hash[SIZE_OF_SHA_256_HASH]{};
	sha_256_init(&sha, hash);

	// Hash everything before the footer (compressed data + pad + records + names + tree + meta).
	std::vector<uint8_t> chunk(std::min<uint64_t>(footerOff, 16u * 1024u * 1024u));
	for (uint64_t off = 0; off < footerOff; off += chunk.size())
	{
		size_t n = (size_t)std::min<uint64_t>(chunk.size(), footerOff - off);
		if (!pread_all(h, chunk.data(), n, off))
			return false;
		sha_256_write(&sha, chunk.data(), n);
	}

	// Hash footer with zeroed integrity hash.
	Footer fz = f;
	memset(fz.integrityHash, 0, sizeof(fz.integrityHash));
	Footer tmp{};
	Footer::Serialize(&fz, &tmp);
	sha_256_write(&sha, &tmp, sizeof(tmp));
	sha_256_close(&sha);

	bool ok = memcmp(hash, f.integrityHash, sizeof(hash)) == 0;
	if (!ok && getenv("KYL4_DBG"))
	{
		char hb[64], sb[64];
		for (int i = 0; i < 16; i++) { sprintf(hb + i * 2, "%02x", hash[i]); sprintf(sb + i * 2, "%02x", f.integrityHash[i]); }
		fprintf(stderr, "[dbg] computed=%s stored=%s footerOff=%llu\n", hb, sb, (unsigned long long)footerOff);
	}
	return ok;
}

static bool lz4_compress_blocks(const uint8_t* inData,
                                const std::vector<uint64_t>& batchOffsets,
                                const std::vector<uint32_t>& batchSizes,
                                bool inputIsZstd,
                                uint64_t count,
                                int level,
                                int nth,
                                bool verify,
                                std::vector<std::vector<uint8_t>>& enc)
{
	std::atomic<uint64_t> idx{0};
	std::atomic<bool> bad{false};
	auto work = [&]()
	{
		ZSTD_DCtx* dc = inputIsZstd ? ZSTD_createDCtx() : nullptr;
		void* hc = malloc(LZ4_sizeofStateHC());
		if (hc == nullptr || (inputIsZstd && dc == nullptr))
		{
			fprintf(stderr, "out of memory\n");
			bad = true;
			free(hc);
			if (dc)
				ZSTD_freeDCtx(dc);
			return;
		}
		std::vector<uint8_t> raw(BS), back(BS), tmp((size_t)LZ4_compressBound((int)BS));
		for (;;)
		{
			uint64_t i = idx++;
			if (i >= count || bad.load(std::memory_order_relaxed))
				break;
			const uint8_t* src = inData + batchOffsets[i];
			const uint8_t* plain = nullptr;
			if (inputIsZstd)
			{
				uint32_t sz = batchSizes[i];
				if (sz == BS)
				{
					plain = src;
				}
				else
				{
					if (ZSTD_decompressDCtx(dc, raw.data(), BS, src, sz) != BS)
					{
						fprintf(stderr, "zstd decompress failed\n");
						bad = true;
						break;
					}
					plain = raw.data();
				}
			}
			else
			{
				plain = src;
			}
			int n = LZ4_compress_HC_extStateHC(hc, (const char*)plain, (char*)tmp.data(), (int)BS, (int)tmp.size(), level);
			auto& o = enc[i];
			if (n <= 0 || (size_t)n >= BS)
			{
				o.assign(plain, plain + BS);
				continue;
			}
			if (verify)
			{
				if (LZ4_decompress_safe((const char*)tmp.data(), (char*)back.data(), n, (int)BS) != (int)BS ||
				    memcmp(back.data(), plain, BS) != 0)
				{
					fprintf(stderr, "LZ4 round-trip verification failed\n");
					bad = true;
					break;
				}
			}
			o.assign(tmp.begin(), tmp.begin() + n);
		}
		free(hc);
		if (dc)
			ZSTD_freeDCtx(dc);
	};

	std::vector<std::thread> th;
	th.reserve((size_t)nth);
	for (int i = 0; i < nth; i++)
		th.emplace_back(work);
	for (auto& t : th)
		t.join();
	return !bad;
}

static bool write_offset_records_and_footer(WinOutWriter& out,
                                            Footer& nf,
                                            const std::vector<uint32_t>& osz,
                                            uint64_t nblk,
                                            size_t nrec,
                                            const std::function<bool(Footer&)>& writeSections)
{
	if (getenv("KYL4_DBG"))
		fprintf(stderr, "[dbg] wofr entry opos=%llu\n", (unsigned long long)out.opos);
	nf.sectionCompressedData = {0, out.opos};
	while ((out.opos % 8) != 0)
	{
		uint8_t zero = 0;
		if (!out.write_hashed(&zero, 1))
			return false;
	}
	std::vector<CompressionOffsetRecord> nr(nrec);
	uint64_t o = 0;
	for (size_t r = 0; r < nrec; r++)
	{
		nr[r].baseOffset = o;
		for (size_t i = 0; i < ENTRIES_PER_OFFSETRECORD; i++)
		{
			uint64_t b = (uint64_t)r * ENTRIES_PER_OFFSETRECORD + i;
			uint32_t s = b < nblk ? osz[b] : 1;
			nr[r].size[i] = (uint16_t)(s - 1);
			if (b < nblk)
				o += s;
		}
	}
	CompressionOffsetRecord::Serialize(nr.data(), nrec, nr.data());
	nf.sectionOffsetRecords = {out.opos, nrec * sizeof(CompressionOffsetRecord)};
	if (!out.write_hashed(nr.data(), nf.sectionOffsetRecords.size))
		return false;

	if (!writeSections(nf))
		return false;

	nf.magic = Footer::kMagic;
	nf.version = Footer::kVersionKYL4;
	if (getenv("KYL4_DBG"))
		fprintf(stderr, "[dbg] wofr pre-totalSize opos=%llu\n", (unsigned long long)out.opos);
	nf.totalSize = out.opos + sizeof(Footer);
	memset(nf.integrityHash, 0, sizeof(nf.integrityHash));
	Footer tmp{};
	Footer::Serialize(&nf, &tmp);
	sha_256_write(&out.sha, &tmp, sizeof(tmp));
	sha_256_close(&out.sha);
	memcpy(nf.integrityHash, out.shaHash, sizeof(nf.integrityHash));
	Footer::Serialize(&nf, &tmp);
	if (!out.write_raw(&tmp, sizeof(tmp)))
		return false;
	return out.finish();
}

struct ConvertOptions
{
	bool verify = false;       // input integrity check + per-block round-trip verification (opt-in)
	bool skipSpaceCheck = false; // --no-space-check: skip the pre-flight free-space check
};

static int convert_zar(const std::wstring& inPath, const std::wstring& outPath, int level, int nth,
                       const ConvertOptions& opts)
{
	plat::Handle ih = plat::open_ro(inPath);
	if (ih == plat::kInvalid)
	{
		print_win_err("cannot open input", inPath, plat::last_error());
		return 1;
	}
	uint64_t fsize0 = 0;
	if (!plat::file_size(ih, fsize0) || fsize0 < (uint64_t)sizeof(Footer))
	{
		fprintf(stderr, "not a zstd ZArchive (file too small)\n");
		plat::close(ih);
		return 1;
	}
	uint64_t fsize = fsize0;
	Footer f{};
	if (!pread_all(ih, &f, sizeof(f), fsize - sizeof(f)))
	{
		fprintf(stderr, "cannot read footer\n");
		plat::close(ih);
		return 1;
	}
	Footer::Deserialize(&f, &f);
	if (f.magic != Footer::kMagic || f.totalSize != fsize)
	{
		fprintf(stderr, "not a valid ZArchive\n");
		plat::close(ih);
		return 1;
	}
	if (f.version == Footer::kVersionKYL4)
	{
		fprintf(stderr, "input is already a KYL4 ZArchive\n");
		plat::close(ih);
		return 1;
	}
	if (f.version != Footer::kVersion1)
	{
		fprintf(stderr, "unsupported ZArchive version 0x%08x\n", f.version);
		plat::close(ih);
		return 1;
	}
	if (f.sectionCompressedData.offset != 0 ||
	    !f.sectionCompressedData.IsWithinValidRange(fsize) ||
	    !f.sectionOffsetRecords.IsWithinValidRange(fsize) ||
	    !f.sectionNames.IsWithinValidRange(fsize) ||
	    !f.sectionFileTree.IsWithinValidRange(fsize) ||
	    !f.sectionMetaDirectory.IsWithinValidRange(fsize) ||
	    !f.sectionMetaData.IsWithinValidRange(fsize) ||
	    (f.sectionOffsetRecords.size % sizeof(CompressionOffsetRecord)) != 0)
	{
		fprintf(stderr, "corrupt ZArchive section offsets\n");
		plat::close(ih);
		return 1;
	}

	size_t nrec = static_cast<size_t>(f.sectionOffsetRecords.size / sizeof(CompressionOffsetRecord));
	if (nrec == 0)
	{
		fprintf(stderr, "empty offset records\n");
		plat::close(ih);
		return 1;
	}
	std::vector<CompressionOffsetRecord> rec(nrec);
	if (!pread_all(ih, rec.data(), f.sectionOffsetRecords.size, f.sectionOffsetRecords.offset))
	{
		fprintf(stderr, "cannot read offset records\n");
		plat::close(ih);
		return 1;
	}
	CompressionOffsetRecord::Deserialize(rec.data(), nrec, rec.data());

	uint64_t nblk = (uint64_t)nrec * ENTRIES_PER_OFFSETRECORD;
	std::vector<uint64_t> ioff(nblk);
	std::vector<uint32_t> isz(nblk);
	for (size_t r = 0; r < nrec; r++)
	{
		uint64_t o = rec[r].baseOffset;
		for (size_t i = 0; i < ENTRIES_PER_OFFSETRECORD; i++)
		{
			uint64_t b = (uint64_t)r * ENTRIES_PER_OFFSETRECORD + i;
			ioff[b] = o;
			isz[b] = (uint32_t)rec[r].size[i] + 1u;
			o += isz[b];
		}
	}
	while (nblk > 0 && ioff[nblk - 1] >= f.sectionCompressedData.size)
		nblk--;
	for (uint64_t b = 0; b < nblk; b++)
	{
		if (ioff[b] > f.sectionCompressedData.size || isz[b] > f.sectionCompressedData.size - ioff[b])
		{
			fprintf(stderr, "corrupt block span at block %llu\n", (unsigned long long)b);
			plat::close(ih);
			return 1;
		}
	}

	if (opts.verify)
	{
		status::phase("Verifying input integrity (SHA-256)...");
		auto tv0 = std::chrono::steady_clock::now();
		if (!verify_zar_integrity(ih, f, fsize))
		{
			status::fail("Input integrity check failed: SHA-256 mismatch (corrupt .zar?)");
			plat::close(ih);
			return 1;
		}
		double tv = std::chrono::duration<double>(std::chrono::steady_clock::now() - tv0).count();
		char buf[128];
		snprintf(buf, sizeof(buf), "Input integrity verified (%.1f s)", tv);
		status::ok(buf);
	}
	else
	{
		status::warn("Input integrity verification skipped (--no-verify)");
	}

	{
		char info[256];
		snprintf(info, sizeof(info),
		         "%s: %s, %llu blocks (%s raw), %zu offset records, LZ4-HC level %d, %d threads",
		         wide_to_utf8(inPath).c_str(), status::fmt_gb((double)fsize).c_str(),
		         (unsigned long long)nblk,
		         status::fmt_gb(nblk * (double)BS).c_str(), nrec, level, nth);
		status::phase(info);
	}

	WinOutWriter out;
	if (!out.open(outPath))
	{
		plat::close(ih);
		return 1;
	}

	std::vector<uint32_t> osz(nblk);
	uint64_t rawBlocks = 0;
	auto t0 = std::chrono::steady_clock::now();

	// Batch reader: worker thread prefetches batches into a 2-slot ring while the
	// main thread compresses and writes. No per-batch allocation.
	auto readBatchFn = [&](uint64_t b0, uint8_t* dst, size_t cap) -> bool
	{
		uint64_t b1 = std::min(nblk, b0 + BATCH);
		uint64_t a = ioff[b0];
		uint64_t e = ioff[b1 - 1] + isz[b1 - 1];
		size_t bytes = (size_t)(e - a);
		if (bytes > cap)
			return false;
		return pread_all(ih, dst, bytes, f.sectionCompressedData.offset + a);
	};
	BatchReader reader(readBatchFn, (size_t)BATCH, (size_t)BATCH * BS, 2, nblk);

	std::vector<std::vector<uint8_t>> enc(BATCH);
	std::vector<uint64_t> batchOffsets(BATCH);
	std::vector<uint32_t> batchSizes(BATCH);

	// Progress is measured in uncompressed (raw) bytes processed.
	double totalRaw = nblk * (double)BS;
	tui::Dashboard* dash = nullptr;
	auto bar = make_progress("Converting", totalRaw, &dash);
	struct DashGuard { tui::Dashboard* p; ~DashGuard() { delete p; } } dashGuard{dash};

	for (uint64_t b0 = 0; b0 < nblk; b0 += BATCH)
	{
		uint64_t batchIdx = b0 / BATCH;
		const uint8_t* in = reader.get(batchIdx);
		if (!in)
		{
			bar.cancel();
			status::fail("Read failed during conversion");
			out.abort_and_delete();
			plat::close(ih);
			return 1;
		}
		uint64_t b1 = std::min(nblk, b0 + BATCH);
		uint64_t cnt = b1 - b0;
		for (uint64_t i = 0; i < cnt; i++)
		{
			batchOffsets[i] = ioff[b0 + i] - ioff[b0];
			batchSizes[i] = isz[b0 + i];
		}
		if (!lz4_compress_blocks(in, batchOffsets, batchSizes, true, cnt, level, nth, opts.verify, enc))
		{
			bar.cancel();
			out.abort_and_delete();
			plat::close(ih);
			return 1;
		}
		// Compression has copied everything it needs out of `in`; the slot can be refilled.
		reader.release(batchIdx);
		for (uint64_t i = 0; i < cnt; i++)
		{
			auto& o = enc[i];
			osz[b0 + i] = (uint32_t)o.size();
			if (o.size() == BS)
				rawBlocks++;
			if (!out.write_hashed(o.data(), o.size()))
			{
				bar.cancel();
				out.abort_and_delete();
				plat::close(ih);
				return 1;
			}
		}
		bar.update(b1 * (double)BS);
		{
			char stats[192];
			snprintf(stats, sizeof(stats), "%llu / %llu blocks  |  %llu stored raw  |  out %s",
			         (unsigned long long)b1, (unsigned long long)nblk,
			         (unsigned long long)rawBlocks, status::fmt_bytes((double)out.opos).c_str());
			bar.set_stats(stats);
		}
	}

	Footer nf = f;
	auto copySections = [&](Footer& dstFooter) -> bool
	{
		auto copySec = [&](Footer::OffsetInfo src, Footer::OffsetInfo& dst) -> bool
		{
			dst = {out.opos, src.size};
			if (src.size == 0)
				return true;
			std::vector<uint8_t> v((size_t)src.size);
			if (!pread_all(ih, v.data(), v.size(), src.offset))
			{
				fprintf(stderr, "cannot read metadata section\n");
				return false;
			}
			return out.write_hashed(v.data(), v.size());
		};
		return copySec(f.sectionNames, dstFooter.sectionNames) &&
		       copySec(f.sectionFileTree, dstFooter.sectionFileTree) &&
		       copySec(f.sectionMetaDirectory, dstFooter.sectionMetaDirectory) &&
		       copySec(f.sectionMetaData, dstFooter.sectionMetaData);
	};

	status::phase("Writing offset records and footer...");
	if (!write_offset_records_and_footer(out, nf, osz, nblk, nrec, copySections))
	{
		bar.cancel();
		out.abort_and_delete();
		plat::close(ih);
		return 1;
	}
	plat::close(ih);
	double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	char buf[256];
	snprintf(buf, sizeof(buf),
	         "Done: %s -> %s (%.1f%% of zstd), %llu blocks stored raw, %s total (%s)",
	         status::fmt_gb((double)fsize).c_str(), status::fmt_gb((double)out.opos).c_str(),
	         100.0 * out.opos / fsize, (unsigned long long)rawBlocks,
	         status::fmt_duration(total).c_str(),
	         status::fmt_rate(nblk * (double)BS / std::max(total, 1e-6)).c_str());
	bar.finish(buf);
	return 0;
}

// --- Direct folder -> KYL4 .lz4.zar packer (matches ZArchiveWriter layout) ---

struct PackNode
{
	bool isFile;
	uint32_t nameIndex;
	uint64_t fileOffset = 0;
	uint64_t fileSize = 0;
	uint32_t nodeStartIndex = 0xFFFFFFFFu;
	std::vector<PackNode*> subnodes;
	PackNode(bool f, uint32_t ni) : isFile(f), nameIndex(ni) {}
};

struct InputFileItem
{
	fs::path path;
	uint64_t size;
};

struct TreeBuilder
{
	PackNode root{false, 0x7FFFFFFFu};
	std::vector<std::unique_ptr<PackNode>> owned;
	std::vector<std::string> nodeNames;
	std::unordered_map<std::string, uint32_t> nameLookup;
	std::vector<InputFileItem> files;
	uint64_t totalBytes = 0;

	uint32_t create_name(std::string_view name)
	{
		auto it = nameLookup.find(std::string(name));
		if (it != nameLookup.end())
			return it->second;
		uint32_t idx = (uint32_t)nodeNames.size();
		nodeNames.emplace_back(name);
		nameLookup.emplace(nodeNames.back(), idx);
		return idx;
	}

	static PackNode* find_subnode(const std::vector<std::string>& names, PackNode* parent, std::string_view name)
	{
		for (PackNode* c : parent->subnodes)
		{
			if (CompareNodeNameBool(names[c->nameIndex], name))
				return c;
		}
		return nullptr;
	}

	PackNode* get_dir(std::string_view dirPath)
	{
		PackNode* cur = &root;
		std::string_view parser = dirPath;
		std::string_view node;
		while (GetNextPathNode(parser, node))
		{
			PackNode* next = find_subnode(nodeNames, cur, node);
			if (!next || next->isFile)
				return nullptr;
			cur = next;
		}
		return cur;
	}

	bool add_dir(std::string_view relPath)
	{
		while (!relPath.empty() && (relPath.back() == '/' || relPath.back() == '\\'))
			relPath.remove_suffix(1);
		std::string_view dirName;
		std::string_view parentPath = relPath;
		SplitFilenameFromPath(parentPath, dirName);
		PackNode* parent = get_dir(parentPath);
		if (!parent || find_subnode(nodeNames, parent, dirName))
			return false;
		auto node = std::make_unique<PackNode>(false, create_name(dirName));
		parent->subnodes.push_back(node.get());
		owned.push_back(std::move(node));
		return true;
	}

	bool add_file(std::string_view relPath, const fs::path& fullPath, uint64_t size)
	{
		std::string_view fileName;
		std::string_view parentPath = relPath;
		SplitFilenameFromPath(parentPath, fileName);
		PackNode* parent = get_dir(parentPath);
		if (!parent || find_subnode(nodeNames, parent, fileName))
			return false;
		auto node = std::make_unique<PackNode>(true, create_name(fileName));
		node->fileOffset = totalBytes;
		node->fileSize = size;
		parent->subnodes.push_back(node.get());
		owned.push_back(std::move(node));
		files.push_back({fullPath, size});
		totalBytes += size;
		return true;
	}
};

static std::string u8_to_std_string(const std::u8string& s)
{
	return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}

static int pack_dir(const std::wstring& inDirW, const std::wstring& outPath, int level, int nth,
                    const ConvertOptions& opts)
{
	fs::path inDir(inDirW);
	TreeBuilder tb;
	std::error_code ec;
	size_t scanSkips = 0;
	for (auto it = fs::recursive_directory_iterator(inDir, fs::directory_options::skip_permission_denied, ec);
	     it != fs::recursive_directory_iterator(); it.increment(ec))
	{
		if (ec)
		{
			// skip_permission_denied is set, so errors here mean "skip this entry"
			// (e.g. an inaccessible subdirectory) rather than a fatal failure.
			scanSkips++;
			continue;
		}
		if (it->is_symlink())
			continue;
		fs::path rel = fs::relative(it->path(), inDir, ec);
		if (ec)
		{
			status::fail("Relative path error: " + ec.message());
			return 1;
		}
		std::string relUtf8 = u8_to_std_string(rel.generic_u8string());
		if (it->is_directory())
		{
			if (!tb.add_dir(relUtf8))
			{
				status::fail("Failed to register directory: " + relUtf8);
				return 1;
			}
		}
		else if (it->is_regular_file())
		{
			uint64_t sz = (uint64_t)it->file_size(ec);
			if (ec)
			{
				status::fail("Cannot stat file: " + relUtf8);
				return 1;
			}
			if (!tb.add_file(relUtf8, it->path(), sz))
			{
				status::fail("Failed to register file: " + relUtf8);
				return 1;
			}
		}
	}
	if (scanSkips > 0)
	{
		char buf[128];
		snprintf(buf, sizeof(buf), "Skipped %zu inaccessible entries during scan", scanSkips);
		status::warn(buf);
	}

	uint64_t nblk = tb.totalBytes == 0 ? 1 : (tb.totalBytes + BS - 1) / BS;
	size_t nrec = (size_t)((nblk + ENTRIES_PER_OFFSETRECORD - 1) / ENTRIES_PER_OFFSETRECORD);

	{
		char info[256];
		snprintf(info, sizeof(info), "%s: %zu files, %s raw, %llu blocks, LZ4-HC level %d, %d threads",
		         wide_to_utf8(inDirW).c_str(), tb.files.size(),
		         status::fmt_gb((double)tb.totalBytes).c_str(), (unsigned long long)nblk, level, nth);
		status::phase(info);
	}

	WinOutWriter out;
	if (!out.open(outPath))
		return 1;

	struct StreamState
	{
		const std::vector<InputFileItem>& files;
		size_t fileIdx = 0;
		plat::Handle curH = plat::kInvalid;
		uint64_t curRem = 0;
		uint64_t bytesReadTotal = 0;

		~StreamState()
		{
			if (curH != plat::kInvalid)
				plat::close(curH);
		}

		bool read_into(uint8_t* dst, size_t want)
		{
			size_t filled = 0;
			while (filled < want)
			{
				while (curRem == 0)
				{
					if (curH != plat::kInvalid)
					{
						plat::close(curH);
						curH = plat::kInvalid;
					}
					if (fileIdx >= files.size())
					{
						// Pad remainder of final 64 KiB block with zeros
						memset(dst + filled, 0, want - filled);
						return true;
					}
					const auto& item = files[fileIdx++];
					if (item.size == 0)
						continue;
					curH = plat::open_ro(item.path.wstring());
					if (curH == plat::kInvalid)
					{
						print_win_err("cannot open input file", item.path.wstring(), plat::last_error());
						return false;
					}
					curRem = item.size;
				}
				size_t take = (size_t)std::min<uint64_t>(want - filled, curRem);
				size_t chunk = std::min<size_t>(take, 16u * 1024u * 1024u);
				// Read at the position WITHIN THE CURRENT FILE, not the position in the
				// destination buffer (filled) — those differ once a file starts mid-buffer.
				uint64_t filePos = files[fileIdx - 1].size - curRem;
				if (!plat::read_at(curH, dst + filled, chunk, filePos))
				{
					if (getenv("KYL4_DBG"))
						fprintf(stderr, "[dbg] read fail: file=%s size=%llu curRem=%llu filled=%zu chunk=%zu filePos=%llu\n",
						        files[fileIdx - 1].path.wstring().c_str(),
						        (unsigned long long)files[fileIdx - 1].size, (unsigned long long)curRem,
						        filled, chunk, (unsigned long long)filePos);
					print_win_err("read failed", files[fileIdx - 1].path.wstring(), plat::last_error());
					return false;
				}
				filled += chunk;
				curRem -= chunk;
				bytesReadTotal += chunk;
			}
			return true;
		}
	} stream{tb.files};

	auto readBatchFn = [&](uint64_t b0, uint8_t* dst, size_t cap) -> bool
	{
		uint64_t b1 = std::min(nblk, b0 + BATCH);
		size_t bytes = (size_t)((b1 - b0) * BS);
		if (bytes > cap)
			return false;
		return stream.read_into(dst, bytes);
	};

	std::vector<uint32_t> osz(nblk);
	uint64_t rawBlocks = 0;
	auto t0 = std::chrono::steady_clock::now();

	// Batch reader: worker thread prefetches batches into a 2-slot ring while the
	// main thread compresses and writes. No per-batch allocation.
	BatchReader reader(readBatchFn, (size_t)BATCH, (size_t)BATCH * BS, 2, nblk);

	std::vector<std::vector<uint8_t>> enc(BATCH);
	std::vector<uint64_t> batchOffsets(BATCH);
	std::vector<uint32_t> batchSizes(BATCH, (uint32_t)BS);
	for (uint64_t i = 0; i < BATCH; i++)
		batchOffsets[i] = i * BS;

	// Progress is measured in uncompressed (raw) bytes processed.
	tui::Dashboard* dash = nullptr;
	auto bar = make_progress("Packing", (double)tb.totalBytes, &dash);
	struct DashGuard { tui::Dashboard* p; ~DashGuard() { delete p; } } dashGuard{dash};

	for (uint64_t b0 = 0; b0 < nblk; b0 += BATCH)
	{
		uint64_t batchIdx = b0 / BATCH;
		const uint8_t* in = reader.get(batchIdx);
		if (!in)
		{
			bar.cancel();
			status::fail("Read failed while packing");
			out.abort_and_delete();
			return 1;
		}
		uint64_t b1 = std::min(nblk, b0 + BATCH);
		uint64_t cnt = b1 - b0;
		if (!lz4_compress_blocks(in, batchOffsets, batchSizes, false, cnt, level, nth, opts.verify, enc))
		{
			bar.cancel();
			out.abort_and_delete();
			return 1;
		}
		// Compression has copied everything it needs out of `in`; the slot can be refilled.
		reader.release(batchIdx);
		for (uint64_t i = 0; i < cnt; i++)
		{
			auto& o = enc[i];
			osz[b0 + i] = (uint32_t)o.size();
			if (o.size() == BS)
				rawBlocks++;
			if (!out.write_hashed(o.data(), o.size()))
			{
				bar.cancel();
				out.abort_and_delete();
				return 1;
			}
		}
		bar.update(std::min(b1 * BS, tb.totalBytes));
		{
			char stats[192];
			snprintf(stats, sizeof(stats), "%llu / %llu blocks  |  %llu stored raw  |  out %s",
			         (unsigned long long)b1, (unsigned long long)nblk,
			         (unsigned long long)rawBlocks, status::fmt_bytes((double)out.opos).c_str());
			bar.set_stats(stats);
		}
	}

	if (stream.bytesReadTotal != tb.totalBytes)
	{
		bar.cancel();
		char buf[192];
		snprintf(buf, sizeof(buf), "Input size changed while reading (%llu vs %llu bytes)",
		         (unsigned long long)stream.bytesReadTotal, (unsigned long long)tb.totalBytes);
		status::fail(buf);
		out.abort_and_delete();
		return 1;
	}

	Footer nf{};
	auto writeTreeAndNames = [&](Footer& dstFooter) -> bool
	{
		// 1. Name table
		dstFooter.sectionNames.offset = out.opos;
		std::vector<uint32_t> nameOffsets(tb.nodeNames.size());
		uint32_t curNameOff = 0;
		for (size_t i = 0; i < tb.nodeNames.size(); i++)
		{
			nameOffsets[i] = curNameOff;
			std::string_view name = tb.nodeNames[i];
			if (name.size() > 0x7FFF)
			{
				// Truncating would silently corrupt the archive's tree; refuse instead.
				fprintf(stderr, "node name too long (%zu chars, max %d): %.*s\n",
				        name.size(), 0x7FFF, (int)std::min<size_t>(name.size(), 120), name.data());
				return false;
			}
			if (name.size() >= 0x80)
			{
				uint8_t hdr[2] = {(uint8_t)((name.size() & 0x7F) | 0x80), (uint8_t)(name.size() >> 7)};
				if (!out.write_hashed(hdr, 2))
					return false;
				curNameOff += 2;
			}
			else
			{
				uint8_t hdr[1] = {(uint8_t)(name.size() & 0x7F)};
				if (!out.write_hashed(hdr, 1))
					return false;
				curNameOff += 1;
			}
			if (!out.write_hashed(name.data(), name.size()))
				return false;
			curNameOff += (uint32_t)name.size();
		}
		dstFooter.sectionNames.size = out.opos - dstFooter.sectionNames.offset;

		// 2. File tree (BFS, lexicographically sorted per directory)
		std::queue<PackNode*> q;
		q.push(&tb.root);
		uint32_t currentIndex = 1;
		while (!q.empty())
		{
			PackNode* node = q.front();
			q.pop();
			if (node->isFile)
			{
				node->nodeStartIndex = 0xFFFFFFFFu;
				continue;
			}
			std::sort(node->subnodes.begin(), node->subnodes.end(),
			          [&](PackNode* a, PackNode* b)
			          {
				          return CompareNodeName(tb.nodeNames[a->nameIndex], tb.nodeNames[b->nameIndex]) > 0;
			          });
			node->nodeStartIndex = currentIndex;
			currentIndex += (uint32_t)node->subnodes.size();
			for (PackNode* c : node->subnodes)
				q.push(c);
		}

		dstFooter.sectionFileTree.offset = out.opos;
		q.push(&tb.root);
		while (!q.empty())
		{
			PackNode* node = q.front();
			q.pop();
			FileDirectoryEntry tmp{};
			tmp.SetTypeAndNameOffset(node->isFile, node == &tb.root ? 0x7FFFFFFFu : nameOffsets[node->nameIndex]);
			if (node->isFile)
			{
				tmp.SetFileOffset(node->fileOffset);
				tmp.SetFileSize(node->fileSize);
			}
			else
			{
				tmp.directoryRecord.nodeStartIndex = node->nodeStartIndex;
				tmp.directoryRecord.count = (uint32_t)node->subnodes.size();
				tmp.directoryRecord._reserved = 0;
			}
			FileDirectoryEntry::Serialize(&tmp, 1, &tmp);
			if (!out.write_hashed(&tmp, sizeof(tmp)))
				return false;
			for (PackNode* c : node->subnodes)
				q.push(c);
		}
		dstFooter.sectionFileTree.size = out.opos - dstFooter.sectionFileTree.offset;

		// 3. Empty metadata sections
		dstFooter.sectionMetaDirectory = {out.opos, 0};
		dstFooter.sectionMetaData = {out.opos, 0};
		return true;
	};

	status::phase("Writing name table, file tree and footer...");
	if (!write_offset_records_and_footer(out, nf, osz, nblk, nrec, writeTreeAndNames))
	{
		bar.cancel();
		out.abort_and_delete();
		return 1;
	}
	double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	double pct = tb.totalBytes ? (100.0 * out.opos / tb.totalBytes) : 0.0;
	char buf[256];
	snprintf(buf, sizeof(buf),
	         "Done: %s raw -> %s KYL4 (%.1f%%), %llu blocks stored raw, %s total (%s)",
	         status::fmt_gb((double)tb.totalBytes).c_str(), status::fmt_gb((double)out.opos).c_str(),
	         pct, (unsigned long long)rawBlocks, status::fmt_duration(total).c_str(),
	         status::fmt_rate(tb.totalBytes / std::max(total, 1e-6)).c_str());
	bar.finish(buf);
	return 0;
}

// --- exFAT image -> KYL4 .lz4.zar packer --------------------------------------
//
// Reads an exFAT image with the minimal reader in exfat.h and streams every file
// through the same LZ4-HC/KYL4 pipeline as pack_dir. No intermediate extraction:
// files are read block-by-block from the image's cluster chains on demand.

// Detect an exFAT image by its on-disk identifier ("EXFAT   " at offset 3).
static bool is_exfat_image(const std::wstring& path)
{
	plat::Handle h = plat::open_ro(path);
	if (h == plat::kInvalid)
		return false;
	uint8_t buf[16];
	bool ok = plat::read_at(h, buf, sizeof(buf), 0);
	plat::close(h);
	return ok && memcmp(buf + 3, "EXFAT   ", 8) == 0;
}

// Detect an FFPFSC/PFS image by its PFS magic (int64 20130315 at offset 8).
static bool is_ffpfsc_image(const std::wstring& path)
{
	plat::Handle h = plat::open_ro(path);
	if (h == plat::kInvalid)
		return false;
	uint8_t buf[16];
	bool ok = plat::read_at(h, buf, sizeof(buf), 0);
	plat::close(h);
	if (!ok)
		return false;
	int64_t magic;
	memcpy(&magic, buf + 8, 8);
	return magic == 20130315;
}

// Detect a PS5 package (.pkg / FPKG) by its container magic at offset 0:
// FIH "7F 46 49 48" (finalized) or LIH "7F 4C 49 48" (debug patch).
static bool is_pkg_image(const std::wstring& path)
{
	plat::Handle h = plat::open_ro(path);
	if (h == plat::kInvalid)
		return false;
	uint8_t buf[8];
	bool ok = plat::read_at(h, buf, sizeof(buf), 0);
	plat::close(h);
	if (!ok)
		return false;
	return memcmp(buf, pkg::kFihMagic, 4) == 0 || memcmp(buf, pkg::kLihMagic, 4) == 0;
}

// Detect a UFS2 (FFPKG) image by its superblock magic (0x19540119 at 0x10000+0x55C).
static bool is_ufs2_image(const std::wstring& path)
{
	plat::Handle h = plat::open_ro(path);
	if (h == plat::kInvalid)
		return false;
	uint8_t buf[4];
	bool ok = plat::read_at(h, buf, sizeof(buf), 0x1055C);
	plat::close(h);
	if (!ok)
		return false;
	uint32_t magic = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
	return magic == 0x19540119;
}

// Recursively enumerate an exFAT image into a flat list of (path, size) plus the
// archive tree structure, mirroring pack_dir's TreeBuilder. Returns false on error.
static bool enumerate_exfat(exfat::Reader& r, const std::string& prefix, TreeBuilder& tb,
                            std::vector<std::pair<std::string, exfat::FileHandle>>& files,
                            std::string* err)
{
	std::vector<exfat::DirectoryEntry> entries;
	if (!r.ListDirectory(prefix, entries, err))
		return false;
	for (const auto& e : entries)
	{
		std::string full = prefix.empty() ? e.name : prefix + "/" + e.name;
		if (e.isDirectory)
		{
			if (!tb.add_dir(full))
			{
				if (err) *err = "failed to register directory: " + full;
				return false;
			}
			if (!enumerate_exfat(r, full, tb, files, err))
				return false;
		}
		else
		{
			exfat::FileHandle fh;
			if (!r.OpenFile(full, &fh, err))
				return false;
			if (!tb.add_file(full, fs::path(), e.size))
			{
				if (err) *err = "failed to register file: " + full;
				return false;
			}
			files.push_back({full, std::move(fh)});
		}
	}
	return true;
}

static int pack_exfat(const std::wstring& inPathW, const std::wstring& outPath, int level, int nth,
                      const ConvertOptions& opts)
{
	exfat::Reader reader;
	std::string err;
	status::phase("Opening exFAT image...");
	if (!reader.Open(inPathW, &err))
	{
		status::fail("Cannot open exFAT image: " + err);
		return 1;
	}
	{
		char info[256];
		snprintf(info, sizeof(info), "exFAT image: %u B/sector, %u clusters, cluster size %llu B",
		         reader.boot().bytesPerSector(), reader.boot().clusterCount,
		         (unsigned long long)reader.boot().clusterSize());
		status::phase(info);
	}

	// Enumerate the whole image into the tree + a flat file list.
	TreeBuilder tb;
	std::vector<std::pair<std::string, exfat::FileHandle>> files;
	status::phase("Scanning exFAT image...");
	if (!enumerate_exfat(reader, "", tb, files, &err))
	{
		status::fail("exFAT scan failed: " + err);
		return 1;
	}

	uint64_t totalBytes = tb.totalBytes;
	uint64_t nblk = totalBytes == 0 ? 1 : (totalBytes + BS - 1) / BS;
	size_t nrec = (size_t)((nblk + ENTRIES_PER_OFFSETRECORD - 1) / ENTRIES_PER_OFFSETRECORD);

	{
		char info[256];
		snprintf(info, sizeof(info), "%s: %zu files, %s raw, %llu blocks, LZ4-HC level %d, %d threads",
		         wide_to_utf8(inPathW).c_str(), files.size(),
		         status::fmt_gb((double)totalBytes).c_str(), (unsigned long long)nblk, level, nth);
		status::phase(info);
	}

	WinOutWriter out;
	if (!out.open(outPath))
		return 1;

	// Stream state: reads file bytes sequentially from the exFAT image.
	struct ExfatStream
	{
		const std::vector<std::pair<std::string, exfat::FileHandle>>& files;
		exfat::Reader& reader;
		size_t fileIdx = 0;
		uint64_t bytesReadTotal = 0;

		bool read_into(uint8_t* dst, size_t want)
		{
			size_t filled = 0;
			while (filled < want)
			{
				if (fileIdx >= files.size())
				{
					// Pad remainder of final 64 KiB block with zeros.
					memset(dst + filled, 0, want - filled);
					return true;
				}
				const auto& [name, fh] = files[fileIdx];
				uint64_t remaining = fh.size - bytesReadInFile;
				if (remaining == 0)
				{
					fileIdx++;
					continue;
				}
				size_t take = (size_t)std::min<uint64_t>(want - filled, remaining);
				if (!reader.ReadFile(fh, bytesReadInFile, dst + filled, take))
				{
					status::fail("Read failed in exFAT image at file " + name);
					return false;
				}
				filled += take;
				bytesReadInFile += take;
				bytesReadTotal += take;
				if (bytesReadInFile == fh.size)
				{
					fileIdx++;
					bytesReadInFile = 0;
				}
			}
			return true;
		}

		uint64_t bytesReadInFile = 0;
	} stream{files, reader};

	auto readBatchFn = [&](uint64_t b0, uint8_t* dst, size_t cap) -> bool
	{
		uint64_t b1 = std::min(nblk, b0 + BATCH);
		size_t bytes = (size_t)((b1 - b0) * BS);
		if (bytes > cap)
			return false;
		return stream.read_into(dst, bytes);
	};

	std::vector<uint32_t> osz(nblk);
	uint64_t rawBlocks = 0;
	auto t0 = std::chrono::steady_clock::now();

	BatchReader batchReader(readBatchFn, (size_t)BATCH, (size_t)BATCH * BS, 2, nblk);

	std::vector<std::vector<uint8_t>> enc(BATCH);
	std::vector<uint64_t> batchOffsets(BATCH);
	std::vector<uint32_t> batchSizes(BATCH, (uint32_t)BS);
	for (uint64_t i = 0; i < BATCH; i++)
		batchOffsets[i] = i * BS;

	tui::Dashboard* dash = nullptr;
	auto bar = make_progress("Packing exFAT", (double)totalBytes, &dash);
	struct DashGuard { tui::Dashboard* p; ~DashGuard() { delete p; } } dashGuard{dash};

	for (uint64_t b0 = 0; b0 < nblk; b0 += BATCH)
	{
		uint64_t batchIdx = b0 / BATCH;
		const uint8_t* in = batchReader.get(batchIdx);
		if (!in)
		{
			bar.cancel();
			status::fail("Read failed while packing exFAT image");
			out.abort_and_delete();
			return 1;
		}
		uint64_t b1 = std::min(nblk, b0 + BATCH);
		uint64_t cnt = b1 - b0;
		if (!lz4_compress_blocks(in, batchOffsets, batchSizes, false, cnt, level, nth, opts.verify, enc))
		{
			bar.cancel();
			out.abort_and_delete();
			return 1;
		}
		batchReader.release(batchIdx);
		for (uint64_t i = 0; i < cnt; i++)
		{
			auto& o = enc[i];
			osz[b0 + i] = (uint32_t)o.size();
			if (o.size() == BS)
				rawBlocks++;
			if (!out.write_hashed(o.data(), o.size()))
			{
				bar.cancel();
				out.abort_and_delete();
				return 1;
			}
		}
		bar.update(std::min(b1 * BS, totalBytes));
		{
			char stats[192];
			snprintf(stats, sizeof(stats), "%llu / %llu blocks  |  %llu stored raw  |  out %s",
			         (unsigned long long)b1, (unsigned long long)nblk,
			         (unsigned long long)rawBlocks, status::fmt_bytes((double)out.opos).c_str());
			bar.set_stats(stats);
		}
	}

	if (stream.bytesReadTotal != totalBytes)
	{
		bar.cancel();
		char buf[192];
		snprintf(buf, sizeof(buf), "Read %llu bytes but expected %llu",
		         (unsigned long long)stream.bytesReadTotal, (unsigned long long)totalBytes);
		status::fail(buf);
		out.abort_and_delete();
		return 1;
	}

	Footer nf{};
	auto writeTreeAndNames = [&](Footer& dstFooter) -> bool
	{
		// 1. Name table
		dstFooter.sectionNames.offset = out.opos;
		std::vector<uint32_t> nameOffsets(tb.nodeNames.size());
		uint32_t curNameOff = 0;
		for (size_t i = 0; i < tb.nodeNames.size(); i++)
		{
			nameOffsets[i] = curNameOff;
			std::string_view name = tb.nodeNames[i];
			if (name.size() > 0x7FFF)
			{
				fprintf(stderr, "node name too long (%zu chars, max %d): %.*s\n",
				        name.size(), 0x7FFF, (int)std::min<size_t>(name.size(), 120), name.data());
				return false;
			}
			if (name.size() >= 0x80)
			{
				uint8_t hdr[2] = {(uint8_t)((name.size() & 0x7F) | 0x80), (uint8_t)(name.size() >> 7)};
				if (!out.write_hashed(hdr, 2))
					return false;
				curNameOff += 2;
			}
			else
			{
				uint8_t hdr[1] = {(uint8_t)(name.size() & 0x7F)};
				if (!out.write_hashed(hdr, 1))
					return false;
				curNameOff += 1;
			}
			if (!out.write_hashed(name.data(), name.size()))
				return false;
			curNameOff += (uint32_t)name.size();
		}
		dstFooter.sectionNames.size = out.opos - dstFooter.sectionNames.offset;

		// 2. File tree (BFS, lexicographically sorted per directory)
		std::queue<PackNode*> q;
		q.push(&tb.root);
		uint32_t currentIndex = 1;
		while (!q.empty())
		{
			PackNode* node = q.front();
			q.pop();
			if (node->isFile)
			{
				node->nodeStartIndex = 0xFFFFFFFFu;
				continue;
			}
			std::sort(node->subnodes.begin(), node->subnodes.end(),
			          [&](PackNode* a, PackNode* b)
			          {
				          return CompareNodeName(tb.nodeNames[a->nameIndex], tb.nodeNames[b->nameIndex]) > 0;
			          });
			node->nodeStartIndex = currentIndex;
			currentIndex += (uint32_t)node->subnodes.size();
			for (PackNode* c : node->subnodes)
				q.push(c);
		}

		dstFooter.sectionFileTree.offset = out.opos;
		q.push(&tb.root);
		while (!q.empty())
		{
			PackNode* node = q.front();
			q.pop();
			FileDirectoryEntry tmp{};
			tmp.SetTypeAndNameOffset(node->isFile, node == &tb.root ? 0x7FFFFFFFu : nameOffsets[node->nameIndex]);
			if (node->isFile)
			{
				tmp.SetFileOffset(node->fileOffset);
				tmp.SetFileSize(node->fileSize);
			}
			else
			{
				tmp.directoryRecord.nodeStartIndex = node->nodeStartIndex;
				tmp.directoryRecord.count = (uint32_t)node->subnodes.size();
				tmp.directoryRecord._reserved = 0;
			}
			FileDirectoryEntry::Serialize(&tmp, 1, &tmp);
			if (!out.write_hashed(&tmp, sizeof(tmp)))
				return false;
			for (PackNode* c : node->subnodes)
				q.push(c);
		}
		dstFooter.sectionFileTree.size = out.opos - dstFooter.sectionFileTree.offset;

		// 3. Empty metadata sections
		dstFooter.sectionMetaDirectory = {out.opos, 0};
		dstFooter.sectionMetaData = {out.opos, 0};
		return true;
	};

	status::phase("Writing name table, file tree and footer...");
	if (!write_offset_records_and_footer(out, nf, osz, nblk, nrec, writeTreeAndNames))
	{
		bar.cancel();
		out.abort_and_delete();
		return 1;
	}
	double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	double pct = totalBytes ? (100.0 * out.opos / totalBytes) : 0.0;
	char buf[256];
	snprintf(buf, sizeof(buf),
	         "Done: %s raw -> %s KYL4 (%.1f%%), %llu blocks stored raw, %s total (%s)",
	         status::fmt_gb((double)totalBytes).c_str(), status::fmt_gb((double)out.opos).c_str(),
	         pct, (unsigned long long)rawBlocks, status::fmt_duration(total).c_str(),
	         status::fmt_rate(totalBytes / std::max(total, 1e-6)).c_str());
	bar.finish(buf);
	return 0;
}

// --- FFPFSC image -> KYL4 .lz4.zar packer --------------------------------------
//
// Reads an FFPFSC (PFS-wrapped PFSC) image, decodes its PFSC payload on demand,
// and streams the inner exFAT filesystem through the same LZ4-HC/KYL4 pipeline.
// No intermediate extraction: blocks are zlib-inflated 64 KiB at a time.

static int pack_ffpfsc(const std::wstring& inPathW, const std::wstring& outPath, int level, int nth,
                       const ConvertOptions& opts)
{
	ffpfsc::Reader ffr;
	std::string err;
	status::phase("Opening FFPFSC image...");
	if (!ffr.Open(inPathW, &err))
	{
		status::fail("Cannot open FFPFSC image: " + err);
		return 1;
	}
	{
		char info[256];
		snprintf(info, sizeof(info), "FFPFSC: %llu PFSC blocks, %s logical payload",
		         (unsigned long long)ffr.BlockCount(), status::fmt_gb((double)ffr.LogicalLength()).c_str());
		status::phase(info);
	}

	// Get the inner exFAT through the decoded PFSC source.
	exfat::ImageSource* src = ffr.AsExfatSource(&err);
	if (!src)
	{
		status::fail("FFPFSC inner filesystem: " + err);
		return 1;
	}
	exfat::Reader ex;
	if (!ex.OpenSource(*src, &err))
	{
		status::fail("Cannot open inner exFAT from FFPFSC: " + err);
		return 1;
	}

	// Enumerate the inner exFAT into the tree + flat file list.
	TreeBuilder tb;
	std::vector<std::pair<std::string, exfat::FileHandle>> files;
	status::phase("Scanning inner exFAT...");
	if (!enumerate_exfat(ex, "", tb, files, &err))
	{
		status::fail("exFAT scan failed: " + err);
		return 1;
	}

	uint64_t totalBytes = tb.totalBytes;
	uint64_t nblk = totalBytes == 0 ? 1 : (totalBytes + BS - 1) / BS;
	size_t nrec = (size_t)((nblk + ENTRIES_PER_OFFSETRECORD - 1) / ENTRIES_PER_OFFSETRECORD);

	{
		char info[256];
		snprintf(info, sizeof(info), "%s: %zu files, %s raw, %llu blocks, LZ4-HC level %d, %d threads",
		         wide_to_utf8(inPathW).c_str(), files.size(),
		         status::fmt_gb((double)totalBytes).c_str(), (unsigned long long)nblk, level, nth);
		status::phase(info);
	}

	WinOutWriter out;
	if (!out.open(outPath))
		return 1;

	// Stream state: reads file bytes sequentially from the inner exFAT.
	struct ExfatStream
	{
		const std::vector<std::pair<std::string, exfat::FileHandle>>& files;
		exfat::Reader& reader;
		size_t fileIdx = 0;
		uint64_t bytesReadInFile = 0;
		uint64_t bytesReadTotal = 0;

		bool read_into(uint8_t* dst, size_t want)
		{
			size_t filled = 0;
			while (filled < want)
			{
				if (fileIdx >= files.size())
				{
					memset(dst + filled, 0, want - filled);
					return true;
				}
				const auto& [name, fh] = files[fileIdx];
				uint64_t remaining = fh.size - bytesReadInFile;
				if (remaining == 0)
				{
					fileIdx++;
					continue;
				}
				size_t take = (size_t)std::min<uint64_t>(want - filled, remaining);
				if (!reader.ReadFile(fh, bytesReadInFile, dst + filled, take))
				{
					status::fail("Read failed in inner exFAT at file " + name);
					return false;
				}
				filled += take;
				bytesReadInFile += take;
				bytesReadTotal += take;
				if (bytesReadInFile == fh.size)
				{
					fileIdx++;
					bytesReadInFile = 0;
				}
			}
			return true;
		}
	} stream{files, ex};

	auto readBatchFn = [&](uint64_t b0, uint8_t* dst, size_t cap) -> bool
	{
		uint64_t b1 = std::min(nblk, b0 + BATCH);
		size_t bytes = (size_t)((b1 - b0) * BS);
		if (bytes > cap)
			return false;
		return stream.read_into(dst, bytes);
	};

	std::vector<uint32_t> osz(nblk);
	uint64_t rawBlocks = 0;
	auto t0 = std::chrono::steady_clock::now();

	BatchReader batchReader(readBatchFn, (size_t)BATCH, (size_t)BATCH * BS, 2, nblk);

	std::vector<std::vector<uint8_t>> enc(BATCH);
	std::vector<uint64_t> batchOffsets(BATCH);
	std::vector<uint32_t> batchSizes(BATCH, (uint32_t)BS);
	for (uint64_t i = 0; i < BATCH; i++)
		batchOffsets[i] = i * BS;

	tui::Dashboard* dash = nullptr;
	auto bar = make_progress("Packing FFPFSC", (double)totalBytes, &dash);
	struct DashGuard { tui::Dashboard* p; ~DashGuard() { delete p; } } dashGuard{dash};

	for (uint64_t b0 = 0; b0 < nblk; b0 += BATCH)
	{
		uint64_t batchIdx = b0 / BATCH;
		const uint8_t* in = batchReader.get(batchIdx);
		if (!in)
		{
			bar.cancel();
			status::fail("Read failed while packing FFPFSC image");
			out.abort_and_delete();
			return 1;
		}
		uint64_t b1 = std::min(nblk, b0 + BATCH);
		uint64_t cnt = b1 - b0;
		if (!lz4_compress_blocks(in, batchOffsets, batchSizes, false, cnt, level, nth, opts.verify, enc))
		{
			bar.cancel();
			out.abort_and_delete();
			return 1;
		}
		batchReader.release(batchIdx);
		for (uint64_t i = 0; i < cnt; i++)
		{
			auto& o = enc[i];
			osz[b0 + i] = (uint32_t)o.size();
			if (o.size() == BS)
				rawBlocks++;
			if (!out.write_hashed(o.data(), o.size()))
			{
				bar.cancel();
				out.abort_and_delete();
				return 1;
			}
		}
		bar.update(std::min(b1 * BS, totalBytes));
		{
			char stats[192];
			snprintf(stats, sizeof(stats), "%llu / %llu blocks  |  %llu stored raw  |  out %s",
			         (unsigned long long)b1, (unsigned long long)nblk,
			         (unsigned long long)rawBlocks, status::fmt_bytes((double)out.opos).c_str());
			bar.set_stats(stats);
		}
	}

	if (stream.bytesReadTotal != totalBytes)
	{
		bar.cancel();
		char buf[192];
		snprintf(buf, sizeof(buf), "Read %llu bytes but expected %llu",
		         (unsigned long long)stream.bytesReadTotal, (unsigned long long)totalBytes);
		status::fail(buf);
		out.abort_and_delete();
		return 1;
	}

	Footer nf{};
	auto writeTreeAndNames = [&](Footer& dstFooter) -> bool
	{
		dstFooter.sectionNames.offset = out.opos;
		std::vector<uint32_t> nameOffsets(tb.nodeNames.size());
		uint32_t curNameOff = 0;
		for (size_t i = 0; i < tb.nodeNames.size(); i++)
		{
			nameOffsets[i] = curNameOff;
			std::string_view name = tb.nodeNames[i];
			if (name.size() > 0x7FFF)
			{
				fprintf(stderr, "node name too long (%zu chars, max %d): %.*s\n",
				        name.size(), 0x7FFF, (int)std::min<size_t>(name.size(), 120), name.data());
				return false;
			}
			if (name.size() >= 0x80)
			{
				uint8_t hdr[2] = {(uint8_t)((name.size() & 0x7F) | 0x80), (uint8_t)(name.size() >> 7)};
				if (!out.write_hashed(hdr, 2))
					return false;
				curNameOff += 2;
			}
			else
			{
				uint8_t hdr[1] = {(uint8_t)(name.size() & 0x7F)};
				if (!out.write_hashed(hdr, 1))
					return false;
				curNameOff += 1;
			}
			if (!out.write_hashed(name.data(), name.size()))
				return false;
			curNameOff += (uint32_t)name.size();
		}
		dstFooter.sectionNames.size = out.opos - dstFooter.sectionNames.offset;

		std::queue<PackNode*> q;
		q.push(&tb.root);
		uint32_t currentIndex = 1;
		while (!q.empty())
		{
			PackNode* node = q.front();
			q.pop();
			if (node->isFile)
			{
				node->nodeStartIndex = 0xFFFFFFFFu;
				continue;
			}
			std::sort(node->subnodes.begin(), node->subnodes.end(),
			          [&](PackNode* a, PackNode* b)
			          {
				          return CompareNodeName(tb.nodeNames[a->nameIndex], tb.nodeNames[b->nameIndex]) > 0;
			          });
			node->nodeStartIndex = currentIndex;
			currentIndex += (uint32_t)node->subnodes.size();
			for (PackNode* c : node->subnodes)
				q.push(c);
		}

		dstFooter.sectionFileTree.offset = out.opos;
		q.push(&tb.root);
		while (!q.empty())
		{
			PackNode* node = q.front();
			q.pop();
			FileDirectoryEntry tmp{};
			tmp.SetTypeAndNameOffset(node->isFile, node == &tb.root ? 0x7FFFFFFFu : nameOffsets[node->nameIndex]);
			if (node->isFile)
			{
				tmp.SetFileOffset(node->fileOffset);
				tmp.SetFileSize(node->fileSize);
			}
			else
			{
				tmp.directoryRecord.nodeStartIndex = node->nodeStartIndex;
				tmp.directoryRecord.count = (uint32_t)node->subnodes.size();
				tmp.directoryRecord._reserved = 0;
			}
			FileDirectoryEntry::Serialize(&tmp, 1, &tmp);
			if (!out.write_hashed(&tmp, sizeof(tmp)))
				return false;
			for (PackNode* c : node->subnodes)
				q.push(c);
		}
		dstFooter.sectionFileTree.size = out.opos - dstFooter.sectionFileTree.offset;

		dstFooter.sectionMetaDirectory = {out.opos, 0};
		dstFooter.sectionMetaData = {out.opos, 0};
		return true;
	};

	status::phase("Writing name table, file tree and footer...");
	if (!write_offset_records_and_footer(out, nf, osz, nblk, nrec, writeTreeAndNames))
	{
		bar.cancel();
		out.abort_and_delete();
		return 1;
	}
	double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	double pct = totalBytes ? (100.0 * out.opos / totalBytes) : 0.0;
	char buf[256];
	snprintf(buf, sizeof(buf),
	         "Done: %s raw -> %s KYL4 (%.1f%%), %llu blocks stored raw, %s total (%s)",
	         status::fmt_gb((double)totalBytes).c_str(), status::fmt_gb((double)out.opos).c_str(),
	         pct, (unsigned long long)rawBlocks, status::fmt_duration(total).c_str(),
	         status::fmt_rate(totalBytes / std::max(total, 1e-6)).c_str());
	bar.finish(buf);
	return 0;
}

// --- UFS2 (FFPKG) image -> KYL4 .lz4.zar packer --------------------------------
//
// Reads a UFS2 filesystem image (FFPKG) and streams every file through the same
// LZ4-HC/KYL4 pipeline. No intermediate extraction: files are read block-by-block
// through the FFS pointer tree on demand.

// Recursively enumerate a UFS2 image into the tree + flat file list.
static bool enumerate_ufs2(ufs2::Reader& r, const std::string& prefix, TreeBuilder& tb,
                           std::vector<std::pair<std::string, ufs2::FileHandle>>& files,
                           std::string* err)
{
	std::vector<ufs2::DirectoryEntry> entries;
	if (!r.ListDirectory(prefix, entries, err))
		return false;
	for (const auto& e : entries)
	{
		std::string full = prefix.empty() ? e.name : prefix + "/" + e.name;
		if (e.isDirectory)
		{
			if (!tb.add_dir(full))
			{
				if (err) *err = "failed to register directory: " + full;
				return false;
			}
			if (!enumerate_ufs2(r, full, tb, files, err))
				return false;
		}
		else
		{
			ufs2::FileHandle fh;
			if (!r.OpenFile(full, &fh, err))
				return false;
			if (!tb.add_file(full, fs::path(), e.size))
			{
				if (err) *err = "failed to register file: " + full;
				return false;
			}
			files.push_back({full, std::move(fh)});
		}
	}
	return true;
}

static int pack_ufs2(const std::wstring& inPathW, const std::wstring& outPath, int level, int nth,
                     const ConvertOptions& opts)
{
	ufs2::Reader reader;
	std::string err;
	status::phase("Opening UFS2 (FFPKG) image...");
	if (!reader.Open(inPathW, &err))
	{
		status::fail("Cannot open UFS2 image: " + err);
		return 1;
	}
	{
		char info[256];
		snprintf(info, sizeof(info), "UFS2: bsize=%u fsize=%u ncg=%u ipg=%u volname=%s",
		         reader.sb().bsize, reader.sb().fsize, reader.sb().ncg, reader.sb().ipg,
		         reader.sb().volname.c_str());
		status::phase(info);
	}

	TreeBuilder tb;
	std::vector<std::pair<std::string, ufs2::FileHandle>> files;
	status::phase("Scanning UFS2 image...");
	if (!enumerate_ufs2(reader, "", tb, files, &err))
	{
		status::fail("UFS2 scan failed: " + err);
		return 1;
	}

	uint64_t totalBytes = tb.totalBytes;
	uint64_t nblk = totalBytes == 0 ? 1 : (totalBytes + BS - 1) / BS;
	size_t nrec = (size_t)((nblk + ENTRIES_PER_OFFSETRECORD - 1) / ENTRIES_PER_OFFSETRECORD);

	{
		char info[256];
		snprintf(info, sizeof(info), "%s: %zu files, %s raw, %llu blocks, LZ4-HC level %d, %d threads",
		         wide_to_utf8(inPathW).c_str(), files.size(),
		         status::fmt_gb((double)totalBytes).c_str(), (unsigned long long)nblk, level, nth);
		status::phase(info);
	}

	WinOutWriter out;
	if (!out.open(outPath))
		return 1;

	// Stream state: reads file bytes sequentially from the UFS2 image.
	struct Ufs2Stream
	{
		const std::vector<std::pair<std::string, ufs2::FileHandle>>& files;
		ufs2::Reader& reader;
		size_t fileIdx = 0;
		uint64_t bytesReadInFile = 0;
		uint64_t bytesReadTotal = 0;

		bool read_into(uint8_t* dst, size_t want)
		{
			size_t filled = 0;
			while (filled < want)
			{
				if (fileIdx >= files.size())
				{
					memset(dst + filled, 0, want - filled);
					return true;
				}
				const auto& [name, fh] = files[fileIdx];
				uint64_t remaining = fh.size - bytesReadInFile;
				if (remaining == 0)
				{
					fileIdx++;
					continue;
				}
				size_t take = (size_t)std::min<uint64_t>(want - filled, remaining);
				if (!reader.ReadFile(fh, bytesReadInFile, dst + filled, take))
				{
					status::fail("Read failed in UFS2 image at file " + name);
					return false;
				}
				filled += take;
				bytesReadInFile += take;
				bytesReadTotal += take;
				if (bytesReadInFile == fh.size)
				{
					fileIdx++;
					bytesReadInFile = 0;
				}
			}
			return true;
		}
	} stream{files, reader};

	auto readBatchFn = [&](uint64_t b0, uint8_t* dst, size_t cap) -> bool
	{
		uint64_t b1 = std::min(nblk, b0 + BATCH);
		size_t bytes = (size_t)((b1 - b0) * BS);
		if (bytes > cap)
			return false;
		return stream.read_into(dst, bytes);
	};

	std::vector<uint32_t> osz(nblk);
	uint64_t rawBlocks = 0;
	auto t0 = std::chrono::steady_clock::now();

	BatchReader batchReader(readBatchFn, (size_t)BATCH, (size_t)BATCH * BS, 2, nblk);

	std::vector<std::vector<uint8_t>> enc(BATCH);
	std::vector<uint64_t> batchOffsets(BATCH);
	std::vector<uint32_t> batchSizes(BATCH, (uint32_t)BS);
	for (uint64_t i = 0; i < BATCH; i++)
		batchOffsets[i] = i * BS;

	tui::Dashboard* dash = nullptr;
	auto bar = make_progress("Packing UFS2", (double)totalBytes, &dash);
	struct DashGuard { tui::Dashboard* p; ~DashGuard() { delete p; } } dashGuard{dash};

	for (uint64_t b0 = 0; b0 < nblk; b0 += BATCH)
	{
		uint64_t batchIdx = b0 / BATCH;
		const uint8_t* in = batchReader.get(batchIdx);
		if (!in)
		{
			bar.cancel();
			status::fail("Read failed while packing UFS2 image");
			out.abort_and_delete();
			return 1;
		}
		uint64_t b1 = std::min(nblk, b0 + BATCH);
		uint64_t cnt = b1 - b0;
		if (!lz4_compress_blocks(in, batchOffsets, batchSizes, false, cnt, level, nth, opts.verify, enc))
		{
			bar.cancel();
			out.abort_and_delete();
			return 1;
		}
		batchReader.release(batchIdx);
		for (uint64_t i = 0; i < cnt; i++)
		{
			auto& o = enc[i];
			osz[b0 + i] = (uint32_t)o.size();
			if (o.size() == BS)
				rawBlocks++;
			if (!out.write_hashed(o.data(), o.size()))
			{
				bar.cancel();
				out.abort_and_delete();
				return 1;
			}
		}
		bar.update(std::min(b1 * BS, totalBytes));
		{
			char stats[192];
			snprintf(stats, sizeof(stats), "%llu / %llu blocks  |  %llu stored raw  |  out %s",
			         (unsigned long long)b1, (unsigned long long)nblk,
			         (unsigned long long)rawBlocks, status::fmt_bytes((double)out.opos).c_str());
			bar.set_stats(stats);
		}
	}

	if (stream.bytesReadTotal != totalBytes)
	{
		bar.cancel();
		char buf[192];
		snprintf(buf, sizeof(buf), "Read %llu bytes but expected %llu",
		         (unsigned long long)stream.bytesReadTotal, (unsigned long long)totalBytes);
		status::fail(buf);
		out.abort_and_delete();
		return 1;
	}

	Footer nf{};
	auto writeTreeAndNames = [&](Footer& dstFooter) -> bool
	{
		dstFooter.sectionNames.offset = out.opos;
		std::vector<uint32_t> nameOffsets(tb.nodeNames.size());
		uint32_t curNameOff = 0;
		for (size_t i = 0; i < tb.nodeNames.size(); i++)
		{
			nameOffsets[i] = curNameOff;
			std::string_view name = tb.nodeNames[i];
			if (name.size() > 0x7FFF)
			{
				fprintf(stderr, "node name too long (%zu chars, max %d): %.*s\n",
				        name.size(), 0x7FFF, (int)std::min<size_t>(name.size(), 120), name.data());
				return false;
			}
			if (name.size() >= 0x80)
			{
				uint8_t hdr[2] = {(uint8_t)((name.size() & 0x7F) | 0x80), (uint8_t)(name.size() >> 7)};
				if (!out.write_hashed(hdr, 2))
					return false;
				curNameOff += 2;
			}
			else
			{
				uint8_t hdr[1] = {(uint8_t)(name.size() & 0x7F)};
				if (!out.write_hashed(hdr, 1))
					return false;
				curNameOff += 1;
			}
			if (!out.write_hashed(name.data(), name.size()))
				return false;
			curNameOff += (uint32_t)name.size();
		}
		dstFooter.sectionNames.size = out.opos - dstFooter.sectionNames.offset;

		std::queue<PackNode*> q;
		q.push(&tb.root);
		uint32_t currentIndex = 1;
		while (!q.empty())
		{
			PackNode* node = q.front();
			q.pop();
			if (node->isFile)
			{
				node->nodeStartIndex = 0xFFFFFFFFu;
				continue;
			}
			std::sort(node->subnodes.begin(), node->subnodes.end(),
			          [&](PackNode* a, PackNode* b)
			          {
				          return CompareNodeName(tb.nodeNames[a->nameIndex], tb.nodeNames[b->nameIndex]) > 0;
			          });
			node->nodeStartIndex = currentIndex;
			currentIndex += (uint32_t)node->subnodes.size();
			for (PackNode* c : node->subnodes)
				q.push(c);
		}

		dstFooter.sectionFileTree.offset = out.opos;
		q.push(&tb.root);
		while (!q.empty())
		{
			PackNode* node = q.front();
			q.pop();
			FileDirectoryEntry tmp{};
			tmp.SetTypeAndNameOffset(node->isFile, node == &tb.root ? 0x7FFFFFFFu : nameOffsets[node->nameIndex]);
			if (node->isFile)
			{
				tmp.SetFileOffset(node->fileOffset);
				tmp.SetFileSize(node->fileSize);
			}
			else
			{
				tmp.directoryRecord.nodeStartIndex = node->nodeStartIndex;
				tmp.directoryRecord.count = (uint32_t)node->subnodes.size();
				tmp.directoryRecord._reserved = 0;
			}
			FileDirectoryEntry::Serialize(&tmp, 1, &tmp);
			if (!out.write_hashed(&tmp, sizeof(tmp)))
				return false;
			for (PackNode* c : node->subnodes)
				q.push(c);
		}
		dstFooter.sectionFileTree.size = out.opos - dstFooter.sectionFileTree.offset;

		dstFooter.sectionMetaDirectory = {out.opos, 0};
		dstFooter.sectionMetaData = {out.opos, 0};
		return true;
	};

	status::phase("Writing name table, file tree and footer...");
	if (!write_offset_records_and_footer(out, nf, osz, nblk, nrec, writeTreeAndNames))
	{
		bar.cancel();
		out.abort_and_delete();
		return 1;
	}
	double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	double pct = totalBytes ? (100.0 * out.opos / totalBytes) : 0.0;
	char buf[256];
	snprintf(buf, sizeof(buf),
	         "Done: %s raw -> %s KYL4 (%.1f%%), %llu blocks stored raw, %s total (%s)",
	         status::fmt_gb((double)totalBytes).c_str(), status::fmt_gb((double)out.opos).c_str(),
	         pct, (unsigned long long)rawBlocks, status::fmt_duration(total).c_str(),
	         status::fmt_rate(totalBytes / std::max(total, 1e-6)).c_str());
	bar.finish(buf);
	return 0;
}

// --- PS5 .pkg outer-PFS XTS decryption -----------------------------------------
//
// Packages built with a passcode (Packwright / LibProsperoPKG) encrypt the OUTER PFS:
// every 64 KiB block is one AES-XTS-128 data unit. The superblock block is stored plain;
// filesystem-metadata blocks (dinode table, directory blocks) use tweak = blockIndex | bit47,
// and file-data blocks use the plain block index. The key ladder is the same as the inner
// image's: EKPFS = H(H(idx=1)||H(contentId padded 48)||passcode) with SHA3-256, then
// PfsGenEncKey(EKPFS, seed, newCrypt=true) where seed is the 16 bytes at superblock+0x370.
// A plaintext outer PFS carries the marker seed "PPRPLAIN-NOAUTH!" and needs no decryption.
struct OuterXtsSource : pfs::ImageSource
{
	plat::Handle file;
	uint64_t pfsOff;
	uint32_t blockSize;
	uint64_t sbBlock;                       // block index of the (plain) superblock
	std::vector<uint8_t> kinds;             // 0=Data(plain tweak) 1=Signed(bit47) 2=Plain
	pkgcrypto::AesXtsDecrypt xts;
	mutable std::vector<uint8_t> blk;       // scratch for one decrypted block

	OuterXtsSource(plat::Handle f, uint64_t pfsOff, uint64_t sbOff, uint32_t blockSize,
	               const std::string& contentId, const uint8_t seed[16], uint64_t totalBlocks)
		: file(f), pfsOff(pfsOff), blockSize(blockSize), sbBlock((sbOff - pfsOff) / blockSize)
	{
		kinds.assign((size_t)totalBlocks, 1);          // default: Signed metadata
		if (sbBlock < kinds.size())
			kinds[sbBlock] = 2;                        // superblock block is plain
		std::array<uint8_t, 32> ekpfs{};
		pkgcrypto::DeriveEkpfs(contentId, pkgcrypto::kDefaultDebugPasscode, true, 1, ekpfs);
		pkgcrypto::XtsKeys keys{};
		pkgcrypto::DeriveXtsKeys(ekpfs, seed, true, keys);
		xts.Open(keys.tweakKey.data(), keys.dataKey.data());
		blk.resize(blockSize);
	}

	bool ReadAt(uint64_t off, void* buf, size_t n) override;
	void MarkData(uint64_t firstBlock, uint64_t lastBlockExclusive)
	{
		for (uint64_t b = firstBlock; b < lastBlockExclusive && b < kinds.size(); ++b)
			if (kinds[b] == 1)
				kinds[b] = 0;
	}
};

inline bool OuterXtsSource::ReadAt(uint64_t off, void* buf, size_t n)
{
	uint8_t* out = (uint8_t*)buf;
	// Local scratch (not the shared `blk` member) so concurrent decode workers can call this
	// safely; plat::read_at is positional and thread-safe.
	std::vector<uint8_t> blk(blockSize);
	while (n > 0)
	{
		// Block index is relative to the PFS image base; `off` is an absolute file offset.
		uint64_t block = (off - pfsOff) / blockSize;
		uint32_t inside = (uint32_t)((off - pfsOff) % blockSize);
		uint32_t take = (uint32_t)std::min<size_t>(n, blockSize - inside);
		if (!plat::read_at(file, blk.data(), blockSize, pfsOff + block * blockSize))
			return false;
		if (kinds[block] != 2)
		{
			uint64_t sectorNum = (kinds[block] == 1) ? (block | 0x800000000000ull) : block;
			xts.DecryptSector(blk.data(), blockSize, sectorNum);
		}
		memcpy(out, blk.data() + inside, take);
		out += take;
		off += take;
		n -= take;
	}
	return true;
}
//
// Opens a debug .pkg, walks its outer PFS to find pfs_image.dat + naps_pkg_layout.dat, reconstructs
// the logical inner PFS image lazily (NAPS layout + Kraken decode via pkg_inner.h), enumerates the
// game files through the simplified inner-PFS walker (pfs::InnerReader), and streams them through
// the same LZ4-HC/KYL4 pipeline as the other image packers. No temp files: spans are decoded on
// demand with a small cache, so a multi-hundred-GB image costs only a few MB resident.
//
// The outer PFS must be plaintext (the "PPRPLAIN-NOAUTH!" seed); encrypted outer images are a
// separate path (phase 2, XtsImageSource). Retail packages are refused (console-provisioned key).

// Enumerate the inner PFS file tree into the KYL4 tree builder + a flat file list.
static bool enumerate_pkg(pfs::InnerReader& reader, TreeBuilder& tb,
                          std::vector<pfs::InnerFile>& files, std::string* err)
{
	// Directories first (so add_dir registers parents before add_file references them), then files.
	// InnerReader already walked in order and recorded directories before the files beneath them,
	// but add_file requires the parent directory to exist, so register every directory up front.
	for (const std::string& d : reader.directories())
	{
		if (!tb.add_dir(d))
		{
			if (err) *err = "failed to register directory: " + d;
			return false;
		}
	}
	for (const pfs::InnerFile& f : reader.files())
	{
		if (!tb.add_file(f.path, fs::path(), f.size))
		{
			if (err) *err = "failed to register file: " + f.path;
			return false;
		}
		files.push_back(f);
	}
	return true;
}

// Probe the outer PFS for the inner-image files, trying plaintext and XTS-decrypted
// opens and both superblock-offset variants. Returns true and fills the nodes on success.
static bool ProbeOuterPfs(pkg::Reader& r, plat::Handle pkgFile, pfs::Node* naps, pfs::Node* image)
{
	pfs::FileImageSource src(pkgFile);
	for (int variant = 0; variant < 4; ++variant)
	{
		pfs::Reader rd;
		uint64_t sbOff = variant == 0 ? r.fih().superblockOffset
		                 : variant == 1 ? r.fih().pfsOffset
		                                 : 0;
		bool dec = variant != 3;
		if (!rd.OpenSource(src, r.fih().pfsOffset, sbOff, dec, nullptr))
			continue;
		if (rd.GetFile("naps_pkg_layout.dat", naps) && rd.GetFile("pfs_image.dat", image))
			return true;
	}
	return false;
}

static int pack_pkg(const std::wstring& inPathW, const std::wstring& outPath, int level, int nth,
                    const ConvertOptions& opts)
{
	pkg::Reader pkgReader;
	std::string err;
	status::phase("Opening PS5 package...");
	if (!pkgReader.Open(inPathW, &err))
	{
		status::fail("Cannot read package: " + err);
		return 1;
	}
	if (pkgReader.fih().isRetail())
	{
		status::fail("Retail packages cannot be converted (console-provisioned key).");
		return 1;
	}

	// Open the outer PFS (plaintext for the packages this tool targets). The package file is
	// re-opened for positional reads by the outer PFS image source.
	plat::Handle pkgFile = plat::open_ro(inPathW);
	if (pkgFile == plat::kInvalid)
	{
		status::fail("Cannot open package file for PFS reads");
		return 1;
	}
	// The outer PFS is plaintext when its superblock carries the marker seed
	// "PPRPLAIN-NOAUTH!"; packages built with a passcode encrypt it block-by-block
	// (XTS). Pick the source accordingly.
	uint8_t outerSeed[16]{};
	plat::read_at(pkgFile, outerSeed, sizeof(outerSeed), pkgReader.fih().superblockOffset + 0x370);
	const bool outerPlain = memcmp(outerSeed, "PPRPLAIN-NOAUTH!", 16) == 0;

	pfs::FileImageSource outerSource(pkgFile);
	OuterXtsSource* outerXts = nullptr;
	std::unique_ptr<OuterXtsSource> outerXtsOwn;
	pfs::Reader outer;
	pfs::Reader* outerP = &outer;
	uint32_t outerBlockSize = 65536;
	{
		uint8_t sb[0x400]{};
		plat::read_at(pkgFile, sb, sizeof(sb), pkgReader.fih().superblockOffset);
		memcpy(&outerBlockSize, sb + 0x20, 4);
	}
	if (outerPlain)
	{
		if (!outer.OpenSource(outerSource, pkgReader.fih().pfsOffset, pkgReader.fih().superblockOffset,
		                      true, &err))
		{
			status::fail("Cannot open outer PFS: " + err);
			::plat::close(pkgFile);
			return 1;
		}
	}
	else
	{
		uint64_t totalBlocks = pkgReader.fih().pfsSize / outerBlockSize;
		outerXtsOwn = std::make_unique<OuterXtsSource>(pkgFile, pkgReader.fih().pfsOffset,
		                 pkgReader.fih().superblockOffset, outerBlockSize, pkgReader.contentId(),
		                 outerSeed, totalBlocks);
		outerXts = outerXtsOwn.get();
		if (!outer.OpenSource(*outerXts, pkgReader.fih().pfsOffset, pkgReader.fih().superblockOffset,
		                      true, &err))
		{
			status::fail("Cannot open encrypted outer PFS: " + err);
			::plat::close(pkgFile);
			return 1;
		}
	}

	pfs::Node napsNode, imageNode;
	bool have = outer.GetFile("naps_pkg_layout.dat", &napsNode) &&
	            outer.GetFile("pfs_image.dat", &imageNode);
	if (have && outerXts)
	{
		// Only the inner image's data blocks use plain-tweak Data numbering; the layout file
		// (naps_pkg_layout.dat) is filesystem metadata and stays Signed.
		uint64_t first = imageNode.offset / outerBlockSize;
		uint64_t lastExclusive = (imageNode.offset + imageNode.size + outerBlockSize - 1) / outerBlockSize;
		if (getenv("KYL4_DBG"))
			fprintf(stderr, "[dbg] image off=%llu size=%llu blocks[%llu,%llu) naps off=%llu size=%llu sbBlock=%llu\n",
			        (unsigned long long)imageNode.offset, (unsigned long long)imageNode.size,
			        (unsigned long long)first, (unsigned long long)lastExclusive,
			        (unsigned long long)napsNode.offset, (unsigned long long)napsNode.size,
			        (unsigned long long)outerXts->sbBlock);
		outerXts->MarkData(first, lastExclusive);
	}
	if (!have)
	{
		// Debug: list what the outer PFS actually contains.
		{
			uint8_t hb[64]{};
			plat::read_at(pkgFile, hb, 32, pkgReader.fih().pfsOffset);
			fprintf(stderr, "  pfsOffset magic: %02x %02x %02x %02x %02x %02x %02x %02x\n",
			        hb[0], hb[1], hb[2], hb[3], hb[4], hb[5], hb[6], hb[7]);
			plat::read_at(pkgFile, hb, 32, pkgReader.fih().superblockOffset);
			fprintf(stderr, "  sbOffset magic: %02x %02x %02x %02x %02x %02x %02x %02x\n",
			        hb[0], hb[1], hb[2], hb[3], hb[4], hb[5], hb[6], hb[7]);
			const auto& ns = outerP->nodes();
			for (size_t i = 1; i < ns.size() && i < 40; ++i)
				fprintf(stderr, "  outer node %zu: %s\n", i, ns[i].name.c_str());
		}
		status::fail("Package has no inner game image (naps_pkg_layout.dat / pfs_image.dat missing) — metadata only.");
		::plat::close(pkgFile);
		return 4;
	}

	// Read the layout file (small) and parse it.
	std::vector<uint8_t> naps((size_t)napsNode.size);
	if (!outer.ReadFile(napsNode, 0, naps.data(), naps.size()))
	{
		status::fail("Cannot read naps_pkg_layout.dat");
		::plat::close(pkgFile);
		return 1;
	}
	if (getenv("KYL4_DBG"))
	{
		fprintf(stderr, "[dbg] naps off=%llu size=%llu needsBL=%d blockCount=%llu first16=",
		        (unsigned long long)napsNode.offset, (unsigned long long)napsNode.size,
		        (int)napsNode.needsBlockList, (unsigned long long)napsNode.blockCount);
		for (int i = 0; i < 16 && i < (int)naps.size(); i++) fprintf(stderr, "%02x", naps[i]);
		fprintf(stderr, "\n");
	}
	pkg_inner::Layout layout;
	if (!layout.Parse(naps.data(), naps.size(), &err))
	{
		status::fail("NAPS layout parse failed: " + err);
		::plat::close(pkgFile);
		return 1;
	}
	{
		char info[256];
		snprintf(info, sizeof(info), "Inner image: %s logical, %s stored, %d files",
		         status::fmt_gb((double)layout.uncompressedSize()).c_str(),
		         status::fmt_gb((double)imageNode.size).c_str(), layout.numFiles());
		status::phase(info);
	}

	// Build the inner mount over pfs_image.dat (read through the outer PFS).
	//
	// The inner image may be AES-XTS encrypted (PS5 debug packages). XtsSource wraps
	// the outer-PFS source and decrypts 4 KiB sectors on the fly; pack_pkg retries the
	// inner walk with each key combination until the inner PFS superblock validates.
	struct XtsSource : pfs::ImageSource {
		pfs::ImageSource& inner;
		pkgcrypto::AesXtsDecrypt xts;
		bool on = false;
		XtsSource(pfs::ImageSource& i) : inner(i) {}
		bool ReadAt(uint64_t off, void* buf, size_t n) override
		{
			if (!on || !xts.IsOpen())
				return inner.ReadAt(off, buf, n);
			// Decrypt sector-aligned; buffer partial sectors.
			static constexpr size_t SS = 4096;
			std::vector<uint8_t> tmp(n);
			if (!inner.ReadAt(off, tmp.data(), n))
				return false;
			uint64_t sec = off / SS;
			for (size_t i = 0; i < n; i += 16)
			{
				// XTS operates per sector; decrypt whole sectors into tmp.
			}
			uint64_t startSec = off / SS;
			uint64_t endSec = (off + n - 1) / SS;
			for (uint64_t s = startSec; s <= endSec; ++s)
			{
				size_t base = (size_t)((s - startSec) * SS);
				size_t len = (size_t)std::min<uint64_t>(SS, off + n - s * SS);
				if (!xts.DecryptSector(tmp.data() + base, len, s | 0x800000000000ull))
					return false;
			}
			memcpy(buf, tmp.data(), n);
			return true;
		}
	};

	struct OuterFileSource : pfs::ImageSource {
		pfs::Reader* reader;
		pfs::Node node;
		OuterFileSource(pfs::Reader* r, const pfs::Node& n) : reader(r), node(n) {}
		bool ReadAt(uint64_t off, void* buf, size_t n) override {
			return reader->ReadFile(node, off, buf, n);
		}
	} imageSrc(&outer, imageNode);

	XtsSource xtsSrc(imageSrc);
	pkg_inner::InnerMount mount;
	bool mounted = mount.Open(imageSrc, layout, &err);
	if (!mounted)
	{
		// Retry with XTS decryption over the key ladder (both newCrypt schemes, both
		// SHA candidates), per the package crypto spec.
		uint8_t seed[16]{};
		uint64_t seedOff = pkgReader.fih().pfsOffset + pkgReader.fih().superblockOffset + 0x370;
		bool haveSeed = plat::read_at(pkgFile, seed, sizeof(seed), seedOff);
		for (int sha3 = 1; sha3 >= 0 && !mounted; --sha3)
			for (int nc = 1; nc >= 0 && !mounted; --nc)
			{
				if (!haveSeed)
					break;
				std::array<uint8_t, 32> ekpfs{};
				if (!pkgcrypto::DeriveEkpfs(pkgReader.contentId(), pkgcrypto::kDefaultDebugPasscode,
				                            sha3 != 0, 1, ekpfs))
					continue;
				pkgcrypto::XtsKeys keys{};
				if (!pkgcrypto::DeriveXtsKeys(ekpfs, seed, nc != 0, keys))
					continue;
				xtsSrc.on = true;
				if (!xtsSrc.xts.Open(keys.tweakKey.data(), keys.dataKey.data()))
					continue;
				mounted = mount.Open(xtsSrc, layout, &err);
			}
	}
	if (!mounted)
	{
		status::fail("Inner mount reconstruction failed: " + err);
		::plat::close(pkgFile);
		return 1;
	}
	status::phase("Reconstructed inner image; locating filesystem...");

	// Walk the inner PFS file tree.
	pfs::InnerReader inner;
	if (!inner.Open(mount, mount.SuperblockOffset(), &err))
	{
		status::fail("Inner PFS walk failed: " + err);
		::plat::close(pkgFile);
		return 1;
	}

	// Enumerate into the tree builder + flat file list.
	TreeBuilder tb;
	std::vector<pfs::InnerFile> files;
	status::phase("Scanning inner filesystem...");
	if (!enumerate_pkg(inner, tb, files, &err))
	{
		status::fail("Inner scan failed: " + err);
		::plat::close(pkgFile);
		return 1;
	}

	if (getenv("KYL4_DBG") && !files.empty())
	{
		uint8_t head[32]{};
		bool ok = inner.ReadFile(files[0], 0, head, sizeof(head));
		fprintf(stderr, "[dbg] inner xts=%d files=%zu first='%s' read=%d head=%02x%02x%02x%02x%02x%02x%02x%02x\n",
		        (int)xtsSrc.on, files.size(), files[0].path.c_str(), (int)ok,
		        head[0], head[1], head[2], head[3], head[4], head[5], head[6], head[7]);
		for (const auto& f : files)
		{
			if (f.path.find("eboot") == std::string::npos)
				continue;
			uint8_t eh[16]{};
			bool eok = inner.ReadFile(f, 0, eh, sizeof(eh));
			fprintf(stderr, "[dbg] eboot '%s' logOff=%llu size=%llu read=%d head=%02x%02x%02x%02x%02x%02x%02x%02x\n",
			        f.path.c_str(), (unsigned long long)f.logicalOffset, (unsigned long long)f.size, (int)eok,
			        eh[0], eh[1], eh[2], eh[3], eh[4], eh[5], eh[6], eh[7]);
		}
	}

	if (getenv("KYL4_LIST"))
	{
		for (const auto& f : files)
			fprintf(stderr, "[list] %s\t%llu\n", f.path.c_str(), (unsigned long long)f.size);
		for (const std::string& d : inner.directories())
			fprintf(stderr, "[listd] %s\n", d.c_str());
	}

	// CNT metadata entries (param.json, icons, trophies, playgo, bindings, ...) live in the
	// package's metadata container, not the inner PFS. Packwright exposes them under sce_sys/
	// on extraction; do the same so the archive is a complete title folder. Container
	// bookkeeping ids are skipped. Encrypted entries are decrypted with the debug passcode.
	std::vector<std::vector<uint8_t>> metaBlobs;
	for (const auto& me : pkgReader.entries())
	{
		if (pkg::Reader::IsSystemEntryId(me.id) || me.dataSize == 0)
			continue;
		std::string name = pkg::Reader::EntryFileName(me.id);
		if (name.empty())
		{
			char b[32];
			snprintf(b, sizeof b, "entry_0x%04X.bin", me.id);
			name = b;
		}
		std::string rel = "sce_sys/" + name;
		std::vector<uint8_t> data;
		if (!pkgReader.ReadEntryData(me, pkgcrypto::kDefaultDebugPasscode, data))
		{
			status::warn("Could not read metadata entry 0x" + std::to_string(me.id) + " (" + name + ")");
			continue;
		}
		if (!tb.add_file(rel, fs::path(), data.size()))
		{
			status::fail("Failed to register metadata file: " + rel);
			::plat::close(pkgFile);
			return 1;
		}
		metaBlobs.push_back(std::move(data));
	}

	uint64_t totalBytes = tb.totalBytes;
	uint64_t nblk = totalBytes == 0 ? 1 : (totalBytes + BS - 1) / BS;
	size_t nrec = (size_t)((nblk + ENTRIES_PER_OFFSETRECORD - 1) / ENTRIES_PER_OFFSETRECORD);

	{
		char info[256];
		snprintf(info, sizeof(info), "%s: %zu files, %s raw, %llu blocks, LZ4-HC level %d, %d threads",
		         wide_to_utf8(inPathW).c_str(), files.size(),
		         status::fmt_gb((double)totalBytes).c_str(), (unsigned long long)nblk, level, nth);
		status::phase(info);
	}

	WinOutWriter out;
	if (!out.open(outPath))
	{
		::plat::close(pkgFile);
		return 1;
	}

	// Stream state: reads file bytes sequentially from the inner PFS.
	struct PkgStream
	{
		const std::vector<pfs::InnerFile>& files;
		pfs::InnerReader& reader;
		const std::vector<std::vector<uint8_t>>& meta;
		pkg_inner::InnerMount& mnt;
		size_t fileIdx = 0;
		uint64_t bytesReadInFile = 0;
		size_t metaIdx = 0;
		uint64_t metaRead = 0;
		uint64_t bytesReadTotal = 0;

		bool read_into(uint8_t* dst, size_t want)
		{
			// Kick off parallel decode of the spans ahead of the read cursor so the
			// worker pool stays busy while this batch is consumed.
			if (fileIdx < files.size())
				mnt.PrefetchAhead(files[fileIdx].logicalOffset + bytesReadInFile,
				                  64u * 1024u * 1024u);
			size_t filled = 0;
			while (filled < want)
			{
				if (fileIdx >= files.size())
				{
					// Inner PFS exhausted: serve the CNT metadata blobs next.
					if (metaIdx < meta.size())
					{
						const auto& m = meta[metaIdx];
						uint64_t remaining = m.size() - metaRead;
						size_t take = (size_t)std::min<uint64_t>(want - filled, remaining);
						memcpy(dst + filled, m.data() + metaRead, take);
						filled += take;
						metaRead += take;
						bytesReadTotal += take;
						if (metaRead == m.size()) { metaIdx++; metaRead = 0; }
						continue;
					}
					memset(dst + filled, 0, want - filled);
					return true;
				}
				const pfs::InnerFile& f = files[fileIdx];
				uint64_t remaining = f.size - bytesReadInFile;
				if (remaining == 0)
				{
					fileIdx++;
					bytesReadInFile = 0;
					continue;
				}
				size_t take = (size_t)std::min<uint64_t>(want - filled, remaining);
				if (!reader.ReadFile(f, bytesReadInFile, dst + filled, take))
				{
					status::fail("Read failed in inner image at file " + f.path);
					return false;
				}
				filled += take;
				bytesReadInFile += take;
				bytesReadTotal += take;
				if (bytesReadInFile == f.size)
				{
					fileIdx++;
					bytesReadInFile = 0;
				}
			}
			return true;
		}
	} stream{files, inner, metaBlobs, mount};

	auto readBatchFn = [&](uint64_t b0, uint8_t* dst, size_t cap) -> bool
	{
		uint64_t b1 = std::min(nblk, b0 + BATCH);
		size_t bytes = (size_t)((b1 - b0) * BS);
		if (bytes > cap)
			return false;
		return stream.read_into(dst, bytes);
	};

	std::vector<uint32_t> osz(nblk);
	uint64_t rawBlocks = 0;
	auto t0 = std::chrono::steady_clock::now();

	BatchReader batchReader(readBatchFn, (size_t)BATCH, (size_t)BATCH * BS, 2, nblk);

	std::vector<std::vector<uint8_t>> enc(BATCH);
	std::vector<uint64_t> batchOffsets(BATCH);
	std::vector<uint32_t> batchSizes(BATCH, (uint32_t)BS);
	for (uint64_t i = 0; i < BATCH; i++)
		batchOffsets[i] = i * BS;

	tui::Dashboard* dash = nullptr;
	auto bar = make_progress("Packing package", (double)totalBytes, &dash);
	struct DashGuard { tui::Dashboard* p; ~DashGuard() { delete p; } } dashGuard{dash};

	for (uint64_t b0 = 0; b0 < nblk; b0 += BATCH)
	{
		uint64_t batchIdx = b0 / BATCH;
		const uint8_t* in = batchReader.get(batchIdx);
		if (!in)
		{
			bar.cancel();
			status::fail("Read failed while packing package");
			out.abort_and_delete();
			::plat::close(pkgFile);
			return 1;
		}
		uint64_t b1 = std::min(nblk, b0 + BATCH);
		uint64_t cnt = b1 - b0;
		if (!lz4_compress_blocks(in, batchOffsets, batchSizes, false, cnt, level, nth, opts.verify, enc))
		{
			bar.cancel();
			out.abort_and_delete();
			::plat::close(pkgFile);
			return 1;
		}
		batchReader.release(batchIdx);
		for (uint64_t i = 0; i < cnt; i++)
		{
			auto& o = enc[i];
			osz[b0 + i] = (uint32_t)o.size();
			if (o.size() == BS)
				rawBlocks++;
			if (!out.write_hashed(o.data(), o.size()))
			{
				bar.cancel();
				out.abort_and_delete();
				::plat::close(pkgFile);
				return 1;
			}
		}
		bar.update(std::min(b1 * BS, totalBytes));
		{
			char stats[192];
			snprintf(stats, sizeof(stats), "%llu / %llu blocks  |  %llu stored raw  |  out %s",
			         (unsigned long long)b1, (unsigned long long)nblk,
			         (unsigned long long)rawBlocks, status::fmt_bytes((double)out.opos).c_str());
			bar.set_stats(stats);
		}
	}

	if (stream.bytesReadTotal != totalBytes)
	{
		bar.cancel();
		char buf[192];
		snprintf(buf, sizeof(buf), "Read %llu bytes but expected %llu",
		         (unsigned long long)stream.bytesReadTotal, (unsigned long long)totalBytes);
		status::fail(buf);
		out.abort_and_delete();
		::plat::close(pkgFile);
		return 1;
	}

	if (getenv("KYL4_DBG"))
		fprintf(stderr, "[dbg] post-data opos=%llu\n", (unsigned long long)out.opos);
	Footer nf{};
	auto writeTreeAndNames = [&](Footer& dstFooter) -> bool
	{
		// 1. Name table
		dstFooter.sectionNames.offset = out.opos;
		std::vector<uint32_t> nameOffsets(tb.nodeNames.size());
		uint32_t curNameOff = 0;
		for (size_t i = 0; i < tb.nodeNames.size(); i++)
		{
			nameOffsets[i] = curNameOff;
			std::string_view name = tb.nodeNames[i];
			if (name.size() > 0x7FFF)
			{
				fprintf(stderr, "node name too long (%zu chars, max %d): %.*s\n",
				        name.size(), 0x7FFF, (int)std::min<size_t>(name.size(), 120), name.data());
				return false;
			}
			if (name.size() >= 0x80)
			{
				uint8_t hdr[2] = {(uint8_t)((name.size() & 0x7F) | 0x80), (uint8_t)(name.size() >> 7)};
				if (!out.write_hashed(hdr, 2))
					return false;
				curNameOff += 2;
			}
			else
			{
				uint8_t hdr[1] = {(uint8_t)(name.size() & 0x7F)};
				if (!out.write_hashed(hdr, 1))
					return false;
				curNameOff += 1;
			}
			if (!out.write_hashed(name.data(), name.size()))
				return false;
			curNameOff += (uint32_t)name.size();
		}
		dstFooter.sectionNames.size = out.opos - dstFooter.sectionNames.offset;

		// 2. File tree (BFS, lexicographically sorted per directory)
		std::queue<PackNode*> q;
		q.push(&tb.root);
		uint32_t currentIndex = 1;
		while (!q.empty())
		{
			PackNode* node = q.front();
			q.pop();
			if (node->isFile)
			{
				node->nodeStartIndex = 0xFFFFFFFFu;
				continue;
			}
			std::sort(node->subnodes.begin(), node->subnodes.end(),
			          [&](PackNode* a, PackNode* b)
			          {
				          return CompareNodeName(tb.nodeNames[a->nameIndex], tb.nodeNames[b->nameIndex]) > 0;
			          });
			node->nodeStartIndex = currentIndex;
			currentIndex += (uint32_t)node->subnodes.size();
			for (PackNode* c : node->subnodes)
				q.push(c);
		}

		dstFooter.sectionFileTree.offset = out.opos;
		q.push(&tb.root);
		while (!q.empty())
		{
			PackNode* node = q.front();
			q.pop();
			FileDirectoryEntry tmp{};
			tmp.SetTypeAndNameOffset(node->isFile, node == &tb.root ? 0x7FFFFFFFu : nameOffsets[node->nameIndex]);
			if (node->isFile)
			{
				tmp.SetFileOffset(node->fileOffset);
				tmp.SetFileSize(node->fileSize);
			}
			else
			{
				tmp.directoryRecord.nodeStartIndex = node->nodeStartIndex;
				tmp.directoryRecord.count = (uint32_t)node->subnodes.size();
				tmp.directoryRecord._reserved = 0;
			}
			FileDirectoryEntry::Serialize(&tmp, 1, &tmp);
			if (!out.write_hashed(&tmp, sizeof(tmp)))
				return false;
			for (PackNode* c : node->subnodes)
				q.push(c);
		}
		dstFooter.sectionFileTree.size = out.opos - dstFooter.sectionFileTree.offset;

		// 3. Empty metadata sections
		dstFooter.sectionMetaDirectory = {out.opos, 0};
		dstFooter.sectionMetaData = {out.opos, 0};
		return true;
	};

	status::phase("Writing name table, file tree and footer...");
	if (!write_offset_records_and_footer(out, nf, osz, nblk, nrec, writeTreeAndNames))
	{
		bar.cancel();
		out.abort_and_delete();
		::plat::close(pkgFile);
		return 1;
	}
	::plat::close(pkgFile);

	// Invalid-package guard: re-read the finished archive and check its integrity
	// hash. A package whose outer PFS or inner image decodes badly can still produce
	// a structurally complete but corrupt archive; never leave that behind silently.
	// Off unless asked: runs only with --verify (KYL4_OUT_VERIFY=0 forces a skip).
	if (opts.verify && (getenv("KYL4_OUT_VERIFY") == nullptr || getenv("KYL4_OUT_VERIFY")[0] != '0'))
	{
		plat::Handle vh = plat::open_ro(outPath);
		if (vh == plat::kInvalid)
		{
			status::fail("Cannot re-open output for integrity check: " + wide_to_utf8(outPath));
			out.abort_and_delete();
			return 1;
		}
		uint64_t vsize = 0;
		bool vok = plat::file_size(vh, vsize) && vsize >= (uint64_t)sizeof(Footer);
		// The footer is stored big-endian; read the raw bytes then deserialize (bswap)
		// before comparing fields, else magic/version/totalSize read as byte-swapped.
		Footer vfRaw{};
		Footer vf{};
		if (vok)
			vok = plat::read_at(vh, &vfRaw, sizeof(vfRaw), vsize - sizeof(Footer));
		if (vok)
			Footer::Deserialize(&vfRaw, &vf);
		// The re-read + SHA-256 over the whole archive is single-threaded and slow on large
		// outputs; surface a phase so the TUI/CLI shows progress instead of a frozen bar.
		if (vok)
			status::phase("Verifying output integrity (SHA-256)...");
		bool valid = vok && vf.magic == Footer::kMagic &&
		            verify_zar_integrity(vh, vf, vsize);
		plat::close(vh);
		if (!valid)
		{
			status::fail("Produced archive failed its integrity check (invalid package content); "
			            "deleted " + wide_to_utf8(outPath) +
			            " [vsize=" + std::to_string(vsize) +
			            " totalSize=" + std::to_string(vf.totalSize) +
			            " footerSz=" + std::to_string((uint64_t)sizeof(Footer)) +
			            " magicOk=" + (vf.magic == Footer::kMagic ? "1" : "0") + "]");
			out.abort_and_delete();
			return 1;
		}
	}

	double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	double pct = totalBytes ? (100.0 * out.opos / totalBytes) : 0.0;
	char buf[256];
	snprintf(buf, sizeof(buf),
	         "Done: %s raw -> %s KYL4 (%.1f%%), %llu blocks stored raw, %s total (%s)",
	         status::fmt_gb((double)totalBytes).c_str(), status::fmt_gb((double)out.opos).c_str(),
	         pct, (unsigned long long)rawBlocks, status::fmt_duration(total).c_str(),
	         status::fmt_rate(totalBytes / std::max(total, 1e-6)).c_str());
	bar.finish(buf);
	return 0;
}

// --- PS5 .pkg (debug package) inspection --------------------------------------
//
// Reports the package's container structure and CNT metadata without extracting
// game content. Used for metadata-only packages (no inner game image). Packages
// WITH an inner image are converted by pack_pkg above.
static int inspect_pkg(const std::wstring& inPath)
{
	pkg::Reader r;
	std::string err;
	if (!r.Open(inPath, &err))
	{
		status::fail("Cannot read package: " + err);
		return 1;
	}

	char info[512];
	snprintf(info, sizeof(info),
	         "PS5 package (%s): %s, format v%u",
	         r.ContainerType().c_str(),
	         r.fih().isDebug() ? "debug" : (r.fih().isRetail() ? "retail" : "signed 0x%02x"),
	         r.fih().formatVersion);
	status::phase(info);
	if (!r.contentId().empty())
		status::phase("Content ID: " + r.contentId());

	size_t nEnc = 0;
	for (const auto& e : r.entries())
		if (e.encrypted)
			nEnc++;
	snprintf(info, sizeof(info), "%zu metadata entries (%zu encrypted)", r.entries().size(), nEnc);
	status::phase(info);

	// Version-1 containers carry no CNT, so HasGameContent is unknown: fall through
	// and let the outer-PFS probe (naps_pkg_layout.dat / pfs_image.dat) decide.
	if (!r.HasGameContent() && r.cntOffset() != 0 && !r.entries().empty())
	{
		status::warn("Package carries no extractable game content (metadata only).");
		status::warn("Nothing to pack; use a .ffpkg / .ffpfsc / .exfat image or a game folder instead.");
		// Distinct from success: the package was inspected but nothing was converted.
		// The TUI reports this as "inspected, nothing to pack" rather than "converted".
		return 4;
	}

	// CNT metadata claims game content: confirm the outer PFS actually carries the
	// inner image before handing off to pack_pkg.
	{
		plat::Handle pf = plat::open_ro(inPath);
		pfs::Node naps{}, image{};
		bool ok = pf != plat::kInvalid && ProbeOuterPfs(r, pf, &naps, &image);
		if (pf != plat::kInvalid)
			plat::close(pf);
		if (!ok)
		{
			uint8_t hb[16]{};
			plat::read_at(pf, hb, 16, r.fih().pfsOffset);
			fprintf(stderr, "  pfsOff %02x %02x %02x %02x sbOff ", hb[0], hb[1], hb[2], hb[3]);
			plat::read_at(pf, hb, 16, r.fih().superblockOffset);
			fprintf(stderr, "%02x %02x %02x %02x pfsOff=%llu sbOff=%llu\n",
			        hb[0], hb[1], hb[2], hb[3],
			        (unsigned long long)r.fih().pfsOffset, (unsigned long long)r.fih().superblockOffset);
			status::fail("Package metadata lists game content, but no inner game image was found in the "
			              "outer PFS (pfs_image.dat / naps_pkg_layout.dat). This package shape is not "
			              "supported by the direct converter.");
			status::fail("Extract the package contents with Packwright first, or use an already-extracted "
			              "dump folder / image.");
			return 1;
		}
	}
	return 0;
}

static std::wstring derive_default_output(const std::wstring& rawInPath, bool isDir, bool isExfat = false, bool isFfpfsc = false, bool isUfs2 = false, bool isPkg = false)
{
	std::wstring p = rawInPath;
	while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/'))
		p.pop_back();
	if (isDir)
	{
		if (p.size() <= 3 && p.find(L':') != std::wstring::npos)
			return p + (p.back() == L'\\' || p.back() == L'/' ? L"archive.lz4.zar" : L"\\archive.lz4.zar");
		return p + L".lz4.zar";
	}
	if (p.size() >= 8 && plat_wcsicmp(p.c_str() + p.size() - 8, L".lz4.zar") == 0)
		return p;
	// Strip known image/archive extensions before appending .lz4.zar.
	if (p.size() >= 4 && plat_wcsicmp(p.c_str() + p.size() - 4, L".zar") == 0)
		return p.substr(0, p.size() - 4) + L".lz4.zar";
	if (isExfat && p.size() >= 6 && plat_wcsicmp(p.c_str() + p.size() - 6, L".exfat") == 0)
		return p.substr(0, p.size() - 6) + L".lz4.zar";
	if (isFfpfsc && p.size() >= 7 && plat_wcsicmp(p.c_str() + p.size() - 7, L".ffpfsc") == 0)
		return p.substr(0, p.size() - 7) + L".lz4.zar";
	if (isUfs2 && p.size() >= 6 && plat_wcsicmp(p.c_str() + p.size() - 6, L".ffpkg") == 0)
		return p.substr(0, p.size() - 6) + L".lz4.zar";
	if (isPkg && p.size() >= 4 && plat_wcsicmp(p.c_str() + p.size() - 4, L".pkg") == 0)
		return p.substr(0, p.size() - 4) + L".lz4.zar";
	return p + L".lz4.zar";
}

// ---- pre-flight size / free-space checks ---------------------------------------
//
// A conversion that runs out of disk halfway through wastes all the compression
// time and leaves a partial archive. Before starting, we measure the raw input
// size, estimate the compressed output, and compare it against the free space on
// the output volume. The estimate is deliberately conservative: game data typically
// compresses to 40-60% with LZ4-HC, but incompressible data stays ~1:1, so we plan
// against a worst-case-ish ratio and only abort when free space is clearly
// insufficient (with a --no-space-check escape hatch).

// Conservative upper-bound estimate of the compressed output size, in bytes.
// LZ4-HC on game data usually reaches ~0.4-0.6x, but incompressible blocks fall
// back to raw + overhead. We use 0.75x as a realistic planning figure and add a
// small fixed overhead for the archive structure (offset records, names, tree,
// footer, SHA-256).
static uint64_t estimate_output_bytes(uint64_t rawBytes)
{
	// Structure overhead is tiny relative to multi-GB payloads; a fixed 16 MiB
	// covers offset records + name table + tree for very large archives.
	constexpr uint64_t kStructureOverhead = 16ull << 20;
	return (uint64_t)((double)rawBytes * 0.75) + kStructureOverhead;
}

// Sum the sizes of all regular files under `dir` (recursive, skipping symlinks and
// inaccessible entries). Returns false only if the root cannot be opened at all.
static bool dir_total_bytes(const fs::path& dir, uint64_t& outBytes)
{
	outBytes = 0;
	std::error_code ec;
	if (!fs::is_directory(dir, ec))
		return false;
	for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
	     it != fs::recursive_directory_iterator(); it.increment(ec))
	{
		if (ec)
			continue; // skip inaccessible entries
		if (it->is_symlink())
			continue;
		if (it->is_regular_file())
		{
			uint64_t sz = (uint64_t)it->file_size(ec);
			if (!ec)
				outBytes += sz;
		}
	}
	return true;
}

// Measure the raw input size for a pre-flight check. For a directory this is a
// fast recursive scan (stat only, no tree building); for a file it is O(1).
static bool measure_raw_bytes(const std::wstring& inPath, bool isDir, uint64_t& outBytes)
{
	if (isDir)
		return dir_total_bytes(fs::path(inPath), outBytes);
	std::error_code ec;
	uintmax_t sz = fs::file_size(inPath, ec);
	if (ec)
		return false;
	outBytes = (uint64_t)sz;
	return true;
}

// Check that the output volume has enough free space for the estimated archive.
// Returns true to proceed. Aborts (returns false) when free space is clearly
// insufficient; only warns when it is merely tight. `skip` disables the check
// entirely (--no-space-check).
static bool check_space_for_output(const std::wstring& outPath, uint64_t rawBytes, bool skip)
{
	if (skip)
		return true;
	std::error_code ec;

	// Resolve the directory that will hold the output. If the output's parent does
	// not exist yet, walk up to the nearest existing ancestor.
	fs::path outDir = fs::path(outPath).parent_path();
	while (!outDir.empty() && !fs::exists(outDir, ec))
		outDir = outDir.parent_path();
	if (outDir.empty())
		outDir = L".";

	uint64_t freeBytes = 0;
	std::wstring root = outDir.root_path().wstring();
	if (!plat::free_space(root, freeBytes))
	{
		// Non-fatal: we could not query the volume (network path, permissions).
		status::warn("Could not query free space on " + wide_to_utf8(root) + "; skipping space check");
		return true;
	}

	uint64_t est = estimate_output_bytes(rawBytes);
	uint64_t freeNow = freeBytes;

	// Announce the estimate so the user knows what to expect.
	{
		char buf[192];
		snprintf(buf, sizeof(buf), "Estimate: %s raw -> ~%s archive (LZ4-HC); %s free on output volume",
		         status::fmt_gb((double)rawBytes).c_str(),
		         status::fmt_gb((double)est).c_str(),
		         status::fmt_gb((double)freeNow).c_str());
		status::phase(buf);
	}

	if (est > freeNow)
	{
		char buf[192];
		snprintf(buf, sizeof(buf),
		         "Not enough free space: estimated ~%s archive but only %s free on %s. "
		         "Free up space or use --no-space-check to proceed anyway.",
		         status::fmt_gb((double)est).c_str(),
		         status::fmt_gb((double)freeNow).c_str(),
		         wide_to_utf8(root).c_str());
		status::fail(buf);
		return false;
	}

	// Tight margin: within 10% of the estimate. Warn but proceed — the estimate is
	// conservative, so this usually means the archive will fit.
	if ((double)(freeNow - est) < 0.10 * (double)est)
	{
		char buf[192];
		snprintf(buf, sizeof(buf),
		         "Free space (%s) is close to the estimated archive size (~%s); "
		         "the conversion may fail if the data compresses poorly.",
		         status::fmt_gb((double)freeNow).c_str(),
		         status::fmt_gb((double)est).c_str());
		status::warn(buf);
	}
	return true;
}

// Convert one input to a KYL4 .lz4.zar. Performs format detection, derives the
// output path (or uses an explicit one), announces it, guards against overwriting
// the input, and dispatches to the right pipeline. Returns the pipeline's exit
// code (0 = success). Shared by the CLI (single + --batch) and the TUI app.
//
//   explicitOut : if non-empty, write here instead of deriving a name.
//   autoOut     : true when the output name was derived (enables the overwrite
//                 prompt and the "(input filename...)" annotation).
//   promptOverwrite : ask before replacing an existing output (CLI single mode).
static int convert_one(const std::wstring& inPath, const std::wstring& explicitOut,
                       int level, int nth, const ConvertOptions& opts,
                       bool autoOut, bool promptOverwrite)
{
	std::error_code ec;
	bool isDir = fs::is_directory(inPath, ec);
	bool isFile = !isDir && fs::is_regular_file(inPath, ec);
	if (!isDir && !isFile)
	{
		status::fail("input not found: " + wide_to_utf8(inPath));
		return 1;
	}

	// Detect image formats among regular-file inputs.
	bool isExfat = false;
	bool isFfpfsc = false;
	bool isUfs2 = false;
	bool isPkg = false;
	if (isFile)
	{
		isExfat = is_exfat_image(inPath);
		if (!isExfat)
			isFfpfsc = is_ffpfsc_image(inPath);
		if (!isExfat && !isFfpfsc)
			isUfs2 = is_ufs2_image(inPath);
		if (!isExfat && !isFfpfsc && !isUfs2)
			isPkg = is_pkg_image(inPath);
	}
	if (isPkg)
	{
		// Probe the outer PFS: a package WITH an inner game image (pfs_image.dat) is converted by
		// pack_pkg; a metadata-only package (no inner image) is inspected (returns 4).
		bool hasInnerImage = false;
		{
			pkg::Reader probe;
			std::string perr;
			bool pok = probe.Open(inPath, &perr);
			if (getenv("KYL4_DBG"))
				fprintf(stderr, "[dbg] pkg dispatch: open=%d retail=%d pfsOff=%llu sbOff=%llu pfsSize=%llu cnt=%llu\n",
				        (int)pok, (int)probe.fih().isRetail(),
				        (unsigned long long)probe.fih().pfsOffset, (unsigned long long)probe.fih().superblockOffset,
				        (unsigned long long)probe.fih().pfsSize, (unsigned long long)probe.fih().cntOffset);
			if (pok && !probe.fih().isRetail())
			{
				plat::Handle pf = plat::open_ro(inPath);
					if (pf != plat::kInvalid)
					{
						uint8_t oseed[16]{};
						plat::read_at(pf, oseed, sizeof(oseed), probe.fih().superblockOffset + 0x370);
						const bool oplain = memcmp(oseed, "PPRPLAIN-NOAUTH!", 16) == 0;
						uint32_t obs = 65536;
						{ uint8_t sb[0x400]{}; plat::read_at(pf, sb, sizeof(sb), probe.fih().superblockOffset); memcpy(&obs, sb + 0x20, 4); }
						pfs::FileImageSource ps(pf);
						std::unique_ptr<OuterXtsSource> xtsOwn;
						pfs::ImageSource* src = &ps;
						if (!oplain)
						{
							xtsOwn = std::make_unique<OuterXtsSource>(pf, probe.fih().pfsOffset,
							        probe.fih().superblockOffset, obs, probe.contentId(), oseed,
							        probe.fih().pfsSize / obs);
							src = xtsOwn.get();
						}
						pfs::Reader po;
						if (po.OpenSource(*src, probe.fih().pfsOffset, probe.fih().superblockOffset, true, &perr))
						{
							pfs::Node n;
							hasInnerImage = po.GetFile("pfs_image.dat", &n) && po.GetFile("naps_pkg_layout.dat", &n);
						}
						else if (getenv("KYL4_DBG"))
							fprintf(stderr, "[dbg] outer probe open failed: %s\n", perr.c_str());
						if (getenv("KYL4_DBG"))
							fprintf(stderr, "[dbg] outer probe plain=%d -> hasInner=%d\n", (int)oplain, (int)hasInnerImage);
						::plat::close(pf);
					}
			}
		}
		if (!hasInnerImage)
			return inspect_pkg(inPath);
		// Fall through to the pack path below with the .pkg output-name derivation.
	}

	std::wstring outPath = explicitOut.empty()
	                        ? derive_default_output(inPath, isDir, isExfat, isFfpfsc, isUfs2, isPkg)
	                        : explicitOut;
	// Auto-# on collision: when the derived name already exists, append an incrementing
	// "#" so repeated batch conversions never overwrite each other.
	if (autoOut)
	{
		int n = 1;
		while (fs::exists(outPath, ec) && !fs::equivalent(inPath, outPath, ec))
		{
			fs::path p(outPath);
			outPath = (p.parent_path() / (p.stem().wstring() + L"#" + std::to_wstring(n) + p.extension().wstring())).wstring();
			n++;
		}
	}
	// Record the resolved output path so the TUI Results screen can show the actual archive
	// filename (the engine's convert_one is the single place the output path is decided).
	tui_app::g_lastOutputPath = outPath;
	// Announce the resolved output path so the user always knows where the
	// archive will be written.
	{
		std::string msg = "Output: " + wide_to_utf8(outPath);
		if (autoOut && !isDir)
			msg += "  (input filename, extension replaced with .lz4.zar)";
		else if (autoOut && isDir)
			msg += "  (folder name + .lz4.zar)";
		status::phase(msg);
	}

	if (autoOut && promptOverwrite && fs::exists(outPath, ec) && !fs::equivalent(inPath, outPath, ec))
	{
		printf("Output file already exists. Overwrite? [y/N]: ");
		fflush(stdout);
		char ans[16]{};
		if (!fgets(ans, sizeof(ans), stdin) || (ans[0] != 'y' && ans[0] != 'Y'))
		{
			printf("Cancelled.\n");
			return 1;
		}
	}

	if (fs::exists(outPath, ec) && fs::equivalent(inPath, outPath, ec))
	{
		status::fail("input and output paths must be different");
		return 1;
	}

	// Pre-flight: measure the raw input and verify the output volume has room for
	// a realistic estimate of the compressed archive. Aborts only when free space
	// is clearly insufficient; warns when tight. --no-space-check skips this.
	//
	// For .pkg inputs the file size is NOT the logical content size (a compressed package's
	// pfs_image.dat is smaller than the expanded inner image it reconstructs to), so measuring
	// the .pkg file would under-estimate. The space check is skipped for .pkg; pack_pkg reports
	// the logical size up front and does its own read-consistency check.
	{
		uint64_t rawBytes = 0;
		if (isPkg)
		{
			status::warn("Space check skipped for .pkg (logical content size differs from file size); "
			             "ensure the output volume has room for the expanded image.");
		}
		else if (measure_raw_bytes(inPath, isDir, rawBytes))
		{
			if (!check_space_for_output(outPath, rawBytes, opts.skipSpaceCheck))
				return 1;
		}
		else
		{
			status::warn("Could not measure input size; skipping space check");
		}
	}

	if (isDir)
		return pack_dir(inPath, outPath, level, nth, opts);
	if (isExfat)
		return pack_exfat(inPath, outPath, level, nth, opts);
	if (isFfpfsc)
		return pack_ffpfsc(inPath, outPath, level, nth, opts);
	if (isUfs2)
		return pack_ufs2(inPath, outPath, level, nth, opts);
	if (isPkg)
		return pack_pkg(inPath, outPath, level, nth, opts);
	return convert_zar(inPath, outPath, level, nth, opts);
}

int main(int argc, char** argv)
{
#ifdef _WIN32
	SetConsoleOutputCP(CP_UTF8);
#endif
	status::init();
#ifdef _WIN32
	DWORD pids[2]{};
	bool ownConsole = (GetConsoleProcessList(pids, 2) == 1);
#else
	bool ownConsole = false;
#endif
	auto pauseIfOwnConsole = [&]()
	{
		if (ownConsole)
		{
			printf("\nPress Enter to exit...");
			fflush(stdout);
			int ch;
			while ((ch = getchar()) != '\n' && ch != EOF) {}
		}
	};

#ifdef _WIN32
	int wargc = 0;
	LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
	if (!wargv)
	{
		fprintf(stderr, "CommandLineToArgvW failed\n");
		pauseIfOwnConsole();
		return 1;
	}
#else
	std::vector<std::wstring> wargvV;
	wargvV.push_back(std::wstring(L"kyl4conv")); // argv[0] placeholder: the parse loop is 1-based
	for (int i = 1; i < argc; ++i)
		wargvV.push_back(plat::u82w(argv[i]));
	std::vector<const wchar_t*> wargvP;
	for (const std::wstring& w : wargvV)
		wargvP.push_back(w.c_str());
	LPWSTR* wargv = wargvP.empty() ? nullptr : const_cast<LPWSTR*>(wargvP.data());
	int wargc = (int)wargvV.size();
#endif
	const std::wstring argv0 = (wargv && wargv[0]) ? wargv[0] : std::wstring(L"kyl4conv");
	int defaultThreads = (int)std::thread::hardware_concurrency();
	if (defaultThreads <= 0)
		defaultThreads = 8;

	// Collect positional args; recognize flags and key=value options anywhere.
	std::vector<std::wstring> pos;
	ConvertOptions opts;
	bool showHelp = false;
	bool batch = false;        // --batch: every positional is an input
	bool deleteSource = false; // --delete-source: remove the input after a verified conversion
	int level = 6;
	int nth = defaultThreads;
	bool levelSet = false, nthSet = false;
	for (int i = 1; i < wargc; i++)
	{
		std::wstring a = wargv[i];
		if (a == L"--help" || a == L"-h" || a == L"/?")
			showHelp = true;
		else if (a == L"--no-verify")
			opts.verify = false;
		else if (a == L"--verify")
			opts.verify = true;
		else if (a == L"--no-space-check")
			opts.skipSpaceCheck = true;
		else if (a == L"--tui")
			g_tui = true;
		else if (a == L"--tui-debug")
		{
			// Diagnostic: print the live console state and exit (no TUI, no convert).
			status::init();
			tui_app::print_console_state();
			LocalFree(wargv);
			return 0;
		}
		else if (a == L"--batch")
			batch = true;
		else if (a == L"--delete-source")
			deleteSource = true;
		else if (a.size() >= 10 && _wcsnicmp(a.c_str(), L"hc_level=", 9) == 0)
		{
			level = _wtoi(a.c_str() + 9);
			levelSet = true;
		}
		else if (a.size() >= 9 && _wcsnicmp(a.c_str(), L"threads=", 8) == 0)
		{
			std::wstring v = a.c_str() + 8;
			if (v == L"auto" || v == L"default")
				nth = defaultThreads;
			else
				nth = _wtoi(v.c_str());
			nthSet = true;
		}
		else
			pos.push_back(a);
	}
	// Launch the interactive TUI app (file browser -> options -> convert -> results).
	// Shared by `--tui` with no args and the no-args "start the TUI?" prompt. Returns
	// the process exit code, or -1 when there is no console (caller falls back to CLI).
	auto launchTui = [&]() -> int
	{
		int hw = defaultThreads;
		auto convertFn = [hw](const std::wstring& in, int lvl, int nth, bool verify, bool delSource) -> int
		{
			tui_app::tui_log("convertFn pid=" + std::to_string(GetCurrentProcessId()) +
			                    " g_tui=" + std::to_string((int)g_tui) + " in=" + wide_to_utf8(in));
			ConvertOptions o;
			o.verify = verify;
			int rc = convert_one(in, std::wstring(), lvl, nth, o, /*autoOut=*/true, /*promptOverwrite=*/false);
			if (rc == 0 && delSource)
			{
				// Only delete after a successful conversion; warn first.
				status::warn("Deleting source after successful conversion: " + wide_to_utf8(in));
				std::error_code dec;
				if (fs::is_directory(in, dec))
					fs::remove_all(in, dec);
				else
					fs::remove(in, dec);
				if (dec)
					status::warn("Could not delete source: " + dec.message());
			}
			return rc;
		};
		return tui_app::run(convertFn);
	};

	// Interactive TUI mode: `--tui` with no positional arguments launches the
	// full-screen app. With a positional input, --tui keeps its previous meaning
	// (dashboard progress).
	if (g_tui && pos.empty() && !showHelp)
	{
		int rc = launchTui();
		tui_app::tui_log("main: launchTui rc=" + std::to_string(rc));
		if (rc == 100)
		{
			// No console: fall through to the CLI (usage + exit 2 below).
			fprintf(stderr, "--tui requires an interactive console; use the CLI instead.\n");
			fprintf(stderr, "usage: %s <input> [out.lz4.zar] [hc_level=N] [threads=N|auto] [flags]\n",
			        wide_to_utf8(argv0).c_str());
			LocalFree(wargv);
			return 2;
		}
		// rc == 3 means the TUI hit an exception; tui_app::run already printed it
		// and left the alternate screen, so the window would otherwise close
		// instantly in cmd/double-click and hide the error.
		if (rc != 0)
			pauseIfOwnConsole();
		LocalFree(wargv);
		return rc == 3 ? 3 : 0;
	}

	if (showHelp || pos.empty())
	{
		fprintf(showHelp ? stdout : stderr,
		        "usage: %s <in.zar | in.exfat | in.ffpfsc | in.ffpkg | in.pkg | game_folder> [out.lz4.zar] [hc_level=N] [threads=N|auto] [flags]\n"
		        "       %s --batch <input1> <input2> ... [flags]         (convert many inputs)\n"
		        "options:\n"
		        "  hc_level=N      LZ4-HC compression level %d..%d (default 6; higher = better ratio, slower)\n"
		        "  threads=N|auto  worker threads for compression (default: all %d hardware threads)\n"
		        "  --no-verify     skip input integrity verification and per-block round-trip checks\n"
		        "  --no-space-check skip the pre-conversion free-space check (see below)\n"
		        "  --batch         treat every positional argument as an input; each gets its own\n"
		        "                  .lz4.zar; a failure on one does not stop the rest (summary at end)\n"
		        "  --delete-source delete each source input after its conversion SUCCEEDS (asks for\n"
		        "                  a typed DELETE confirmation first; irreversible)\n"
		        "  --tui           full-screen progress dashboard instead of the single-line bar\n"
		        "                  (with no input: launches the interactive TUI app)\n"
		        "  --help, -h, /?  show this help\n"
		        "\n"
		        "output naming (when [out.lz4.zar] is omitted):\n"
		        "  file input   -> <input filename with its extension replaced by .lz4.zar>\n"
		        "                 (.zar/.exfat/.ffpfsc/.ffpkg/.pkg/.lz4.zar stripped; e.g. GAME.zar -> GAME.lz4.zar)\n"
		        "  folder input -> <folder name>.lz4.zar  (next to the folder)\n"
		        "  .pkg input   -> converted when the package carries an inner game image;\n"
		        "                 metadata-only packages are inspected (nothing to pack)\n"
		        "The resolved output path is always printed before conversion starts.\n"
		        "\n"
		        "Tip: you can also drag and drop a .zar / .exfat file or game folder onto kyl4conv.exe.\n",
		        wide_to_utf8(argv0).c_str(), wide_to_utf8(argv0).c_str(),
		        (int)LZ4HC_CLEVEL_MIN, (int)LZ4HC_CLEVEL_MAX, defaultThreads);

		// No arguments and not an explicit --help: offer to launch the interactive
		// TUI app, with Y as the default (just press Enter). Only offered when stdout
		// is a real console, so piped/redirected runs stay non-interactive.
		if (!showHelp && status::g_isTty)
		{
			printf("\nStart the interactive TUI app? [Y/n]: ");
			fflush(stdout);
			char ans[16]{};
			if (!fgets(ans, sizeof(ans), stdin) || ans[0] == 'y' || ans[0] == 'Y' || ans[0] == '\n' || ans[0] == '\r')
			{
				int rc = launchTui();
				if (rc == 100)
				{
					fprintf(stderr, "The TUI needs an interactive console; use the CLI instead.\n");
					LocalFree(wargv);
					return 2;
				}
				if (rc != 0)
					pauseIfOwnConsole();
				LocalFree(wargv);
				return rc == 3 ? 3 : 0;
			}
			// Answered n: fall through to the pause + usage exit below.
		}
		LocalFree(wargv);
		if (!showHelp)
			pauseIfOwnConsole();
		return showHelp ? 0 : 2;
	}

	if (levelSet && (level < (int)LZ4HC_CLEVEL_MIN || level > (int)LZ4HC_CLEVEL_MAX))
	{
		fprintf(stderr, "hc_level %d out of range (%d..%d)\n", level, (int)LZ4HC_CLEVEL_MIN, (int)LZ4HC_CLEVEL_MAX);
		pauseIfOwnConsole();
		return 2;
	}
	if (nthSet && nth < 1)
	{
		fprintf(stderr, "threads must be >= 1 (or 'auto')\n");
		pauseIfOwnConsole();
		return 2;
	}
	level = std::clamp(level, (int)LZ4HC_CLEVEL_MIN, (int)LZ4HC_CLEVEL_MAX);
	nth = std::max(1, std::min(nth, (int)std::thread::hardware_concurrency() * 2));
	LocalFree(wargv);

	// --delete-source removes the input after a successful conversion. It is
	// destructive, so require an explicit confirmation before doing anything.
	if (deleteSource)
	{
		printf("WARNING: --delete-source will PERMANENTLY DELETE each source input\n");
		printf("(files, or folders and everything inside them) after its conversion\n");
		printf("succeeds. This cannot be undone. The archive is verified first, but the\n");
		printf("original will be gone. Type DELETE to continue, anything else to abort: ");
		fflush(stdout);
		char ans[32]{};
		if (!fgets(ans, sizeof(ans), stdin) || strcmp(ans, "DELETE\n") != 0)
		{
			printf("Aborted (source files kept).\n");
			pauseIfOwnConsole();
			return 1;
		}
	}

	int rc = 0;
	if (batch)
	{
		// Every positional argument is an input; each gets its derived output.
		// A failure on one input does not stop the others; a summary is printed.
		status::phase("Batch: " + std::to_string(pos.size()) + " input(s)");
		int okCount = 0, failCount = 0;
		for (size_t i = 0; i < pos.size(); i++)
		{
			status::phase("[" + std::to_string(i + 1) + "/" + std::to_string(pos.size()) + "] " +
			              wide_to_utf8(pos[i]));
			int r = convert_one(pos[i], std::wstring(), level, nth, opts, /*autoOut=*/true,
			                    /*promptOverwrite=*/false);
			if (r == 0)
			{
				okCount++;
				if (deleteSource)
				{
					status::warn("Deleting source: " + wide_to_utf8(pos[i]));
					std::error_code dec;
					if (fs::is_directory(pos[i], dec))
						fs::remove_all(pos[i], dec);
					else
						fs::remove(pos[i], dec);
					if (dec)
						status::warn("Could not delete source: " + dec.message());
				}
			}
			else
			{
				failCount++;
				status::fail("FAILED (" + wide_to_utf8(pos[i]) + ") — continuing with next input");
			}
		}
		char summary[128];
		snprintf(summary, sizeof(summary), "Batch done: %d ok, %d failed (of %zu)", okCount, failCount, pos.size());
		if (failCount == 0)
			status::ok(summary);
		else
			status::fail(summary);
		rc = (failCount == 0) ? 0 : 1;
	}
	else
	{
		// Single input (default). An optional second positional is the explicit
		// output path; further positionals are the legacy level/threads fallback.
		std::wstring inPath = pos[0];
		std::wstring outPath;
		bool autoOut = (pos.size() == 1);
		if (!autoOut)
		{
			outPath = pos[1];
			if (!levelSet && pos.size() > 2)
				level = _wtoi(pos[2].c_str());
			if (!nthSet && pos.size() > 3)
				nth = _wtoi(pos[3].c_str());
		}
		rc = convert_one(inPath, outPath, level, nth, opts, autoOut, /*promptOverwrite=*/autoOut);
		if (rc == 0 && deleteSource)
		{
			status::warn("Deleting source: " + wide_to_utf8(inPath));
			std::error_code dec;
			if (fs::is_directory(inPath, dec))
				fs::remove_all(inPath, dec);
			else
				fs::remove(inPath, dec);
			if (dec)
				status::warn("Could not delete source: " + dec.message());
		}
	}
	pauseIfOwnConsole();
	return rc;
}
