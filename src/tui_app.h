// Interactive full-screen TUI application for kyl4conv.
//
// Launched by `kyl4conv.exe --tui` with NO positional arguments. Provides a
// keyboard-driven shell around the existing conversion engine:
//
//   Browse   -> file/folder browser; pick the input (folder, .zar, .exfat,
//               .ffpfsc, .ffpkg, .pkg). Directories first, then files.
//   Options  -> set hc_level, threads and the verify flag for the run.
//   Confirm  -> review the plan; Enter starts the conversion.
//   Convert  -> the alternate screen is left, the normal engine runs (its own
//               progress bar prints to the console), then a Results screen is
//               shown.
//   Results  -> success/failure + how to continue.
//
// Design notes:
//   - The app owns ONE alternate-screen session for the whole run (enter once
//     at start, exit at end / around the conversion handoff). It does NOT use
//     tui::Dashboard; conversion output goes to the plain console so there is
//     no cross-thread screen racing.
//   - Input is read with ReadConsoleInputW (arrows, Enter, Esc, Backspace,
//     letters, Tab). Works on any real Windows console.
//   - When stdout is not a console (piped/redirected), run() returns 100 so the
//     caller can fall back to the CLI. The app never activates without a TTY.
//   - Frames are built into one string and written with a single fwrite, padded
//     to the console width; the last row ends with '\r' so the screen never
//     scrolls during redraws (flicker-free, resize-safe).
//
// This header depends only on status.h (colors/formatting/TTY flags).

#pragma once

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "status.h"

namespace tui_app
{

namespace fs = std::filesystem;

// ---- keyboard -----------------------------------------------------------------

enum class Key { Up, Down, Left, Right, Enter, Backspace, Escape, Tab, Char, None };

struct KeyEvent
{
	Key key = Key::None;
	uint32_t ch = 0; // for Key::Char
};

// Blocking read of one key press. Arrow keys / Enter / Esc / Backspace / Tab are
// translated; printable characters come back as Key::Char with the UTF-16 code.
// Non-key events (mouse, window-buffer resizes) and key-up records are skipped.
inline KeyEvent read_key()
{
	HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
	for (;;)
	{
		INPUT_RECORD ir;
		DWORD n = 0;
		if (!::ReadConsoleInputW(hin, &ir, 1, &n))
			return {Key::None, 0};
		if (ir.EventType != KEY_EVENT)
			continue;
		const KEY_EVENT_RECORD& k = ir.Event.KeyEvent;
		if (!k.bKeyDown)
			continue; // ignore key-up records

		switch (k.wVirtualKeyCode)
		{
		case VK_UP:    return {Key::Up, 0};
		case VK_DOWN:  return {Key::Down, 0};
		case VK_LEFT:  return {Key::Left, 0};
		case VK_RIGHT: return {Key::Right, 0};
		case VK_RETURN:
		case VK_PRIOR: return {Key::Enter, 0}; // PageUp also confirms (convenient)
		case VK_NEXT:  return {Key::Down, 0};  // PageDown pages the list down
		case VK_BACK:  return {Key::Backspace, 0};
		case VK_ESCAPE:return {Key::Escape, 0};
		case VK_TAB:   return {Key::Tab, 0};
		case VK_HOME:  return {Key::Up, 0};
		case VK_END:   return {Key::Down, 0};
		}
		wchar_t c = k.uChar.UnicodeChar;
		if (c != 0)
			return {Key::Char, static_cast<uint32_t>(c)};
	}
}

// ---- screen -------------------------------------------------------------------

// Owns the alternate-screen session and draws padded, flicker-free frames.
class Screen
{
public:
	void enter()
	{
		if (m_in)
			return;
		fputs("\x1b[?1049h", stdout); // alt screen buffer
		fputs("\x1b[?25l", stdout);   // hide cursor
		m_in = true;
		m_first = true;
		fflush(stdout);
	}

	void exit()
	{
		if (!m_in)
			return;
		m_in = false;
		fputs("\x1b[0m", stdout);     // reset colors
		fputs("\x1b[?25h", stdout);   // show cursor
		fputs("\x1b[?1049l", stdout); // back to main buffer
		fflush(stdout);
	}

