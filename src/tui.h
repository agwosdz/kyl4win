// Full-screen console dashboard (TUI) for kyl4conv / kyl4-ztest.
//
// Optional enhancement over status.h's single-line progress bar: draws a
// full-screen dashboard that updates in place, showing title, phase, progress
// bar, throughput/ETA, byte counts and a status line.
//
// Implementation notes:
//   - Uses the VT "alternate screen buffer" (\x1b[?1049h/l) so the scrollback
//     is not polluted. Requires virtual-terminal processing, which status::init()
//     already enables; call status::init() once at startup first.
//   - When stdout is not a real console (piped/redirected output), every method
//     becomes a no-op and finish() prints a plain summary line, so piping and
//     automation keep working.
//   - On exit (finish/cancel/destructor) the alternate screen is left and the
//     cursor restored, so the terminal is never left in a broken state. RAII
//     guarantees cleanup even on early return or exception.
//   - Resize: on each draw the console size is re-queried and the layout is
//     rebuilt from it; no special handling needed for small windows.
//
// This module is standalone: it only depends on status.h (for TTY detection,
// colors and formatting helpers). Nothing here is wired into the pipelines.
//
// Typical usage:
//   status::init();                      // once at startup
//   tui::Dashboard dash("Packing directory");
//   if (!dash.active()) { /* fallback plain-line path */ }
//   dash.setPhase("Compressing");
//   dash.update(doneBytes, totalBytes);  // from the work loop
//   dash.setStats("1234 raw blocks");    // optional extra line
//   dash.setStatus("Writing footer", false);
//   dash.finish("Archive created");      // restores the screen, prints summary

#pragma once

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/ioctl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>

#include "status.h"

namespace tui
{

// ---- helpers -----------------------------------------------------------------

// Truncate `s` to `max` visible chars (bytes); the result is never longer than
// the input. ANSI codes are not counted (only plain text is passed here).
inline std::string clip(const std::string& s, size_t max)
{
	if (s.size() <= max)
		return s;
	return s.substr(0, max);
}

// Center `s` within a field of `width` columns (clipped if too long).
inline std::string center(const std::string& s, size_t width)
{
	if (s.size() >= width)
		return s.substr(0, width);
	size_t pad = (width - s.size()) / 2;
	return std::string(pad, ' ') + s + std::string(width - s.size() - pad, ' ');
}

// ---- dashboard ----------------------------------------------------------------

// A full-screen dashboard that updates in place while a long operation runs.
// See the file header comment for usage. All methods are safe to call at any
// time; when there is no TTY they degrade to no-ops (plus a plain finish line).
class Dashboard
{
public:
	explicit Dashboard(std::string title)
		: m_title(std::move(title)), m_t0(std::chrono::steady_clock::now())
	{
		m_active = status::g_isTty && status::g_useAnsi;
		if (status::g_live.active)
		{
			// Interactive TUI is drawing its own frame: mirror progress into it.
			status::g_live.label = m_title;
			status::g_live.done = 0;
			status::g_live.total = 0;
		}
		if (m_active)
		{
			enter();
			draw();
		}
	}

	~Dashboard()
	{
		exitScreen();
	}

	// True while the full-screen mode is running (false when piped/no-TTY).
	bool active() const { return m_active; }

	// Set the current phase label (e.g. "Compressing", "Writing footer").
	void setPhase(std::string phase)
	{
		m_phase = std::move(phase);
		if (m_active)
			draw();
	}

	// Set the throughput/progress totals; recomputes the bar, rate and ETA.
	// Call repeatedly from the work loop (throttling is the caller's job, e.g.
	// once per block or batch).
	void update(double doneBytes, double totalBytes)
	{
		m_done = doneBytes;
		m_total = totalBytes > 0 ? totalBytes : 1;
		if (status::g_live.active)
		{
			status::g_live.done = (uint64_t)doneBytes;
			status::g_live.total = (uint64_t)m_total;
		}
		if (m_active)
			draw();
	}

	// Set an extra stats line (e.g. "1234 raw blocks", "output: 2.5 GB").
	void setStats(std::string stats)
	{
		m_stats = std::move(stats);
		if (m_active)
			draw();
	}

	// Set the status line (OK/warning/error message shown at the bottom).
	void setStatus(std::string msg, bool isError)
	{
		m_status = std::move(msg);
		m_isError = isError;
		if (m_active)
			draw();
	}

	// Exit full-screen mode and print a summary line to stdout.
	void finish(const std::string& summary)
	{
		if (!m_active)
		{
			if (!summary.empty())
				status::ok(summary);
			return;
		}
		exitScreen();
		if (!summary.empty())
			status::ok(summary);
	}

	// Exit full-screen mode without printing anything (e.g. on cancel/error).
	void cancel()
	{
		exitScreen();
	}

private:
	// ---- screen control ------------------------------------------------------

	// Enter the alternate screen buffer and hide the cursor. Called from the
	// constructor only when a VT-capable console is present.
	void enter()
	{
		fputs("\x1b[?1049h", stdout); // alt screen buffer
		fputs("\x1b[?25l", stdout);   // hide cursor
	}

	// Leave the alternate buffer and show the cursor. Idempotent: safe to call
	// from finish()/cancel()/destructor in any combination.
	void exitScreen()
	{
		if (!m_active)
			return;
		m_active = false;
		fputs("\x1b[0m", stdout);     // reset any color state
		fputs("\x1b[?25h", stdout);   // show cursor
		fputs("\x1b[?1049l", stdout); // back to main buffer
		fflush(stdout);
	}

