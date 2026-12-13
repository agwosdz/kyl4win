// Console status & progress reporting for kyl4conv / kyl4-ztest.
//
// Provides:
//   - TTY + ANSI detection (colors and in-place redraw only when the output is a
//     real Windows console that supports virtual-terminal processing).
//   - Phase/status lines (informational messages that scroll, optionally colored).
//   - A live progress bar redrawn in place on a single line (\r), with throughput
//     and ETA, degrading to plain periodic lines when there is no TTY.
//
// Everything is safe to call when the output is redirected/piped: it simply falls
// back to plain fprintf lines with no escape sequences.

#pragma once

#ifdef _WIN32
#include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <unistd.h>
#include <cstdint>
#include <cstdio>
#include <string>

namespace status
{

// ---- console capabilities ----------------------------------------------------

inline bool g_isTty = false;   // stdout is a real console
inline bool g_useAnsi = false; // console accepts VT sequences (colors, \r redraw)

// Call once at startup. Detects whether stdout is a console and whether it
// supports virtual-terminal processing; enables the latter when available.
inline void init()
{
#ifdef _WIN32
	HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
	DWORD mode = 0;
	g_isTty = (h != INVALID_HANDLE_VALUE) && GetConsoleMode(h, &mode);
	if (!g_isTty)
		return;
	// Try to enable VT processing (Windows 10+); if it fails, fall back to plain output.
	if (SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING))
		g_useAnsi = true;
#else
	g_isTty = ::isatty(1) != 0;
	// Linux terminals speak VT natively.
	g_useAnsi = g_isTty;
#endif
}

// ---- colors (no-op when !g_useAnsi) ------------------------------------------

inline const char* c_dim() { return g_useAnsi ? "\x1b[2m" : ""; }
inline const char* c_bold() { return g_useAnsi ? "\x1b[1m" : ""; }
inline const char* c_green() { return g_useAnsi ? "\x1b[32m" : ""; }
inline const char* c_yellow() { return g_useAnsi ? "\x1b[33m" : ""; }
inline const char* c_red() { return g_useAnsi ? "\x1b[31m" : ""; }
inline const char* c_cyan() { return g_useAnsi ? "\x1b[36m" : ""; }
inline const char* c_reset() { return g_useAnsi ? "\x1b[0m" : ""; }

// ---- live progress sink (interactive TUI) ------------------------------------
//
// When the interactive TUI runs conversions on a worker thread it draws its own
// frame inside the alternate screen; the engine's Dashboard mirrors its progress
// into these atomics so the TUI can render it without leaving the screen.
struct LiveProgress
{
	std::atomic<uint64_t> done{0};
	std::atomic<uint64_t> total{0};
	std::atomic<bool> active{false};
	std::atomic<size_t> item{0};   // 1-based index of the queue item in flight
	std::atomic<size_t> items{0};  // total queue length
	std::atomic<size_t> doneItems{0}; // queue items finished
	std::string label;
};
inline LiveProgress g_live;

// Cancellation: the TUI sets g_cancel; the engine checks it in the single
// choke point every pack loop goes through (WinOutWriter::write_hashed) and
// records g_cancelled so the Results screen can say CANCELLED.
inline std::atomic<bool> g_cancel{false};
inline std::atomic<bool> g_cancelled{false};

// ---- phase / status lines ----------------------------------------------------

// A scrolling informational line, e.g. status::phase("Verifying input integrity");
inline void phase(const std::string& msg)
{
	if (g_live.active)
		return; // TUI frame owns the screen
	if (g_useAnsi)
		fprintf(stdout, "%s→%s %s\n", c_cyan(), c_reset(), msg.c_str());
	else
		fprintf(stdout, "-> %s\n", msg.c_str());
	fflush(stdout);
}

inline void ok(const std::string& msg)
{
	if (g_useAnsi)
		fprintf(stdout, "%s✓%s %s\n", c_green(), c_reset(), msg.c_str());
	else
		fprintf(stdout, "OK: %s\n", msg.c_str());
	fflush(stdout);
}

inline void warn(const std::string& msg)
{
	if (g_useAnsi)
		fprintf(stderr, "%s!%s %s\n", c_yellow(), c_reset(), msg.c_str());
	else
		fprintf(stderr, "warning: %s\n", msg.c_str());
	fflush(stderr);
}