	~Screen() { exit(); }

	bool active() const { return m_in; }

	int width() const
	{
		CONSOLE_SCREEN_BUFFER_INFO info;
		HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
		if (h != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(h, &info))
		{
			int w = info.srWindow.Right - info.srWindow.Left + 1;
			if (w >= 20)
				return w;
		}
		return 80;
	}

	int height() const
	{
		CONSOLE_SCREEN_BUFFER_INFO info;
		HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
		if (h != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(h, &info))
		{
			int hgt = info.srWindow.Bottom - info.srWindow.Top + 1;
			if (hgt >= 8)
				return hgt;
		}
		return 24;
	}

	// Draw `lines` (already plain text; ANSI codes allowed). Pads each to the
	// full width, fills the remainder of the screen with blanks, and writes the
	// whole frame in one fwrite. The final row ends with '\r' (no scroll).
	void draw(const std::vector<std::string>& lines)
	{
		if (!m_in)
			return;
		int w = width();
		int h = height();

		std::string frame;
		frame.reserve((size_t)h * (size_t)(w + 8));
		if (m_first)
		{
			frame += "\x1b[2J";
			m_first = false;
		}
		frame += "\x1b[H";

		int used = 0;
		for (; used < h && used < (int)lines.size(); ++used)
		{
			const std::string& s = lines[used];
			// Clip to width on a UTF-8 boundary (never split a codepoint).
			std::string clipped = clip_utf8(s, (size_t)w);
			frame += clipped;
			size_t pad = clipped.size() < (size_t)w ? (size_t)w - clipped.size() : 0;
			frame.append(pad, ' ');
		}
		while (used < h)
		{
			frame.append((size_t)w, ' ');
			used++;
		}
		for (int i = 0; i < used; ++i)
			frame += (i + 1 < used) ? "\r\n" : "\r";

		fwrite(frame.data(), 1, frame.size(), stdout);
		fflush(stdout);
	}

private:
	// Truncate to at most `max` bytes without splitting a UTF-8 sequence.
	static std::string clip_utf8(const std::string& s, size_t max)
	{
		if (s.size() <= max)
			return s;
		size_t cut = max;
		// Back up if we landed mid-sequence (continuation bytes are 10xxxxxx).
		while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
			--cut;
		return s.substr(0, cut);
	}

	bool m_in = false;
	bool m_first = true;
};

// ---- helpers ------------------------------------------------------------------

// Build a line from mixed literals and std::string pieces (avoids the
// const char[] + const char* operator+ pitfall).
template <typename... Args>
inline std::string line_of(Args&&... args)
{
	std::string s;
	(s.append(std::forward<Args>(args)), ...);
	return s;
}

inline std::string w2u(std::wstring_view w)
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

inline std::wstring u2w(const std::string& s)
{
	if (s.empty())
		return {};
	int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
	if (len <= 0)
		return {};
	std::wstring out((size_t)len, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), len);
	return out;
}

// Extension-based type tag for the browser (a UI hint only; the engine does the
// real format detection). Never claims more than the extension can tell us.
inline std::string type_tag(const fs::path& p, bool isDir)
{
	if (isDir)
		return "folder";
	std::wstring ext = p.extension();
	std::string e = w2u(ext);
	for (auto& c : e)
		c = (char)tolower((unsigned char)c);
	if (e == ".lz4.zar" || (e.size() >= 8 && e.compare(e.size() - 8, 8, ".lz4.zar") == 0))
		return "KYL4 archive";
	if (e == ".zar")
		return "zstd .zar";
	if (e == ".exfat")
		return "exFAT image";
	if (e == ".ffpfsc")
		return "FFPFSC image";
	if (e == ".ffpkg")
		return "FFPKG / UFS2";
	if (e == ".pkg")
		return "PS5 .pkg";
	return "file";
}

struct Entry
{
	std::wstring name;
	bool isDir = false;
	bool isParent = false; // the ".." row
	uint64_t size = 0;
	std::string tag;
};

// ---- the application ----------------------------------------------------------

