// pkg_inner.h — the NAPS layout file (naps_pkg_layout.dat) and the inner PFS image mount of a PS5
// package.
//
// Faithful port of third_party/Packwright/src/Packwright.Pkg/Reader/{NapsLayout.cs, InnerMount.cs}
// (LibProsperoPkg, GPLv3) with the section geometry and CblockInfo bit layout verified against a real
// package (GTA VI [PPSA38500]): the record layout is the LibProsperoPKG 1.2 "NL" layout (the same one
// NapsLayoutBuilder.cs writes), the CblockInfo section starts 8-byte-aligned after the u2c section
// (NOT derived from the file size — the builder pads and appends trailing bytes), and the per-file
// offsets are 40-bit unsigned (they exceed 2^31 on large images, so they must be read into 64-bit).
//
// The stored pfs_image.dat is a series of raw / Kraken-compressed / deduplicated spans; the layout
// says where each span is stored and which logical range it expands to. InnerMount reconstructs the
// logical image lazily: it keeps the span table and decodes only the spans that are read, so a
// multi-hundred-GB image costs only a few MB resident.

#pragma once

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <thread>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <unordered_map>

#include "kraken.h"
#include "pfs.h"

namespace pkg_inner {

// ---- layout file parse ---------------------------------------------------------------

// One 9-byte CblockInfo record (a "normal" block, a run base, or the terminator). The bit layout is
// the NL layout (NapsLayout.cs / NapsLayoutBuilder.cs): bit 18 discriminates a run base from a
// normal block.
struct BlockInfo
{
	uint32_t coffMod = 0;   // normal: CoffsetStartMod256K
	uint32_t uoff = 0;      // normal: UoffsetStart (logical offset within the 256K ublock)
	uint32_t clen = 0;      // normal: ClenEvenMinus1
	uint8_t even = 0;       // normal: Even (flag bits for sub-chunk 0)
	uint8_t odd = 0;        // normal: Odd  (flag bits for sub-chunk 1)
	uint8_t kde = 0;        // normal: KdePredictor (0 = none; 2 = Kraken)
	uint8_t shf = 0;        // normal: ShuffleIdx
	bool isRunBase = false;
	bool isTerminal = false;
	uint32_t coffEnd = 0;   // run base: CoffsetEndMod256K (closes the span before it)
	uint32_t tweak = 0;     // run base: TweakIdxStart
	uint32_t coff256 = 0;   // run base: CoffsetStart256K
};

// One per-file record: a logical start offset (40-bit unsigned) and a type byte.
struct FileRecord
{
	uint64_t offset = 0;
	uint8_t type = 0;
};

// The parsed layout file. Mirrors NapsLayout.cs.
class Layout
{
public:
	bool Parse(const uint8_t* blob, size_t len, std::string* err);

	int numFiles() const { return m_numFiles; }
	int numUBlocks() const { return m_numUBlocks; }
	int numCBI() const { return m_numCBI; }
	uint64_t uncompressedSize() const { return m_files.empty() ? 0 : m_files.back().offset; }

	const std::vector<FileRecord>& files() const { return m_files; }
	const std::vector<BlockInfo>& blocks() const { return m_blocks; }

	// Index of the first CblockInfo record of logical ublock `ublock` (256K units).
	uint32_t blockIndexOfUBlock(int ublock) const;

private:
	static BlockInfo DecodeBlock(const uint8_t* r);

	int m_numFiles = 0;
	int m_numShuffle = 0;
	int m_numUBlocks = 0;
	int m_numOuter = 0;
	int m_numCBI = 0;
	int m_u2cCount = 0;
	long long m_u2cStart = 0;
	std::vector<uint8_t> m_u2c;     // u2cCount * 10 bytes
	std::vector<FileRecord> m_files;
	std::vector<BlockInfo> m_blocks;
	const uint8_t* m_blob = nullptr;
	size_t m_blobLen = 0;
};

// ---- the inner mount -----------------------------------------------------------------

// One reconstructed span: a logical range of the inner image and where/how its bytes are stored.
struct Span
{
	uint64_t logical = 0;        // logical start offset in the expanded image
	uint32_t length = 0;         // logical length (bytes in the expanded image)
	uint64_t stored = 0;         // stored offset in pfs_image.dat
	uint32_t storedLength = 0;   // stored length (bytes to read from pfs_image.dat)
	uint32_t evenLength = 0;     // ClenEvenMinus1 + 1 (first sub-chunk compressed length)
	uint8_t even = 0;
	uint8_t odd = 0;
	uint8_t shuffle = 0;
	uint8_t kde = 0;
};

// The expanded (logical) inner PFS image as a read-only, seekable source. Mirrors InnerMount.cs:
// keeps the span table, decodes only the spans that are read (a small LRU cache), and reads gaps
// as zeros. Exposed as a pfs::ImageSource so pfs::Reader / the inner PFS walker can consume it.
class InnerMount : public pfs::ImageSource
{
public:
	static constexpr uint64_t Ublock = 0x40000;      // logical blocks are 256K
	static constexpr uint32_t Chunk128K = 0x20000;   // even/odd halves of a compressed span
	static constexpr int CacheSlots = 4;

