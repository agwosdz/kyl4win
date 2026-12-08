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
#include <exception>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "status.h"

namespace tui_app
{

namespace fs = std::filesystem;

// ---- diagnostics ----------------------------------------------------------------
//
// When the TUI dies ("briefly appears then disappears"), the window usually closes
// before any message can be read. To find out where it dies, every step of the app
// writes a timestamped line to %TEMP%\kyl4conv-tui.log. If the process crashes
// (access violation, unhandled C++ exception), the log still shows the last step
// that ran. Set KYL4_TUI_LOG=0 to disable.
inline void tui_log(const std::string& msg)
{
	static bool disabled = [] {
		wchar_t buf[16];
		DWORD n = GetEnvironmentVariableW(L"KYL4_TUI_LOG", buf, 16);
		return n > 0 && buf[0] == L'0';
	}();
	if (disabled)
		return;
	wchar_t path[MAX_PATH];
	DWORD n = GetEnvironmentVariableW(L"TEMP", path, MAX_PATH);
	if (n == 0 || n >= MAX_PATH)
		return;
	fs::path logPath = fs::path(path) / L"kyl4conv-tui.log";
	FILE* f = nullptr;
	if (fopen_s(&f, logPath.string().c_str(), "a") != 0 || !f)
		return;
	SYSTEMTIME st;
	GetLocalTime(&st);
	fprintf(f, "[%02d:%02d:%02d.%03d] %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg.c_str());
	fclose(f);
}

// Unhandled-exception filter: catches SEH exceptions (access violations, etc.)
// that C++ catch(...) does NOT catch on MinGW. Runs BEFORE the alt-screen exit,
// so the message is still readable.
LONG WINAPI tui_unhandled_filter(EXCEPTION_POINTERS* ep)
{
	std::string code;
	{
		char hex[16];
		snprintf(hex, sizeof(hex), "0x%08X", ep->ExceptionRecord->ExceptionCode);
		code = hex;
	}
	tui_log("UNHANDLED EXCEPTION code=" + code +
	        " address=" + std::to_string((uintptr_t)ep->ExceptionRecord->ExceptionAddress));
	// Leave the alternate screen so the message is visible on the main buffer.
	fputs("\x1b[0m", stdout);
	fputs("\x1b[?25h", stdout);
	fputs("\x1b[?1049l", stdout);
	fflush(stdout);
	fprintf(stderr, "\nFATAL: unhandled exception %s at %p\n",
	        code.c_str(), ep->ExceptionRecord->ExceptionAddress);
	return EXCEPTION_EXECUTE_HANDLER;
}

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
//
// Important: MOUSE_EVENT records are deliberately NOT skipped silently. With
// QuickEdit/Mark mode enabled (the Windows console default), a single click or
// any mouse activity starts a text selection, which freezes the screen and
// hides the cursor — the "frame appeared then disappeared" symptom. We log
// mouse/resize events and, on a ReadConsoleInputW failure, log the error so the
// freeze is diagnosable instead of silent.
inline KeyEvent read_key()
{
	HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
	for (;;)
	{
		INPUT_RECORD ir;
		DWORD n = 0;
		if (!::ReadConsoleInputW(hin, &ir, 1, &n))
		{
			tui_log("read_key: ReadConsoleInputW FAILED err=" + std::to_string(GetLastError()));
			return {Key::None, 0};
		}
		if (ir.EventType == MOUSE_EVENT)
		{
			tui_log("read_key: MOUSE_EVENT (selection/mark mode?) button=" +
			        std::to_string(ir.Event.MouseEvent.dwButtonState) +
			        " flags=0x" + std::to_string(ir.Event.MouseEvent.dwEventFlags));
			continue;
		}
		if (ir.EventType != KEY_EVENT)
		{
			tui_log("read_key: event type=" + std::to_string(ir.EventType) + " (ignored)");
			continue;
		}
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

// Disable QuickEdit / Insert / Mark mode on the console input handle. With these
// enabled (the Windows console default), a single mouse click or any mouse event
// starts a text selection that FREEZES the screen and hides the cursor — the
// "TUI appeared then disappeared" symptom. TUIs must own the mouse.
inline void disable_quick_edit()
{
	HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
	if (hin == INVALID_HANDLE_VALUE)
		return;
	DWORD mode = 0;
	if (!GetConsoleMode(hin, &mode))
		return;
	DWORD cleared = mode & ~(ENABLE_QUICK_EDIT_MODE | ENABLE_INSERT_MODE | ENABLE_MOUSE_INPUT);
	if (cleared != mode)
	{
		if (SetConsoleMode(hin, cleared))
			tui_log("quick-edit: disabled (mode 0x" + std::to_string(mode) + " -> 0x" + std::to_string(cleared) + ")");
		else
			tui_log("quick-edit: SetConsoleMode FAILED err=" + std::to_string(GetLastError()));
	}
	else
	{
		tui_log("quick-edit: already disabled (mode 0x" + std::to_string(mode) + ")");
	}
}

// Owns the alternate-screen session and draws padded, flicker-free frames.
class Screen
{
public:
	void enter()
	{
		if (m_in)
			return;
		disable_quick_edit();
		// Reset any inherited color/attribute state first (the "foreground and
		// background left black" bug), then switch to the alternate screen buffer
		// and hide the cursor. fflush after the initial sequences is essential:
		// conhost/ConPTY may not render the alt-screen switch until the bytes are
		// actually flushed — the first draw() below forces that.
		fputs("\x1b[0m", stdout);     // reset colors/attributes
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

	// Draw `lines` directly into the console screen buffer with
	// WriteConsoleOutputCharacter/Attribute, then force a window repaint.
	//
	// Why not VT writes: writing an ANSI frame to stdout and relying on the
	// terminal to repaint it races with conhost/Windows Terminal's event loop —
	// the diagnostic log showed spurious WINDOW_BUFFER_SIZE_EVENT records firing
	// after every keypress, and that event path blanks the frame ("appears then
	// disappears / only redraws on change"). Writing straight into the screen
	// buffer bypasses that path: the buffer IS the window, so a repaint nudge is
	// all that is needed.
	//
	// ANSI escape sequences in `lines` are interpreted here (SGR colors, bold,
	// dim) so the existing screen code keeps working; each line is clipped to the
	// window width, never mid-escape or mid-codepoint.
	void draw(const std::vector<std::string>& lines)
	{
		if (!m_in)
			return;
		HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
		if (h == INVALID_HANDLE_VALUE)
			return;
		CONSOLE_SCREEN_BUFFER_INFO info;
		if (!GetConsoleScreenBufferInfo(h, &info))
			return;

		int w = info.srWindow.Right - info.srWindow.Left + 1;
		int hgt = info.srWindow.Bottom - info.srWindow.Top + 1;
		if (w < 20) w = 80;
		if (hgt < 8) hgt = 24;

		// Default attributes for this frame.
		WORD defAttr = info.wAttributes;
		WORD curAttr = defAttr;

		// Row 0 of the visible window.
		COORD origin = {info.srWindow.Left, info.srWindow.Top};
		std::vector<WCHAR> chars((size_t)w * (size_t)hgt, L' ');
		std::vector<WORD> attrs((size_t)w * (size_t)hgt, defAttr);

		int used = 0;
		for (; used < hgt && used < (int)lines.size(); ++used)
		{
			const std::string& s = lines[used];
			size_t col = 0;   // visible columns written so far
			size_t i = 0;
			while (i < s.size() && col < (size_t)w)
			{
				unsigned char c = static_cast<unsigned char>(s[i]);
				if (c == 0x1b && i + 1 < s.size() && s[i + 1] == '[')
				{
					// Parse the CSI sequence: parameters then a final byte.
					i += 2;
					std::string params;
					while (i < s.size() && s[i] < 0x40)
					{
						params.push_back(s[i]);
						++i;
					}
					if (i < s.size())
					{
						char fin = s[i];
						++i;
						apply_sgr(params, fin, curAttr, defAttr);
					}
					continue;
				}
				// One codepoint -> one column (UTF-8 decoded).
				size_t seqLen = 1;
				if ((c & 0xE0) == 0xC0) seqLen = 2;
				else if ((c & 0xF0) == 0xE0) seqLen = 3;
				else if ((c & 0xF8) == 0xF0) seqLen = 4;
				if (i + seqLen > s.size())
					break; // truncated sequence: drop it
				WCHAR ch = decode_utf8(s.data() + i, seqLen);
				if (ch != 0)
				{
					size_t idx = (size_t)used * (size_t)w + col;
					chars[idx] = ch;
					attrs[idx] = curAttr;
				}
				++col;
				i += seqLen;
			}
			// Remaining columns on this row keep the default attr (spaces).
		}

		log_console_state("draw");
		DWORD written = 0;
		DWORD nattr = 0;
		WriteConsoleOutputCharacterW(h, chars.data(), (DWORD)chars.size(), origin, &written);
		WriteConsoleOutputAttribute(h, attrs.data(), (DWORD)attrs.size(), origin, &nattr);

		// Force the terminal window to repaint from the screen buffer.
		force_repaint();
	}

private:
	// Interpret one CSI sequence (parameters + final byte) as an SGR change and
	// update `cur`. Only the subsets the screens use are handled: m (bold), 2
	// (dim/faint), 0 (reset), 30-37 / 90-97 (foreground), 40-47 / 100-107
	// (background). Unknown sequences leave the attributes unchanged.
	static void apply_sgr(const std::string& params, char fin, WORD& cur, WORD defAttr)
	{
		if (fin != 'm')
			return; // ignore non-SGR CSI sequences
		// Split parameters on ';'.
		std::vector<int> vals;
		size_t pos = 0;
		while (pos <= params.size())
		{
			size_t nxt = params.find(';', pos);
			std::string tok = (nxt == std::string::npos) ? params.substr(pos) : params.substr(pos, nxt - pos);
			if (!tok.empty())
			{
				int v = 0;
				for (char c : tok)
				{
					if (c >= '0' && c <= '9') v = v * 10 + (c - '0');
				}
				vals.push_back(v);
			}
			if (nxt == std::string::npos) break;
			pos = nxt + 1;
		}
		if (vals.empty()) vals.push_back(0);
		for (int v : vals)
		{
			if (v == 0)       cur = defAttr;                       // reset
			else if (v == 1)  cur |= FOREGROUND_INTENSITY;         // bold
			else if (v == 2)  cur &= (WORD)~FOREGROUND_INTENSITY;  // dim
			else if (v >= 30 && v <= 37) cur = (WORD)((cur & ~7) | (v - 30 + 1)); // fg
			else if (v >= 90 && v <= 97) cur = (WORD)((cur & ~7) | (v - 90 + 8)); // bright fg
			else if (v >= 40 && v <= 47) cur = (WORD)((cur & ~0x70) | ((v - 40 + 1) << 4)); // bg
			else if (v >= 100 && v <= 107) cur = (WORD)((cur & ~0x70) | ((v - 100 + 8) << 4)); // bright bg
		}
	}

	// Decode a UTF-8 sequence of `len` bytes into a wchar_t (0 on failure).
	static WCHAR decode_utf8(const char* p, size_t len)
	{
		unsigned char b0 = static_cast<unsigned char>(p[0]);
		if (len == 1)
			return (WCHAR)b0;
		if (len == 2)
		{
			unsigned char b1 = static_cast<unsigned char>(p[1]);
			if ((b0 & 0xE0) != 0xC0 || (b1 & 0xC0) != 0x80) return 0;
			return (WCHAR)(((b0 & 0x1F) << 6) | (b1 & 0x3F));
		}
		if (len == 3)
		{
			unsigned char b1 = static_cast<unsigned char>(p[1]);
			unsigned char b2 = static_cast<unsigned char>(p[2]);
			if ((b0 & 0xF0) != 0xE0 || (b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return 0;
			return (WCHAR)(((b0 & 0x0F) << 12) | ((b1 & 0x3F) << 6) | (b2 & 0x3F));
		}
		if (len == 4)
		{
			unsigned char b1 = static_cast<unsigned char>(p[1]);
			unsigned char b2 = static_cast<unsigned char>(p[2]);
			unsigned char b3 = static_cast<unsigned char>(p[3]);
			if ((b0 & 0xF8) != 0xF0 || (b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return 0;
			WCHAR cp = (WCHAR)(((b0 & 0x07) << 18) | ((b1 & 0x3F) << 12) | ((b2 & 0x3F) << 6) | (b3 & 0x3F));
			if (cp > 0xFFFF) return 0; // no surrogate pairs in our screens
			return cp;
		}
		return 0;
	}

	// Force a full window repaint by nudging the console window rectangle. This is
	// the reliable Windows mechanism for "buffer is correct but window shows blank".
	void force_repaint()
	{
		HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
		if (h == INVALID_HANDLE_VALUE)
			return;
		CONSOLE_SCREEN_BUFFER_INFO info;
		if (!GetConsoleScreenBufferInfo(h, &info))
			return;
		// Shrink the window by one column then restore it: forces a repaint.
		SMALL_RECT rect = info.srWindow;
		if (rect.Right > rect.Left)
		{
			SMALL_RECT shrunk = rect;
			shrunk.Right -= 1;
			if (SetConsoleWindowInfo(h, TRUE, &shrunk))
			{
				SMALL_RECT restored = rect;
				SetConsoleWindowInfo(h, TRUE, &restored);
			}
		}
	}

	// Log the live console geometry/mode at draw time (diagnostic for the
	// "appears then disappears" rendering bug).
	void log_console_state(const char* where)
	{
		HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
		DWORD mode = 0;
		GetConsoleMode(h, &mode);
		CONSOLE_SCREEN_BUFFER_INFO info;
		if (GetConsoleScreenBufferInfo(h, &info))
		{
			tui_log(std::string(where) + ": buffer=" + std::to_string(info.dwSize.X) + "x" +
			        std::to_string(info.dwSize.Y) + " window=" +
			        std::to_string(info.srWindow.Right - info.srWindow.Left + 1) + "x" +
			        std::to_string(info.srWindow.Bottom - info.srWindow.Top + 1) +
			        " top=(" + std::to_string(info.srWindow.Left) + "," + std::to_string(info.srWindow.Top) + ")" +
			        " cursor=(" + std::to_string(info.dwCursorPosition.X) + "," + std::to_string(info.dwCursorPosition.Y) + ")" +
			        " mode=0x" + std::to_string(mode));
		}
		else
		{
			tui_log(std::string(where) + ": GetConsoleScreenBufferInfo FAILED err=" + std::to_string(GetLastError()));
		}
	}

	// Number of printable columns in `s`, ignoring ANSI escape sequences
	// Number of printable columns in `s`, ignoring ANSI escape sequences
	// (ESC [ ... final-byte) and counting each UTF-8 codepoint as one column.
	static size_t visible_width(const std::string& s)
	{
		size_t cols = 0;
		size_t i = 0;
		while (i < s.size())
		{
			unsigned char c = static_cast<unsigned char>(s[i]);
			if (c == 0x1b && i + 1 < s.size() && s[i + 1] == '[')
			{
				// Skip the escape sequence: ESC [ parameter bytes (0x30-0x3F)
				// and intermediate bytes (0x20-0x2F), up to a final byte (0x40-0x7E).
				i += 2;
				while (i < s.size() && (s[i] < 0x40))
					++i;
				if (i < s.size())
					++i; // consume the final byte
				continue;
			}
			if ((c & 0x80) == 0)
			{
				++cols; // ASCII
				++i;
			}
			else if ((c & 0xE0) == 0xC0)
			{
				++cols; ++i; // 2-byte sequence (skip continuations below)
				while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80)
					++i;
			}
			else if ((c & 0xF0) == 0xE0)
			{
				++cols; ++i;
				while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80)
					++i;
			}
			else if ((c & 0xF8) == 0xF0)
			{
				++cols; ++i;
				while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80)
					++i;
			}
			else
			{
				++i; // stray continuation/invalid byte: skip, count nothing
			}
		}
		return cols;
	}

	// Truncate `s` to at most `max` VISIBLE columns, never landing inside an
	// ANSI escape sequence or splitting a UTF-8 codepoint. ANSI sequences that
	// begin before the cut are kept (so color state stays balanced); printable
	// content past the cut is dropped.
	static std::string clip_visible(const std::string& s, size_t max)
	{
		if (visible_width(s) <= max)
			return s;
		std::string out;
		out.reserve(s.size());
		size_t cols = 0;
		size_t i = 0;
		while (i < s.size())
		{
			unsigned char c = static_cast<unsigned char>(s[i]);
			if (c == 0x1b && i + 1 < s.size() && s[i + 1] == '[')
			{
				// Always pass escape sequences through (they don't take columns).
				size_t start = i;
				i += 2;
				while (i < s.size() && (s[i] < 0x40))
					++i;
				if (i < s.size())
					++i;
				out.append(s, start, i - start);
				continue;
			}
			if (cols >= max)
				break; // no more room for printable content
			if ((c & 0x80) == 0)
			{
				out.push_back(s[i]);
				++cols;
				++i;
			}
			else
			{
				// Multi-byte codepoint: copy it whole if it fits.
				size_t seqLen = 1;
				if ((c & 0xE0) == 0xC0) seqLen = 2;
				else if ((c & 0xF0) == 0xE0) seqLen = 3;
				else if ((c & 0xF8) == 0xF0) seqLen = 4;
				if (i + seqLen > s.size())
					break; // truncated sequence at the end: drop it
				out.append(s, i, seqLen);
				++cols;
				i += seqLen;
			}
		}
		return out;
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

	// Main loop. `convert` runs the engine for one chosen input and returns its
	// exit code (0 = success). When `deleteSource` is set, the callback is also
	// responsible for removing the source after a successful conversion.
	// Returns 0 on quit.
	int run(std::function<int(const std::wstring&, int, int, bool, bool)> convert)
	{
		tui_log("run: start");
		m_screen.enter();
		tui_log("run: screen entered");
		m_cwd = fs::current_path();
		tui_log("run: cwd=" + m_cwd.string());
		refresh();
		tui_log("run: refresh done, entries=" + std::to_string(m_entries.size()));
		// Synthetic startup redraw: draw the first frame BEFORE the input loop
		// blocks on read_key(), so the first screen is visible without any keypress
		// (conhost/ConPTY may not render the initial alternate-screen content until
		// the bytes are flushed and an event triggers a redraw).
		{
			std::vector<std::string> boot;
			boot.push_back(std::string(status::c_bold()) + "kyl4conv" + status::c_reset());
			boot.push_back(" Loading...");
			m_screen.draw(boot);
			tui_log("run: boot frame drawn");
		}
		while (!m_quit)
		{
			bool quit = false;
			tui_log("loop: mode=" + std::string(m_mode == Mode::Browse ? "Browse" :
			                            m_mode == Mode::Options ? "Options" :
			                            m_mode == Mode::Confirm ? "Confirm" : "Results"));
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
		tui_log("run: exiting loop");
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

	std::vector<std::wstring> m_selected; // chosen inputs (one or many)
	bool m_selectMode = false;            // true once >=1 item is toggled in
	int m_level = 6;
	int m_threads = 0;      // 0 = auto (hardware concurrency)
	bool m_verify = true;
	bool m_deleteSource = false; // delete each source after a successful conversion
	size_t m_optFocus = 0;  // 0=hc_level 1=threads 2=verify 3=delete-source

	int m_lastRc = 0;
	std::string m_lastMsg;
	std::vector<std::pair<std::string, int>> m_results; // (input name, rc) per batch item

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
		tui_log("browse: enter h=" + std::to_string(h) + " listH=" + std::to_string(listH) +
		        " entries=" + std::to_string(m_entries.size()));

		for (;;)
		{
			tui_log("browse: frame cursor=" + std::to_string(m_cursor) +
			        " scroll=" + std::to_string(m_scroll) + " selected=" + std::to_string(m_selected.size()));
			// Keep the cursor visible.
			if (m_cursor < m_scroll)
				m_scroll = m_cursor;
			if (m_cursor >= m_scroll + (size_t)listH)
				m_scroll = m_cursor - (size_t)listH + 1;

			std::vector<std::string> lines;
			lines.push_back(std::string(status::c_bold()) + "kyl4conv  —  select inputs" + status::c_reset());
			lines.push_back(line_of(" ", status::c_dim(), "Path: ", m_cwd.string(), status::c_reset()));
			if (!m_selected.empty())
				lines.push_back(line_of(" ", status::c_green(), std::to_string(m_selected.size()) + " selected", status::c_reset()));
			lines.push_back(" " + std::string(40, '-'));

			int shown = 0;
			for (size_t i = m_scroll; i < m_entries.size() && shown < listH; ++i, ++shown)
			{
				const Entry& e = m_entries[i];
				bool cur = (i == m_cursor);
				std::wstring full = m_cwd / e.name;
				bool sel = std::find(m_selected.begin(), m_selected.end(), full) != m_selected.end();
				std::string marker = cur ? "> " : "  ";
				std::string check = sel ? line_of(status::c_green(), "[x]", status::c_reset()) : "[ ]";
				std::string name = w2u(e.name);
				std::string right;
				if (e.isParent)
					right = "";
				else if (e.isDir)
					right = "<dir>";
				else
					right = status::fmt_bytes((double)e.size);
				// Compose: marker + check + name ... tag/size
				std::string line = marker + check + " " + name;
				std::string meta = e.isDir ? std::string(status::c_cyan()) + e.tag + status::c_reset()
				                       : std::string(status::c_dim()) + e.tag + "  " + right + status::c_reset();
				int pad = 50 - (int)name.size();
				if (pad < 1) pad = 1;
				line += std::string((size_t)pad, ' ');
				line += meta;
				lines.push_back(cur ? status::c_bold() + line + status::c_reset() : line);
			}
			if (m_entries.empty())
				lines.push_back("  (empty or inaccessible)");

			lines.push_back(" " + std::string(40, '-'));
			lines.push_back(line_of(" ", status::c_dim(),
				"Up/Down move · Space toggle · Enter convert selection · Esc/Backspace up · q quit", status::c_reset()));

			m_screen.draw(lines);
			tui_log("browse: frame drawn, waiting for key");

			KeyEvent k = read_key();
			tui_log("browse: key=" + std::to_string((int)k.key) + " ch=" + std::to_string(k.ch));
			if (k.key == Key::Up)   { if (m_cursor > 0) m_cursor--; }
			else if (k.key == Key::Down) { if (m_cursor + 1 < m_entries.size()) m_cursor++; }
			else if (k.key == Key::Char && k.ch == L' ')
			{
				// Space toggles the current entry into/out of the selection.
				if (!m_entries.empty() && !m_entries[m_cursor].isParent)
				{
					std::wstring full = m_cwd / m_entries[m_cursor].name;
					auto it = std::find(m_selected.begin(), m_selected.end(), full);
					if (it != m_selected.end())
						m_selected.erase(it);
					else
						m_selected.push_back(full);
				}
			}
			else if (k.key == Key::Escape || k.key == Key::Backspace)
			{
				if (!m_selected.empty())
				{
					// Esc first clears the selection, then navigates up.
					m_selected.clear();
				}
				else if (!m_entries.empty() && m_entries[m_cursor].isParent)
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
				if (!m_selected.empty())
				{
					// A selection exists: Enter converts the whole selection.
					m_mode = Mode::Options;
					m_optFocus = 0;
					return false;
				}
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
					// No selection: Enter selects just this file.
					m_selected.clear();
					m_selected.push_back(m_cwd / e.name);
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
			if (m_selected.size() == 1)
				lines.push_back(line_of(" ", status::c_dim(), "Input: ", w2u(m_selected[0]), status::c_reset()));
			else
				lines.push_back(line_of(" ", status::c_dim(), std::to_string(m_selected.size()) + " inputs selected", status::c_reset()));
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
			row(3, "delete-source", m_deleteSource ? line_of(status::c_red(), "ON", status::c_reset()) : "off");

			lines.push_back(" " + std::string(40, '-'));
			lines.push_back(line_of(" ", status::c_dim(),
				"Up/Down field · Left/Right change · Tab field · Enter next · Esc back", status::c_reset()));

			m_screen.draw(lines);

			KeyEvent k = read_key();
			if (k.key == Key::Up)   m_optFocus = (m_optFocus + 3) % 4;
			else if (k.key == Key::Down) m_optFocus = (m_optFocus + 1) % 4;
			else if (k.key == Key::Tab)  m_optFocus = (m_optFocus + 1) % 4;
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
				else if (m_optFocus == 2)
					m_verify = !m_verify;
				else
					m_deleteSource = !m_deleteSource;
			}
			else if (k.key == Key::Enter)
				m_mode = Mode::Confirm;
			else if (k.key == Key::Escape)
				m_mode = Mode::Browse;
			else if (k.key == Key::Char && (k.ch == L'q' || k.ch == L'Q'))
				m_mode = Mode::Browse;
		}
	}

	bool confirm(std::function<int(const std::wstring&, int, int, bool, bool)> convert)
	{
		for (;;)
		{
			int hw = (int)std::thread::hardware_concurrency();
			if (hw <= 0) hw = 8;
			std::vector<std::string> lines;
			lines.push_back(std::string(status::c_bold()) + "kyl4conv  —  confirm" + status::c_reset());
			lines.push_back(" " + std::string(40, '-'));
			if (m_selected.size() == 1)
				lines.push_back(" Input    : " + w2u(m_selected[0]));
			else
				lines.push_back(" Input    : " + std::to_string(m_selected.size()) + " selected");
			lines.push_back(line_of(" Output   : ", status::c_dim(), "(auto — next to each input)", status::c_reset()));
			lines.push_back(" hc_level : " + std::to_string(m_level));
			lines.push_back(" threads  : " + (m_threads <= 0 ? "auto (" + std::to_string(hw) + ")" : std::to_string(m_threads)));
			lines.push_back(" verify   : " + std::string(m_verify ? "on" : "off"));
			if (m_deleteSource)
				lines.push_back(line_of(" ", status::c_red(), "delete-source: ON", status::c_reset(),
				                      status::c_dim(), "  (sources removed after success)", status::c_reset()));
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
				m_results.clear();
				int okCount = 0;
				for (const auto& sel : m_selected)
				{
					status::phase("Converting: " + w2u(sel));
					int rc = convert(sel, m_level, nth, m_verify, m_deleteSource);
					m_results.emplace_back(w2u(sel), rc);
					if (rc == 0)
						okCount++;
				}
				m_lastRc = (okCount == (int)m_selected.size()) ? 0 : 1;
				m_lastMsg = std::to_string(okCount) + " of " + std::to_string(m_selected.size()) + " converted successfully.";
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
		// Per-item results (batch): one line each, OK/FAIL + the input name.
		for (const auto& [name, rc] : m_results)
		{
			std::string mark = (rc == 0) ? line_of(status::c_green(), "OK", status::c_reset())
			                             : line_of(status::c_red(), "FAIL", status::c_reset());
			lines.push_back(line_of("   ", mark, "  ", name));
		}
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
		m_selected.clear();
		refresh();
	}

	bool m_quit = false;
};

// Print the live console state to stderr (diagnostic for rendering problems).
// Does not touch the screen buffer. Run `kyl4conv.exe --tui-debug` to see it.
inline void print_console_state()
{
	HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
	fprintf(stderr, "--- console state ---\n");
	DWORD mode = 0;
	BOOL isConsole = GetConsoleMode(h, &mode);
	fprintf(stderr, "isConsole        : %d\n", (int)isConsole);
	if (isConsole)
	{
		fprintf(stderr, "mode             : 0x%08X\n", mode);
		fprintf(stderr, "  VT processing  : %d\n", (int)((mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) ? 1 : 0));
		fprintf(stderr, "  PROCESSED_OUT  : %d\n", (int)((mode & ENABLE_PROCESSED_OUTPUT) ? 1 : 0));
	}
	fprintf(stderr, "outputCP         : %u\n", GetConsoleOutputCP());
	fprintf(stderr, "g_isTty          : %d\n", (int)status::g_isTty);
	fprintf(stderr, "g_useAnsi        : %d\n", (int)status::g_useAnsi);
	CONSOLE_SCREEN_BUFFER_INFO info;
	if (GetConsoleScreenBufferInfo(h, &info))
	{
		fprintf(stderr, "buffer           : %dx%d\n", info.dwSize.X, info.dwSize.Y);
		fprintf(stderr, "window           : %dx%d (top-left %d,%d)\n",
		        info.srWindow.Right - info.srWindow.Left + 1,
		        info.srWindow.Bottom - info.srWindow.Top + 1,
		        info.srWindow.Left, info.srWindow.Top);
		fprintf(stderr, "attributes       : 0x%04X\n", info.wAttributes);
		fprintf(stderr, "cursor           : (%d,%d)\n", info.dwCursorPosition.X, info.dwCursorPosition.Y);
	}
	else
	{
		fprintf(stderr, "GetConsoleScreenBufferInfo failed (err %lu)\n", GetLastError());
	}
	fprintf(stderr, "--- end ---\n");
}

// Entry point. Returns 0 on normal quit, 100 if there is no TTY (caller should
// fall back to the CLI), 3 on an internal error (message already printed).
// `convert` performs the actual conversion for one input;
// the bool is the delete-source flag (the callback removes the source on success).
inline int run(std::function<int(const std::wstring&, int, int, bool, bool)> convert)
{
	if (!status::g_isTty || !status::g_useAnsi)
		return 100;
	// Catch SEH exceptions (access violations, etc.) that C++ catch(...) does not
	// catch on MinGW: log them, leave the alt screen, and report.
	SetUnhandledExceptionFilter(tui_unhandled_filter);
	tui_log("=== tui_app::run ===");
	Screen screen;
	App app(screen);
	try
	{
		return app.run(std::move(convert));
	}
	catch (const std::exception& e)
	{
		// Leave the alternate screen so the error is readable on the main buffer
		// instead of being erased when the window closes.
		tui_log("run: C++ exception: " + std::string(e.what()));
		screen.exit();
		fprintf(stderr, "TUI error: %s\n", e.what());
		return 3;
	}
	catch (...)
	{
		tui_log("run: unknown C++ exception");
		screen.exit();
		fprintf(stderr, "TUI error: unknown exception\n");
		return 3;
	}
}

} // namespace tui_app