inline void fail(const std::string& msg)
{
	if (g_useAnsi)
		fprintf(stderr, "%s✗%s %s\n", c_red(), c_reset(), msg.c_str());
	else
		fprintf(stderr, "error: %s\n", msg.c_str());
	fflush(stderr);
}

// ---- formatting helpers ------------------------------------------------------

inline std::string fmt_gb(double bytes)
{
	char buf[32];
	snprintf(buf, sizeof(buf), "%.2f GB", bytes / 1e9);
	return buf;
}

inline std::string fmt_bytes(double bytes)
{
	char buf[32];
	if (bytes >= 1e9)
		snprintf(buf, sizeof(buf), "%.2f GB", bytes / 1e9);
	else if (bytes >= 1e6)
		snprintf(buf, sizeof(buf), "%.1f MB", bytes / 1e6);
	else if (bytes >= 1e3)
		snprintf(buf, sizeof(buf), "%.0f KB", bytes / 1e3);
	else
		snprintf(buf, sizeof(buf), "%.0f B", bytes);
	return buf;
}

inline std::string fmt_rate(double bytesPerSec)
{
	char buf[32];
	snprintf(buf, sizeof(buf), "%.0f MB/s", bytesPerSec / 1e6);
	return buf;
}

inline std::string fmt_duration(double seconds)
{
	if (seconds < 0 || seconds > 1e9)
		return "--:--";
	int64_t total = (int64_t)seconds;
	int64_t h = total / 3600, m = (total % 3600) / 60, s = total % 60;
	char buf[32];
	if (h > 0)
		snprintf(buf, sizeof(buf), "%d:%02d:%02d", (int)h, (int)m, (int)s);
	else
		snprintf(buf, sizeof(buf), "%d:%02d", (int)m, (int)s);
	return buf;
}


// ---- live progress bar -------------------------------------------------------

// Tracks a long-running operation and redraws a single-line progress bar in place.
// Use:
//   ProgressBar bar("Packing", totalBytes);
//   ... in loop: bar.update(doneBytes);
//   bar.finish("done");   // or bar.cancel() on error
class ProgressBar
{
public:
	ProgressBar(std::string label, double totalBytes, int width = 28)
		: m_label(std::move(label)), m_total(totalBytes > 0 ? totalBytes : 1), m_width(width),
		  m_t0(std::chrono::steady_clock::now())
	{
		m_active = g_isTty;
		if (m_active && !g_live.active)
			draw(0.0);
	}

	double total() const { return m_total; }

	void update(double doneBytes)
	{
		m_done = doneBytes;
		if (g_live.active)
		{
			// The interactive TUI frame owns the screen: mirror the bytes here (the
			// single source of truth) and never touch stdout.
			g_live.done = (uint64_t)doneBytes;
			g_live.total = (uint64_t)m_total;
			return;
		}
		if (m_active)
			draw(doneBytes);
		else
			maybePeriodicLine(doneBytes);
	}

	// Set a custom status suffix shown after the bar (e.g. "3 blocks raw").
	void setSuffix(std::string s) { m_suffix = std::move(s); }

	void finish(const std::string& msg)
	{
		if (g_live.active)
			return; // TUI frame owns the screen; the Results screen reports
		if (m_active)
		{
			draw(m_total); // show 100%
			fprintf(stdout, "\n");
		}
		if (!msg.empty())
			ok(msg);
	}

	void cancel()
	{
		if (m_active && !g_live.active)
			fprintf(stdout, "\n");
		m_active = false;
	}

	~ProgressBar()
	{
		if (m_active && !g_live.active)
			fprintf(stdout, "\n");
	}

private:
	void draw(double doneBytes)
	{
		double frac = doneBytes / m_total;
		if (frac < 0) frac = 0;
		if (frac > 1) frac = 1;
		int filled = (int)(frac * m_width + 0.5);
		if (filled > m_width) filled = m_width;

		double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_t0).count();
		// Only show a rate/ETA once enough time has passed to be meaningful (avoids
		// absurd values like "27777:46:40" on the first redraw).
		bool haveRate = elapsed > 0.25 && doneBytes > 0;
		double rate = haveRate ? doneBytes / elapsed : 0.0;
		double remaining = haveRate ? (m_total - doneBytes) / rate : -1.0;