	// Build the mount over a stored-image source (pfs_image.dat read through an ImageSource) and a
	// parsed layout. Returns false and sets *err on a malformed layout.
	bool Open(pfs::ImageSource& stored, const Layout& layout, std::string* err);

	uint64_t MountSize() const { return m_mountSize; }
	uint64_t SuperblockOffset() const { return m_superblockOffset; }

	// pfs::ImageSource: read n bytes at absolute offset `off` into `buf`.
	bool ReadAt(uint64_t off, void* buf, size_t n) override;

	// Best-effort parallel prefetch: decode (on a worker pool) every span overlapping the
	// logical range [logPos, logPos+window) that has not been prefetched yet, so a subsequent
	// ReadAt hits the cache instead of decoding serially. Spans already decoded/cached are
	// skipped. Returns immediately; decoded spans land in m_prefetch for GetSpanData to consume.
	void PrefetchAhead(uint64_t logPos, uint64_t window);

	~InnerMount();

private:
	struct CacheSlot
	{
		int index = -1;
		std::vector<uint8_t> data;
	};

	// Parallel span-decode pool.
	void decodeWorker();
	void startDecoders(int n);
	void stopDecoders();

	bool BuildSpans(std::string* err);
	int FindBlock(uint64_t position) const;
	static int Delta18(uint32_t next, uint32_t previous);

	bool FindSuperblock(std::string* err);
	bool HasSuperblock(uint64_t offset);

	int FindSpan(uint64_t pos) const;
	const std::vector<uint8_t>& GetSpanData(int index);
	bool DecodeSpan(const Span& s, std::vector<uint8_t>& out, std::string* err);
	static bool IsDeduplicatedZero(const Span& s);
	bool HasShuffle(uint8_t shuffleIndex) const;

	pfs::ImageSource* m_stored = nullptr;
	const Layout* m_layout = nullptr;
	std::vector<Span> m_spans;
	std::vector<CacheSlot> m_cache;
	int m_nextSlot = 0;
	uint64_t m_mountSize = 0;
	uint64_t m_superblockOffset = 0;