	// ---- drawing -------------------------------------------------------------

	void draw()
	{
		if (!m_active)
			return;

		int w = consoleWidth();
		int h = consoleHeight();

		// The first frame fully clears the screen; later frames only rewrite in
		// place, so a resize can never leave stale rows behind.
		bool firstFrame = !m_hasDrawn;

		// Compute derived progress values (mirrors ProgressBar's logic: no rate/
		// ETA until ~0.25 s of work has elapsed, so the first frames stay clean).
		double frac = m_done / m_total;
		if (frac < 0) frac = 0;
		if (frac > 1) frac = 1;
		double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_t0).count();
		bool haveRate = elapsed > 0.25 && m_done > 0;
		double rate = haveRate ? m_done / elapsed : 0.0;
		double remaining = haveRate ? (m_total - m_done) / rate : -1.0;

		// Content lines, built from the current console width.
		std::string title = center(m_title, w);
		std::string phaseLine;
		if (!m_phase.empty())
			phaseLine = " " + clip(m_phase, (size_t)(w > 4 ? w - 4 : 1));

		// Progress bar sized to the window, at least 12 columns.
		int barW = std::clamp(w - 34, 12, 64);
		std::string bar = makeBar(frac, barW);

		char buf[512];
		snprintf(buf, sizeof(buf),
		         " [%s] %5.1f%%  %s / %s  %s  ETA %s",
		         bar.c_str(), frac * 100.0,
		         status::fmt_bytes(m_done).c_str(), status::fmt_bytes(m_total).c_str(),
		         status::fmt_rate(rate).c_str(), status::fmt_duration(remaining).c_str());
		std::string progLine(buf);

		std::string statusLine;
		if (!m_status.empty())
		{
			const char* mark = m_isError ? status::c_red() : status::c_green();
			const char* reset = status::c_reset();
			statusLine = " " + std::string(mark) + (m_isError ? "✗ " : "✓ ") + reset
			           + clip(m_status, (size_t)(w > 6 ? w - 6 : 1));
		}

		// Emit the whole frame in one write. Every line is padded to the full
		// width and no '\n' is ever emitted while content stays above the last
		// row, so the cursor never advances past the bottom of the buffer and the
		// screen never scrolls — redraws are flicker-free and resize-safe.
		// (A '\r\n' after the LAST row would scroll; the final row instead uses a
		// trailing '\r'.)
		std::string frame;
		frame.reserve((size_t)h * (size_t)(w + 8));
		if (firstFrame)
			frame += "\x1b[2J"; // full clear, once (harmless inside the alt buffer)
		frame += "\x1b[H";      // cursor home

		int used = 0;
		auto line = [&](const std::string& s, const char* pre = "", const char* post = "") {
			frame += pre;
			frame += s;
			frame += post;
			size_t pad = s.size() < (size_t)w ? (size_t)w - s.size() : 0;
			frame.append(pad, ' ');
			used++;
		};

		line(title, status::c_bold());
		if (!phaseLine.empty())
			line(phaseLine);
		line("");
		line(" " + progLine);
		if (!m_stats.empty())
			line(" " + std::string(status::c_dim()) + clip(m_stats, (size_t)(w > 4 ? w - 4 : 1)) + status::c_reset());
		if (!statusLine.empty())
			line("");
		// Pad the remainder of the screen so old content is fully overwritten.
		while (used < h)
			line("");

		// Line terminators: '\r\n' for every row except the last (which gets '\r').
		for (int i = 0; i < used; i++)
			frame += (i + 1 < used) ? "\r\n" : "\r";

		m_hasDrawn = true;
		fwrite(frame.data(), 1, frame.size(), stdout);
		fflush(stdout);
	}

	// Build a progress bar of `width` cells: filled '█', remainder '░'.
	static std::string makeBar(double frac, int width)
	{
		int filled = (int)(frac * width + 0.5);
		if (filled > width) filled = width;
		if (filled < 0) filled = 0;
		std::string bar;
		bar.reserve((size_t)width + 16);
		bar += "\x1b[36m";
		for (int i = 0; i < filled; i++) bar += "█";
		bar += "\x1b[2m";
		for (int i = filled; i < width; i++) bar += "░";
		bar += "\x1b[0m";
		return bar;
	}

	// Current console width in columns (fallback 80).
	static int consoleWidth()
	{
#ifdef _WIN32
		HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
		CONSOLE_SCREEN_BUFFER_INFO info;
		if (h != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(h, &info))
		{
			int w = info.srWindow.Right - info.srWindow.Left + 1;
			if (w >= 20)
				return w;
		}
		return 80;
#else
		struct winsize ws{};
		if (::ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 20)
			return ws.ws_col;
		return 80;
#endif
}


	// Current console height in rows (fallback 24).
	static int consoleHeight()
	{
#ifdef _WIN32
		HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
		CONSOLE_SCREEN_BUFFER_INFO info;
		if (h != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(h, &info))
		{
			int hgt = info.srWindow.Bottom - info.srWindow.Top + 1;
			if (hgt >= 8)
				return hgt;
		}
		return 24;
#else
		struct winsize ws{};
		if (::ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row >= 8)
			return ws.ws_row;
		return 24;
#endif
}


	// ---- state ---------------------------------------------------------------

	std::string m_title;
	std::string m_phase;
	std::string m_stats;
	std::string m_status;
	bool m_isError = false;
	bool m_hasDrawn = false;
	double m_done = 0.0;
	double m_total = 1.0;
	bool m_active = false;
	std::chrono::steady_clock::time_point m_t0;
};

} // namespace tui