enum class Mode { Browse, Options, Confirm, Results };

class App
{
public:
	explicit App(Screen& screen) : m_screen(screen) {}

	// Main loop. `convert` runs the engine for a chosen input and returns its
	// exit code (0 = success). Returns 0 on quit.
	int run(std::function<int(const std::wstring&, int, int, bool)> convert)
	{
		m_screen.enter();
		m_cwd = fs::current_path();
		refresh();
		while (!m_quit)
		{
			bool quit = false;
			switch (m_mode)
			{
			case Mode::Browse:  quit = browse();  break;
			case Mode::Options: browse_options(); break;
			case Mode::Confirm: quit = confirm(convert); break;
			case Mode::Results: results(); break;
			}
			if (quit || m_quit)
				break;
		}
		m_screen.exit();
		return 0;
	}

private:
	// ---- state ----
	Screen& m_screen;
	Mode m_mode = Mode::Browse;
	fs::path m_cwd;
	std::vector<Entry> m_entries;
	size_t m_cursor = 0;
	size_t m_scroll = 0;

	std::wstring m_selPath; // chosen input
	int m_level = 6;
	int m_threads = 0;      // 0 = auto (hardware concurrency)
	bool m_verify = true;
	size_t m_optFocus = 0;  // 0=hc_level 1=threads 2=verify

	int m_lastRc = 0;
	std::string m_lastMsg;

	static constexpr int kLevelMin = 2;
	static constexpr int kLevelMax = 12;

	// ---- directory listing ----
	void refresh()
	{
		m_entries.clear();
		m_cursor = 0;
		m_scroll = 0;

		if (m_cwd.has_parent_path() && m_cwd != m_cwd.root_path() &&
		    m_cwd.has_relative_path())
		{
			Entry up;
			up.name = L"..";
			up.isParent = true;
			up.tag = "up";
			m_entries.push_back(up);
		}

		std::vector<Entry> dirs, files;
		std::error_code ec;
		for (auto it = fs::directory_iterator(m_cwd, fs::directory_options::skip_permission_denied, ec);
		     it != fs::directory_iterator(); it.increment(ec))
		{
			if (ec)
				continue;
			Entry e;
			e.name = it->path().filename();
			std::error_code sec;
			e.isDir = it->is_directory(sec);
			if (!e.isDir)
			{
				e.size = it->is_regular_file(sec) ? it->file_size(sec) : 0;
				e.tag = type_tag(it->path(), false);
			}
			else
			{
				e.tag = "folder";
			}
			(e.isDir ? dirs : files).push_back(e);
		}
		auto cmp = [](const Entry& a, const Entry& b) { return a.name < b.name; };
		std::sort(dirs.begin(), dirs.end(), cmp);
		std::sort(files.begin(), files.end(), cmp);
		m_entries.insert(m_entries.end(), dirs.begin(), dirs.end());
		m_entries.insert(m_entries.end(), files.begin(), files.end());
	}

	void go_up()
	{
		fs::path parent = m_cwd.parent_path();
		if (parent != m_cwd && !parent.empty())
		{
			m_cwd = parent;
			refresh();
		}
	}

	// ---- screens ----