	// Parallel decode pool + prefetch cache. m_prefetch holds decoded spans by index; the
	// worker pool fills it ahead of the read cursor. m_prefetchedUpTo is the logical position
	// up to which spans have been submitted, so PrefetchAhead never re-submits.
	std::vector<std::thread> m_decWorkers;
	std::deque<int> m_decQueue;
	std::mutex m_decMtx;
	std::condition_variable m_decCv;
	bool m_decStop = false;
	std::unordered_map<int, std::vector<uint8_t>> m_prefetch;
	std::mutex m_prefMtx;
	uint64_t m_prefetchedUpTo = 0;
	std::mutex m_subMtx;
};

// ---- implementation ------------------------------------------------------------------

inline bool Layout::Parse(const uint8_t* blob, size_t len, std::string* err)
{
	if (len < 16) { if (err) *err = "layout file too small"; return false; }
	m_blob = blob;
	m_blobLen = len;

	auto rdU64 = [&](size_t o) {
		uint64_t v = 0;
		for (int i = 0; i < 8; i++) v |= (uint64_t)blob[o + i] << (8 * i);
		return v;
	};
	uint64_t w0 = rdU64(0), w1 = rdU64(8);
	m_numFiles = (int)(w0 & 0xFFFFFF) + 1;
	m_numShuffle = (int)((w0 >> 28) & 0xF);
	m_numUBlocks = (int)((w0 >> 32) & 0x7FFFFF);
	m_numOuter = (int)(w1 & 0xFFFFFF);
	m_numCBI = (int)((w1 >> 24) & 0xFFFFFF) + 2;
	m_u2cCount = (m_numUBlocks + 8) >> 3;

	// Sections in order: header(16), outer-block records (8 each, zero in debug packages), shuffle
	// patterns (8 each), file records (6 each), u2c records (10 each), then CblockInfo (9 each)
	// 8-byte-aligned. The CblockInfo start is derived FORWARD from the u2c end, never from the file
	// size (the builder pads records to 8 bytes and appends trailing bytes).
	long long pos = 16 + 8LL * m_numOuter;
	pos += 8LL * m_numShuffle;
	long long fileStart = pos;
	pos += 6LL * m_numFiles;
	m_u2cStart = pos;
	pos += 10LL * m_u2cCount;
	long long blockStart = (pos + 7) & ~7LL;

	if (blockStart + 9LL * m_numCBI > (long long)len)
	{ if (err) *err = "layout file shorter than its header says"; return false; }

	// u2c: one 10-byte record per 8 ublocks (24-bit base + 7 deltas).
	m_u2c.resize((size_t)m_u2cCount * 10);
	memcpy(m_u2c.data(), blob + m_u2cStart, (size_t)m_u2cCount * 10);

	// File records: 40-bit unsigned offset + type byte. The offset MUST be read into 64 bits —
	// large images exceed 2^31 and a 32-bit read wraps negative.
	m_files.resize(m_numFiles);
	for (int i = 0; i < m_numFiles; i++)
	{
		const uint8_t* r = blob + fileStart + 6LL * i;
		uint64_t off = 0;
		for (int k = 0; k < 5; k++) off |= (uint64_t)r[k] << (8 * k);
		m_files[i] = {off, r[5]};
	}

	// CblockInfo records.
	m_blocks.resize(m_numCBI);
	for (int i = 0; i < m_numCBI; i++)
		m_blocks[i] = DecodeBlock(blob + blockStart + 9LL * i);

	return true;
}

inline BlockInfo Layout::DecodeBlock(const uint8_t* r)
{
	BlockInfo e;
	__int128 v = 0;
	for (int i = 0; i < 8; i++) v |= (__int128)r[i] << (8 * i);
	v |= (__int128)r[8] << 64;
	auto bits = [&](int sh, int w) -> uint64_t {
		__int128 m = (w >= 64) ? ~((__int128)0) : (((__int128)1 << w) - 1);
		return (uint64_t)((v >> sh) & m);
	};
	e.isRunBase = ((v >> 18) & 1) != 0;
	if (!e.isRunBase)
	{
		e.coffMod = (uint32_t)bits(0, 18);
		e.isTerminal = ((v >> 19) & 1) != 0;
		e.uoff = (uint32_t)bits(20, 18);
		e.clen = (uint32_t)bits(38, 17);
		e.even = (uint8_t)bits(55, 3);
		e.odd = (uint8_t)bits(58, 3);
		e.kde = (uint8_t)bits(61, 6);
		e.shf = (uint8_t)bits(68, 4);
	}
	else
	{
		e.coffEnd = (uint32_t)bits(0, 18);
		e.tweak = (uint32_t)bits(20, 28);
		e.coff256 = (uint32_t)bits(50, 22);
	}
	return e;
}

inline uint32_t Layout::blockIndexOfUBlock(int ublock) const
{
	if (ublock < 0 || ublock >= m_numUBlocks + 1) return 0;
	const uint8_t* r = m_u2c.data() + (size_t)(ublock >> 3) * 10;
	uint32_t base = (uint32_t)(r[0] | (r[1] << 8) | (r[2] << 16));
	return (ublock & 7) == 0 ? base : base + r[3 + (ublock & 7) - 1];
}

// ---- InnerMount ----------------------------------------------------------------------

inline int InnerMount::Delta18(uint32_t next, uint32_t previous)
{
	int d = (int)next - (int)previous;
	return d <= 0 ? d + (int)Ublock : d;
}

inline int InnerMount::FindBlock(uint64_t position) const
{
	int ublock = (int)(position >> 18);
	uint32_t first = m_layout->blockIndexOfUBlock(ublock);
	uint32_t end = ublock + 1 < m_layout->numUBlocks() + 1
		? m_layout->blockIndexOfUBlock(ublock + 1)
		: (uint32_t)m_layout->numCBI();
	uint64_t ublockStart = (uint64_t)ublock << 18;
	const auto& blocks = m_layout->blocks();
	for (uint32_t i = first; i < end && i < (uint32_t)m_layout->numCBI(); i++)
	{
		const BlockInfo& b = blocks[i];
		if (!b.isRunBase && !b.isTerminal && position == ublockStart + b.uoff)
			return (int)i;
	}
	return -1;
}

inline bool InnerMount::BuildSpans(std::string* err)
{
	const auto& files = m_layout->files();
	const auto& blocks = m_layout->blocks();
	m_spans.clear();

	uint64_t prevOffset = 0, prevLength = 0, prevTweak = 0;
	bool havePrev = false;

	for (int f = 0; f + 1 < (int)files.size(); f++)
	{
		const FileRecord& file = files[f];
		uint64_t length = files[f + 1].offset - file.offset;
		if ((file.type & 0x40) != 0) continue; // continuation of the previous file
		if (length == 0) continue;

		uint64_t position = file.offset;
		uint64_t remaining = length;
		int index = remaining == 0 ? 0 : FindBlock(position);
		if (index < 0)
		{
			if (err) *err = "no layout block starts at logical offset " + std::to_string(position);
			return false;
		}

		while (remaining != 0)
		{
			if ((uint32_t)index >= (uint32_t)blocks.size())
			{ if (err) *err = "layout ends inside a file"; return false; }
			const BlockInfo& cur = blocks[index];
			if (cur.isRunBase) { index++; continue; }
			if (cur.isTerminal)
			{ if (err) *err = "layout ends before a file does"; return false; }

			int next = index + 1;
			if ((uint32_t)next >= (uint32_t)blocks.size())
			{ if (err) *err = "a layout block has no following boundary"; return false; }
			int boundary = blocks[next].isRunBase ? next + 1 : next;
			if ((uint32_t)boundary >= (uint32_t)blocks.size() || blocks[boundary].isRunBase)
			{ if (err) *err = "unexpected run of records"; return false; }

			int storedLength = Delta18(blocks[next].isRunBase ? blocks[next].coffEnd : blocks[next].coffMod,
			                           cur.coffMod);
			int logicalLength = Delta18(blocks[boundary].uoff, cur.uoff);
			if (logicalLength > remaining)
			{ if (err) *err = "a layout block crosses the end of its file"; return false; }
			if (logicalLength <= 0)
			{ if (err) *err = "non-positive span length"; return false; }

			uint64_t offset, tweak;
			if (index > 0 && blocks[index - 1].isRunBase)
			{
				const BlockInfo& run = blocks[index - 1];
				offset = ((uint64_t)run.coff256 << 18) | cur.coffMod;
				tweak = run.tweak;
			}
			else
			{
				if (!havePrev)
				{ if (err) *err = "the first layout block has no run base"; return false; }
				offset = prevOffset + prevLength;
				tweak = prevTweak + ((offset >> 16) - (prevOffset >> 16));
			}

			Span s;
			s.logical = position;
			s.length = (uint32_t)logicalLength;
			s.stored = tweak * 0x10000 + (offset & 0xFFFF);
			s.storedLength = (uint32_t)storedLength;
			s.evenLength = cur.clen + 1;
			s.even = cur.even;
			s.odd = cur.odd;
			s.shuffle = cur.shf;
			s.kde = cur.kde;
			m_spans.push_back(s);

			prevOffset = offset;
			prevLength = storedLength;
			prevTweak = tweak;
			havePrev = true;
			position += logicalLength;
			remaining -= logicalLength;
			index++;
		}
	}
	return true;
}

inline bool InnerMount::IsDeduplicatedZero(const Span& s)
{
	bool odd16 = s.odd == 1 && s.storedLength == 16 && s.length > 16;
	bool even8 = s.odd == 0 && s.storedLength == 8 && s.length > 8 && s.length <= Chunk128K;
	return (odd16 || even8) && s.evenLength == 8 && s.even == 1 && s.kde == 0 && s.shuffle == 0;
}

inline bool InnerMount::HasShuffle(uint8_t shuffleIndex) const
{
	// The layout file carries no shuffle-pattern table in the packages observed (numShuffle == 0);
	// a non-zero index would name a missing pattern.
	return shuffleIndex != 0;
}

inline bool InnerMount::DecodeSpan(const Span& s, std::vector<uint8_t>& out, std::string* err)
{
	out.assign(s.length, 0);
	if (s.kde != 0)
	{ if (err) *err = "layout block needs predictor mode " + std::to_string(s.kde) + ", which is not supported"; return false; }
	if (HasShuffle(s.shuffle))
	{ if (err) *err = "layout block uses a byte shuffle, which is not supported"; return false; }

	// A deduplicated all-zero block stores only a stub; the expanded bytes are zeros.
	if (IsDeduplicatedZero(s)) return true;

	std::vector<uint8_t> payload(s.storedLength);
	if (!m_stored->ReadAt(s.stored, payload.data(), s.storedLength))
	{ if (err) *err = "cannot read stored span at " + std::to_string(s.stored); return false; }

	if (s.storedLength == s.length)
	{
		memcpy(out.data(), payload.data(), s.length);
		return true;
	}

	uint32_t firstChunk = s.length > Chunk128K ? s.evenLength : 0;
	int flags = (((s.even & 4) != 0) ? 2 : 0) | (((s.even & 2) != 0) ? 1 : 0)
	          | (((s.odd & 4) != 0) ? 32 : 0) | (((s.odd & 2) != 0) ? 16 : 0);
	kraken::Status st = kraken::DecodeBlock(payload.data(), payload.size(), flags, firstChunk,
	                                        out.data(), out.size());
	if (st != kraken::Status::Success)
	{ if (err) *err = "span could not be decompressed (kraken status " + std::to_string((int)st) + ")"; return false; }
	return true;
}

inline const std::vector<uint8_t>& InnerMount::GetSpanData(int index)
{
	// A prefetched (parallel-decoded) span wins.
	{
		std::lock_guard<std::mutex> lk(m_prefMtx);
		auto it = m_prefetch.find(index);
		if (it != m_prefetch.end())
			return it->second;
	}
	for (auto& slot : m_cache)
		if (slot.index == index)
			return slot.data;

	std::vector<uint8_t> data;
	std::string err;
	if (!DecodeSpan(m_spans[index], data, &err))
	{
		// Leave the slot holding zeros; the caller will see zeros. (Matches InnerMount's
		// gap-as-zeros behaviour for unreadable spans.)
		data.assign(m_spans[index].length, 0);
	}
	CacheSlot& slot = m_cache[m_nextSlot];
	slot.index = index;
	slot.data = std::move(data);
	const std::vector<uint8_t>& result = slot.data;
	m_nextSlot = (m_nextSlot + 1) % CacheSlots;
	return result;
}

// ---- parallel span decode -----------------------------------------------------------

inline void InnerMount::startDecoders(int n)
{
	m_decWorkers.reserve((size_t)n);
	for (int i = 0; i < n; i++)
		m_decWorkers.emplace_back([this] { decodeWorker(); });
}

inline void InnerMount::stopDecoders()
{
	{
		std::lock_guard<std::mutex> lk(m_decMtx);
		m_decStop = true;
	}
	m_decCv.notify_all();
	for (auto& t : m_decWorkers)
		if (t.joinable())
			t.join();
	m_decWorkers.clear();
}

inline InnerMount::~InnerMount()
{
	stopDecoders();
}

inline void InnerMount::decodeWorker()
{
	for (;;)
	{
		int index;
		{
			std::unique_lock<std::mutex> lk(m_decMtx);
			m_decCv.wait(lk, [&] { return m_decStop || !m_decQueue.empty(); });
			if (m_decStop && m_decQueue.empty())
				return;
			if (m_decQueue.empty())
				continue;
			index = m_decQueue.front();
			m_decQueue.pop_front();
		}
		std::vector<uint8_t> data;
		std::string err;
		if (!DecodeSpan(m_spans[index], data, &err))
			data.assign(m_spans[index].length, 0);
		std::lock_guard<std::mutex> lk(m_prefMtx);
		m_prefetch[index] = std::move(data);
	}
}

inline void InnerMount::PrefetchAhead(uint64_t logPos, uint64_t window)
{
	if (m_spans.empty())
		return;
	uint64_t end = logPos + window;
	if (end > m_mountSize)
		end = m_mountSize;
	// Evict prefetched spans that lie entirely behind the read cursor — they have been
	// consumed and would otherwise accumulate without bound (the image is streamed once).
	{
		std::lock_guard<std::mutex> lk(m_prefMtx);
		for (auto it = m_prefetch.begin(); it != m_prefetch.end();)
		{
			const Span& s = m_spans[it->first];
			if (s.logical + s.length < logPos)
				it = m_prefetch.erase(it);
			else
				++it;
		}
	}
	std::vector<int> todo;
	{
		std::lock_guard<std::mutex> lk(m_subMtx);
		if (logPos > m_prefetchedUpTo)
			m_prefetchedUpTo = logPos;
		// Walk spans from the first one at/after the prefetch floor up to `end`.
		int i = FindSpan(m_prefetchedUpTo);
		if (i < 0)
			i = ~i; // insertion point
		for (; i < (int)m_spans.size() && m_spans[i].logical < end; i++)
		{
			int idx = i;
			{
				std::lock_guard<std::mutex> lk(m_prefMtx);
				if (m_prefetch.count(idx))
					continue;
			}
			todo.push_back(idx);
		}
	}
	if (todo.empty())
		return;
	{
		std::lock_guard<std::mutex> lk(m_decMtx);
		for (int idx : todo)
			m_decQueue.push_back(idx);
	}
	m_decCv.notify_all();
}

inline int InnerMount::FindSpan(uint64_t pos) const
{
	int lo = 0, hi = (int)m_spans.size() - 1;
	while (lo <= hi)
	{
		int mid = (lo + hi) >> 1;
		const Span& s = m_spans[mid];
		if (pos < s.logical) hi = mid - 1;
		else if (pos >= s.logical + s.length) lo = mid + 1;
		else return mid;
	}
	return ~lo;
}

inline bool InnerMount::HasSuperblock(uint64_t offset)
{
	if (offset + 16 > m_mountSize) return false;
	uint8_t head[16] = {};
	if (!ReadAt(offset, head, 16)) return false;
	uint64_t version = 0, magic = 0;
	memcpy(&version, head, 8);
	memcpy(&magic, head + 8, 8);
	return version == 2 && magic == 20130315;
}

inline bool InnerMount::FindSuperblock(std::string* err)
{
	const auto& files = m_layout->files();
	// The filesystem metadata starts at the beginning of the last real file; scan the last few
	// file boundaries, then fall back to a 64K-boundary scan from the end.
	for (int i = (int)files.size() - 2; i >= 0 && i >= (int)files.size() - 8; i--)
		if (HasSuperblock(files[i].offset)) { m_superblockOffset = files[i].offset; return true; }
	for (uint64_t p = (m_mountSize - 0x10000) & ~0xFFFFULL; ; p -= 0x10000)
	{
		if (HasSuperblock(p)) { m_superblockOffset = p; return true; }
		if (p < 0x10000) break;
	}
	if (err) *err = "the inner image has no filesystem superblock";
	return false;
}

inline bool InnerMount::Open(pfs::ImageSource& stored, const Layout& layout, std::string* err)
{
	m_stored = &stored;
	m_layout = &layout;
	m_mountSize = layout.uncompressedSize();
	if (m_mountSize == 0)
	{ if (err) *err = "the package layout describes an empty inner image"; return false; }
	if (!BuildSpans(err)) return false;
	m_cache.assign(CacheSlots, CacheSlot());
	if (!FindSuperblock(err)) return false;
	// Spin up the parallel span-decode pool (one worker per hardware thread).
	{
		unsigned hw = std::thread::hardware_concurrency();
		startDecoders(hw > 0 ? (int)hw : 4);
	}
	return true;
}

inline bool InnerMount::ReadAt(uint64_t off, void* buf, size_t n)
{
	uint8_t* out = static_cast<uint8_t*>(buf);
	size_t total = 0;
	while (total < n && off + total < m_mountSize)
	{
		uint64_t pos = off + total;
		int index = FindSpan(pos);
		size_t take;
		if (index < 0)
		{
			// Before the first span or in a gap: zeros up to the next span (or the end).
			int next = ~index;
			uint64_t limit = next < (int)m_spans.size() ? m_spans[next].logical : m_mountSize;
			take = (size_t)std::min(n - total, (size_t)(limit - pos));
			memset(out + total, 0, take);
		}
		else
		{
			const Span& s = m_spans[index];
			uint64_t inside = pos - s.logical;
			take = (size_t)std::min(n - total, (size_t)(s.length - inside));
			const std::vector<uint8_t>& data = GetSpanData(index);
			memcpy(out + total, data.data() + inside, take);
		}
		total += take;
	}
	return total == n;
}

} // namespace pkg_inner