		// Build the bar: filled blocks, empty blocks.
		std::string bar;
		bar.reserve(m_width + 64);
		if (g_useAnsi)
		{
			bar += "\x1b[36m";
			for (int i = 0; i < filled; i++) bar += "█";
			bar += "\x1b[2m";
			for (int i = filled; i < m_width; i++) bar += "░";
			bar += "\x1b[0m";
		}
		else
		{
			for (int i = 0; i < filled; i++) bar += "#";
			for (int i = filled; i < m_width; i++) bar += ".";
		}

		char line[512];
		if (m_suffix.empty())
			snprintf(line, sizeof(line), " %s [%s] %5.1f%%  %s / %s  %s  ETA %s",
			         m_label.c_str(), bar.c_str(), frac * 100.0,
			         fmt_bytes(doneBytes).c_str(), fmt_bytes(m_total).c_str(),
			         fmt_rate(rate).c_str(), fmt_duration(remaining).c_str());
		else
			snprintf(line, sizeof(line), " %s [%s] %5.1f%%  %s / %s  %s  ETA %s  %s%s%s",
			         m_label.c_str(), bar.c_str(), frac * 100.0,
			         fmt_bytes(doneBytes).c_str(), fmt_bytes(m_total).c_str(),
			         fmt_rate(rate).c_str(), fmt_duration(remaining).c_str(),
			         g_useAnsi ? "\x1b[2m" : "", m_suffix.c_str(), g_useAnsi ? "\x1b[0m" : "");
		fputs("\r", stdout);
		fputs(line, stdout);
		fflush(stdout);
	}

	// When there is no TTY, print a plain line every ~10% instead of a bar.
	void maybePeriodicLine(double doneBytes)
	{
		double frac = doneBytes / m_total;
		int tick = (int)(frac * 10);
		if (tick > m_lastTick)
		{
			m_lastTick = tick;
			double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_t0).count();
			double rate = doneBytes / (elapsed > 1e-6 ? elapsed : 1e-6);
			fprintf(stdout, "  %5.1f%%  %s / %s  %.0f MB/s\n",
			        frac * 100.0, fmt_bytes(doneBytes).c_str(), fmt_bytes(m_total).c_str(), rate / 1e6);
			fflush(stdout);
		}
	}

	std::string m_label;
	std::string m_suffix;
	double m_total;
	double m_done = 0;
	int m_width;
	int m_lastTick = -1;
	bool m_active;
	std::chrono::steady_clock::time_point m_t0;
};

// ---- progress adapter (single-line bar OR full-screen TUI) -------------------

// A progress sink used by the pipelines. It wraps a ProgressBar and optionally
// forwards updates to a second sink (a tui::Dashboard when --tui is active).
// The pipelines call the same API regardless of display mode:
//   Progress bar(label, totalBytes)     constructor (dashboard may be nullptr)
//   update(doneBytes)                   per batch
//   set_stats(extra line for the TUI)   no-op without a dashboard
//   finish(summary) / cancel()          terminal states
template <typename Dash>
class Progress
{
public:
	Progress(std::string label, double totalBytes, Dash* dash = nullptr)
		: m_bar(label, totalBytes), m_dash(dash)
	{
	}

	void update(double doneBytes)
	{
		m_bar.update(doneBytes);
		if (m_dash)
			m_dash->update(doneBytes, m_bar.total());
	}

	void set_stats(const std::string& s)
	{
		if (m_dash)
			m_dash->setStats(s);
	}

	void finish(const std::string& msg)
	{
		if (m_dash)
		{
			// TUI mode: the dashboard owns the summary line; the bar only
			// finalizes its (hidden) single-line state without printing.
			m_bar.finish("");
			m_dash->finish(msg);
		}
		else
		{
			m_bar.finish(msg);
		}
	}

	void cancel()
	{
		m_bar.cancel();
		if (m_dash)
			m_dash->cancel();
	}

	double total() const { return m_bar.total(); }

private:
	ProgressBar m_bar;
	Dash* m_dash; // not owned; lifetime must exceed this object
};

} // namespace status