	bool browse()
	{
		int h = m_screen.height();
		int listH = std::max(3, h - 6);

		for (;;)
		{
			// Keep the cursor visible.
			if (m_cursor < m_scroll)
				m_scroll = m_cursor;
			if (m_cursor >= m_scroll + (size_t)listH)
				m_scroll = m_cursor - (size_t)listH + 1;

			std::vector<std::string> lines;
			lines.push_back(std::string(status::c_bold()) + "kyl4conv  —  select an input" + status::c_reset());
			lines.push_back(line_of(" ", status::c_dim(), "Path: ", m_cwd.string(), status::c_reset()));
			lines.push_back(" " + std::string(40, '-'));

			int shown = 0;
			for (size_t i = m_scroll; i < m_entries.size() && shown < listH; ++i, ++shown)
			{
				const Entry& e = m_entries[i];
				bool cur = (i == m_cursor);
				std::string marker = cur ? "> " : "  ";
				std::string name = w2u(e.name);
				std::string right;
				if (e.isParent)
					right = "";
				else if (e.isDir)
					right = "<dir>";
				else
					right = status::fmt_bytes((double)e.size);
				// Compose: marker + name ... tag/size
				std::string line = marker + name;
				std::string meta = e.isDir ? std::string(status::c_cyan()) + e.tag + status::c_reset()
				                       : std::string(status::c_dim()) + e.tag + "  " + right + status::c_reset();
				int pad = 52 - (int)name.size();
				if (pad < 1) pad = 1;
				line += std::string((size_t)pad, ' ');
				line += meta;
				lines.push_back(cur ? status::c_bold() + line + status::c_reset() : line);
			}
			if (m_entries.empty())
				lines.push_back("  (empty or inaccessible)");

			lines.push_back(" " + std::string(40, '-'));
			lines.push_back(line_of(" ", status::c_dim(),
				"Up/Down move · Enter open/select · Esc/Backspace up · q quit", status::c_reset()));

			m_screen.draw(lines);

			KeyEvent k = read_key();
			if (k.key == Key::Up)   { if (m_cursor > 0) m_cursor--; }
			else if (k.key == Key::Down) { if (m_cursor + 1 < m_entries.size()) m_cursor++; }
			else if (k.key == Key::Escape || k.key == Key::Backspace)
			{
				if (!m_entries.empty() && m_entries[m_cursor].isParent)
					go_up();
				else if (m_cwd.has_parent_path())
					go_up();
				else
					return true; // at root, Esc quits
			}
			else if (k.key == Key::Enter)
			{
				if (m_entries.empty())
					continue;
				const Entry& e = m_entries[m_cursor];
				if (e.isParent)
				{
					go_up();
				}
				else if (e.isDir)
				{
					m_cwd = m_cwd / e.name;
					refresh();
				}
				else
				{
					m_selPath = m_cwd / e.name;
					m_mode = Mode::Options;
					m_optFocus = 0;
					return false;
				}
			}
			else if (k.key == Key::Char && (k.ch == L'q' || k.ch == L'Q'))
				return true;
		}
	}

	void browse_options()
	{
		int hw = (int)std::thread::hardware_concurrency();
		if (hw <= 0) hw = 8;

		for (;;)
		{
			std::vector<std::string> lines;
			lines.push_back(std::string(status::c_bold()) + "kyl4conv  —  options" + status::c_reset());
			lines.push_back(line_of(" ", status::c_dim(), "Input: ", w2u(m_selPath), status::c_reset()));
			lines.push_back(" " + std::string(40, '-'));

			auto row = [&](size_t idx, const std::string& label, const std::string& value)
			{
				bool cur = (idx == m_optFocus);
				std::string mark = cur ? "> " : "  ";
				std::string v = cur ? status::c_bold() + value + status::c_reset() : value;
				lines.push_back(mark + label + std::string(std::max(1, 16 - (int)label.size()), ' ') + "[ " + v + " ]");
			};
			row(0, "hc_level", std::to_string(m_level) + "  (2..12)");
			row(1, "threads", (m_threads <= 0 ? "auto (" + std::to_string(hw) + ")" : std::to_string(m_threads)));
			row(2, "verify", m_verify ? "on" : "off");

			lines.push_back(" " + std::string(40, '-'));
			lines.push_back(line_of(" ", status::c_dim(),
				"Up/Down field · Left/Right change · Tab field · Enter next · Esc back", status::c_reset()));

			m_screen.draw(lines);

			KeyEvent k = read_key();
			if (k.key == Key::Up)   m_optFocus = (m_optFocus + 2) % 3;
			else if (k.key == Key::Down) m_optFocus = (m_optFocus + 1) % 3;
			else if (k.key == Key::Tab)  m_optFocus = (m_optFocus + 1) % 3;
			else if (k.key == Key::Left || k.key == Key::Right)
			{
				int dir = (k.key == Key::Right) ? 1 : -1;
				if (m_optFocus == 0)
					m_level = std::clamp(m_level + dir, kLevelMin, kLevelMax);
				else if (m_optFocus == 1)
				{
					// 0 = auto; then 1..hw*2
					int cur = (m_threads <= 0) ? hw : m_threads;
					int nv = cur + dir;
					if (nv < 0) nv = 0;                 // below 0 wraps to auto
					if (nv > hw * 2) nv = hw * 2;
					m_threads = nv;
				}
				else
					m_verify = !m_verify;
			}
			else if (k.key == Key::Enter)
				m_mode = Mode::Confirm;
			else if (k.key == Key::Escape)
				m_mode = Mode::Browse;
			else if (k.key == Key::Char && (k.ch == L'q' || k.ch == L'Q'))
				m_mode = Mode::Browse;
		}
	}

	bool confirm(std::function<int(const std::wstring&, int, int, bool)> convert)
	{
		for (;;)
		{
			int hw = (int)std::thread::hardware_concurrency();
			if (hw <= 0) hw = 8;
			std::vector<std::string> lines;
			lines.push_back(std::string(status::c_bold()) + "kyl4conv  —  confirm" + status::c_reset());
			lines.push_back(" " + std::string(40, '-'));
			lines.push_back(" Input    : " + w2u(m_selPath));
			lines.push_back(line_of(" Output   : ", status::c_dim(), "(auto — next to the input)", status::c_reset()));
			lines.push_back(" hc_level : " + std::to_string(m_level));
			lines.push_back(" threads  : " + (m_threads <= 0 ? "auto (" + std::to_string(hw) + ")" : std::to_string(m_threads)));
			lines.push_back(" verify   : " + std::string(m_verify ? "on" : "off"));
			lines.push_back(" " + std::string(40, '-'));
			lines.push_back(line_of(" ", status::c_dim(), "Enter convert · Esc back · q quit", status::c_reset()));
			m_screen.draw(lines);

			KeyEvent k = read_key();
			if (k.key == Key::Enter)
			{
				// Hand off to the engine: leave the alternate screen so its own
				// progress output prints cleanly to the console.
				m_screen.exit();
				int nth = (m_threads <= 0) ? hw : m_threads;
				m_lastRc = convert(m_selPath, m_level, nth, m_verify);
				m_lastMsg = (m_lastRc == 0) ? "Conversion finished successfully."
				                            : "Conversion failed or was cancelled (exit code " + std::to_string(m_lastRc) + ").";
				m_screen.enter();
				m_mode = Mode::Results;
				return false;
			}
			if (k.key == Key::Escape)
			{
				m_mode = Mode::Options;
				return false;
			}
			if (k.key == Key::Char && (k.ch == L'q' || k.ch == L'Q'))
				return true;
		}
	}

	void results()
	{
		std::vector<std::string> lines;
		lines.push_back(std::string(status::c_bold()) + "kyl4conv  —  result" + status::c_reset());
		lines.push_back(" " + std::string(40, '-'));
		if (m_lastRc == 0)
			lines.push_back(" " + std::string(status::c_green()) + "OK" + status::c_reset() + "  " + m_lastMsg);
		else
			lines.push_back(" " + std::string(status::c_red()) + "FAIL" + status::c_reset() + "  " + m_lastMsg);
		lines.push_back(" " + std::string(status::c_dim()) + "Output archive: <input name>.lz4.zar" + status::c_reset());
		lines.push_back(" " + std::string(40, '-'));
		lines.push_back(line_of(" ", status::c_dim(), "Enter back to browser · q quit", status::c_reset()));
		m_screen.draw(lines);

		KeyEvent k = read_key();
		if (k.key == Key::Char && (k.ch == L'q' || k.ch == L'Q'))
		{
			m_quit = true;
			return;
		}
		m_mode = Mode::Browse;
		refresh();
	}

	bool m_quit = false;
};

// Entry point. Returns 0 on normal quit, 100 if there is no TTY (caller should
// fall back to the CLI). `convert` performs the actual conversion.
inline int run(std::function<int(const std::wstring&, int, int, bool)> convert)
{
	if (!status::g_isTty || !status::g_useAnsi)
		return 100;
	Screen screen;
	App app(screen);
	return app.run(std::move(convert));
}

} // namespace tui_app