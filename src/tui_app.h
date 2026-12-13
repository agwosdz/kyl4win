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

#ifdef _WIN32
#include <windows.h>
#else
#include <termios.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <mutex>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "status.h"

#ifdef _WIN32
inline int plat_pid() { return (int)::GetCurrentProcessId(); }
#else
inline int plat_pid() { return (int)::getpid(); }
#endif

namespace tui_app
{
#ifdef _WIN32
#else

#endif


namespace fs = std::filesystem;

// The output archive path resolved by the most recent convert_one() call, set by the engine
// (kyl4conv.cpp) after each conversion. The Results screen shows it so the user sees the actual
// archive filename rather than a generic placeholder. Empty when nothing was converted.
extern std::wstring g_lastOutputPath;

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
#ifdef _WIN32
		wchar_t buf[16];
		DWORD n = GetEnvironmentVariableW(L"KYL4_TUI_LOG", buf, 16);
		return n > 0 && buf[0] == L'0';
#else
		const char* e = std::getenv("KYL4_TUI_LOG");
		return e && e[0] == '0';
#endif
	}();
	if (disabled)
		return;
#ifdef _WIN32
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
	char stamp[32];
	std::snprintf(stamp, sizeof(stamp), "%02d:%02d:%02d.%03d",
	             st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
	fprintf(f, "[%s] %s\n", stamp, msg.c_str());
	fclose(f);
#else
	const char* tmp = std::getenv("TEMP");
	if (!tmp) tmp = "/tmp";
	fs::path logPath = fs::path(tmp) / "kyl4conv-tui.log";
	FILE* f = std::fopen(logPath.string().c_str(), "a");
	if (!f)
		return;
	std::time_t tt = std::time(nullptr);
	std::tm tmv{};
	localtime_r(&tt, &tmv);
	char stamp[32];
	std::strftime(stamp, sizeof(stamp), "%H:%M:%S", &tmv);
	fprintf(f, "[%s] %s\n", stamp, msg.c_str());
	fclose(f);
#endif
}

// Unhandled-exception filter: catches SEH exceptions (access violations, etc.)
// that C++ catch(...) does NOT catch on MinGW. Runs BEFORE the alt-screen exit,
// so the message is still readable.
#ifdef _WIN32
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
#else
static int tui_unhandled_filter(int) { return 0; }
#endif


// ---- keyboard -----------------------------------------------------------------

enum class Key { Up, Down, Left, Right, Enter, Backspace, Escape, Tab, Char, Click, Home, End, PageUp, PageDown, Resize, None };

struct KeyEvent
{
	Key key = Key::None;
	uint32_t ch = 0;   // for Key::Char
	int mx = 0, my = 0; // for Key::Click (console cell coordinates)
};

// Blocking read of one key press. Arrow keys / Enter / Esc / Backspace / Tab are
// translated; printable characters come back as Key::Char with the UTF-16 code.
// Non-key events (mouse, window-buffer resizes) and key-up records are skipped.
// QuickEdit/Mark mode is disabled on entry (see disable_quick_edit) so a stray
// click cannot start a text selection that freezes the screen.
#ifdef _WIN32
#else
static uint32_t decode_utf8(const char* p, size_t len)
{
	if (len == 0) return 0;
	unsigned char c = (unsigned char)p[0];
	if (len == 1) return c;
	if ((c & 0xE0) == 0xC0 && len >= 2)
		return ((uint32_t)(c & 0x1F) << 6) | ((unsigned char)p[1] & 0x3F);
	if ((c & 0xF0) == 0xE0 && len >= 3)
		return ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)((unsigned char)p[1] & 0x3F) << 6) | ((unsigned char)p[2] & 0x3F);
	if ((c & 0xF8) == 0xF0 && len >= 4)
		return ((uint32_t)(c & 0x07) << 18) | ((uint32_t)((unsigned char)p[1] & 0x3F) << 12) | ((uint32_t)((unsigned char)p[2] & 0x3F) << 6) | ((unsigned char)p[3] & 0x3F);
	return c;
}
#endif

inline KeyEvent read_key()
{
#ifdef _WIN32
	HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
	for (;;)
	{
		INPUT_RECORD ir;
		DWORD n = 0;
		if (!::ReadConsoleInputW(hin, &ir, 1, &n))
		{
			tui_log("read_key: ReadConsoleInputW FAILED err=" + std::to_string(GetLastError()));
			// stdin is not a console (piped/redirected): do not spin — yield and
			// report None so callers can decide (the app exits on repeated None).
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			return {Key::None, 0};
		}
		// Resize events are SKIPPED here: conhost emits one per repaint, so
		// returning them as keys buries real input under a flood. Resizes are
		// detected by polling the console size in the frame loops instead.
		if (ir.EventType == WINDOW_BUFFER_SIZE_EVENT)
			continue;
		if (ir.EventType == MOUSE_EVENT)
		{
			const MOUSE_EVENT_RECORD& m = ir.Event.MouseEvent;
			if (m.dwEventFlags & MOUSE_WHEELED)
				return ((int)m.dwButtonState & 0xFFFF) > 0 ? KeyEvent{Key::Up, 0, 0, 0}
				                                           : KeyEvent{Key::Down, 0, 0, 0};
			if ((m.dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED) &&
			    !(m.dwEventFlags & DOUBLE_CLICK))
				return KeyEvent{Key::Click, 0, m.dwMousePosition.X, m.dwMousePosition.Y};
			if ((m.dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED) &&
			    (m.dwEventFlags & DOUBLE_CLICK))
				return KeyEvent{Key::Enter, 0, m.dwMousePosition.X, m.dwMousePosition.Y};
			continue;
		}
		if (ir.EventType != KEY_EVENT)
			continue; // menu events: not input
		const KEY_EVENT_RECORD& k = ir.Event.KeyEvent;
		if (!k.bKeyDown)
			continue; // ignore key-up records

		switch (k.wVirtualKeyCode)
		{
		case VK_UP:    return {Key::Up, 0};
		case VK_DOWN:  return {Key::Down, 0};
		case VK_LEFT:  return {Key::Left, 0};
		case VK_RIGHT: return {Key::Right, 0};
		case VK_RETURN: return {Key::Enter, 0};
		case VK_BACK:  return {Key::Backspace, 0};
		case VK_ESCAPE:return {Key::Escape, 0};
		case VK_TAB:   return {Key::Tab, 0};
		case VK_HOME:  return {Key::Home, 0};
		case VK_END:   return {Key::End, 0};
		case VK_PRIOR: return {Key::PageUp, 0};
		case VK_NEXT:  return {Key::PageDown, 0};
		}
		wchar_t c = k.uChar.UnicodeChar;
		if (c != 0)
			return {Key::Char, static_cast<uint32_t>(c)};
	}
#else
	unsigned char c = 0;
	ssize_t r = ::read(0, &c, 1);
	if (r <= 0)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		return {Key::None, 0};
	}
	if (c == '\r' || c == '\n')
		return {Key::Enter, 0};
	if (c == 0x7f || c == 0x08)
		return {Key::Backspace, 0};
	if (c == 0x1b)
	{
		unsigned char c2 = 0;
		if (::read(0, &c2, 1) <= 0)
			return {Key::Escape, 0};
		if (c2 != '[')
			return {Key::Escape, 0};
		std::string params;
		char fin = 0;
		for (;;)
		{
			unsigned char pc = 0;
			if (::read(0, &pc, 1) <= 0)
				break;
			if (pc >= 0x40 && pc <= 0x7e) { fin = (char)pc; break; }
			params.push_back((char)pc);
		}
		if (params.size() >= 2 && params[0] == '<')
		{
			int btn = 0, mx = 0, my = 0;
			sscanf(params.c_str() + 1, "%d;%d;%d", &btn, &mx, &my);
			return {Key::Click, 0, mx, my};
		}
		if (fin == 'A') return {Key::Up, 0};
		if (fin == 'B') return {Key::Down, 0};
		if (fin == 'C') return {Key::Right, 0};
		if (fin == 'D') return {Key::Left, 0};
		if (fin == 'H') return {Key::Home, 0};
		if (fin == 'F') return {Key::End, 0};
		if (params == "5~") return {Key::PageUp, 0};
		if (params == "6~") return {Key::PageDown, 0};
		return {Key::None, 0};
	}
	size_t seqLen = 1;
	if ((c & 0xE0) == 0xC0) seqLen = 2;
	else if ((c & 0xF0) == 0xE0) seqLen = 3;
	else if ((c & 0xF8) == 0xF0) seqLen = 4;
	std::string seq(1, (char)c);
	for (size_t k = 1; k < seqLen; ++k)
	{
		unsigned char pc = 0;
		if (::read(0, &pc, 1) <= 0) break;
		seq.push_back((char)pc);
	}
	uint32_t cp = decode_utf8(seq.data(), seq.size());
	return {Key::Char, cp};
#endif
}


// Non-blocking key poll: returns a key if one is already pending, else None.
// Used by the live conversion frame so Esc/q can cancel without a blocking read.
inline KeyEvent try_key()
{
#ifdef _WIN32
	HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
	INPUT_RECORD ir;
	DWORD n = 0;
	if (!::PeekConsoleInputW(hin, &ir, 1, &n) || n == 0)
		return {Key::None, 0, 0, 0};
	if (ir.EventType != KEY_EVENT)
	{
		::ReadConsoleInputW(hin, &ir, 1, &n);
		return {Key::None, 0, 0, 0};
	}
	const KEY_EVENT_RECORD& k = ir.Event.KeyEvent;
	if (!k.bKeyDown)
	{
		::ReadConsoleInputW(hin, &ir, 1, &n);
		return {Key::None, 0, 0, 0};
	}
	::ReadConsoleInputW(hin, &ir, 1, &n);
	switch (k.wVirtualKeyCode)
	{
	case VK_UP:    return {Key::Up, 0, 0, 0};
	case VK_DOWN:  return {Key::Down, 0, 0, 0};
	case VK_LEFT:  return {Key::Left, 0, 0, 0};
	case VK_RIGHT: return {Key::Right, 0, 0, 0};
	case VK_RETURN:return {Key::Enter, 0, 0, 0};
	case VK_BACK:  return {Key::Backspace, 0, 0, 0};
	case VK_ESCAPE:return {Key::Escape, 0, 0, 0};
	case VK_TAB:   return {Key::Tab, 0, 0, 0};
	case VK_HOME:  return {Key::Home, 0, 0, 0};
	case VK_END:   return {Key::End, 0, 0, 0};
	}
	wchar_t c = k.uChar.UnicodeChar;
	if (c != 0)
		return {Key::Char, (uint32_t)c, 0, 0};
	return {Key::None, 0, 0, 0};
#else
	unsigned char c = 0;
	ssize_t r = ::read(0, &c, 1);
	if (r <= 0)
		return {Key::None, 0};
	if (c == '\r' || c == '\n')
		return {Key::Enter, 0};
	if (c == 'q')
		return {Key::Escape, 0};
	if (c == 0x1b)
	{
		unsigned char c2 = 0;
		if (::read(0, &c2, 1) <= 0)
			return {Key::Escape, 0};
		if (c2 != '[')
			return {Key::Escape, 0};
		std::string params;
		char fin = 0;
		for (;;)
		{
			unsigned char pc = 0;
			if (::read(0, &pc, 1) <= 0)
				break;
			if (pc >= 0x40 && pc <= 0x7e) { fin = (char)pc; break; }
			params.push_back((char)pc);
		}
		if (fin == 'A') return {Key::Up, 0};
		if (fin == 'B') return {Key::Down, 0};
		return {Key::None, 0};
	}
	return {Key::None, 0};
#endif
}


// ---- screen -------------------------------------------------------------------

// Disable QuickEdit / Insert / Mark mode on the console input handle. With these
// enabled (the Windows console default), a single mouse click or any mouse event
// starts a text selection that FREEZES the screen and hides the cursor — the
// "TUI appeared then disappeared" symptom. TUIs must own the mouse.
inline void disable_quick_edit()
{
#ifdef _WIN32
	HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
	if (hin == INVALID_HANDLE_VALUE)
		return;
	DWORD mode = 0;
	if (!GetConsoleMode(hin, &mode))
		return;
	DWORD cleared = (mode & ~(ENABLE_QUICK_EDIT_MODE | ENABLE_INSERT_MODE)) | ENABLE_MOUSE_INPUT;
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
#else
	(void)0; // termios raw mode is set in run(); nothing to disable on POSIX.
#endif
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
#ifdef _WIN32
		CONSOLE_SCREEN_BUFFER_INFO info;
		HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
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

	int height() const
	{
#ifdef _WIN32
		CONSOLE_SCREEN_BUFFER_INFO info;
		HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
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
#ifdef _WIN32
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

		DWORD written = 0;
		DWORD nattr = 0;
		WriteConsoleOutputCharacterW(h, chars.data(), (DWORD)chars.size(), origin, &written);
		WriteConsoleOutputAttribute(h, attrs.data(), (DWORD)attrs.size(), origin, &nattr);

		// Force the terminal window to repaint from the screen buffer.
		force_repaint();
	#else
		if (!m_in)
			return;
		int w = width();
		int hgt = height();
		std::string out;
		out.reserve(4096);
		out += "\x1b[H";
		for (int row = 0; row < hgt && row < (int)lines.size(); ++row)
		{
			out += "\x1b[" + std::to_string(row + 1) + ";1H";
			const std::string& ln = lines[row];
			size_t cols = 0, i2 = 0;
			while (i2 < ln.size() && cols < (size_t)w)
			{
				unsigned char c = (unsigned char)ln[i2];
				size_t seqLen = 1;
				if ((c & 0xE0) == 0xC0) seqLen = 2;
				else if ((c & 0xF0) == 0xE0) seqLen = 3;
				else if ((c & 0xF8) == 0xF0) seqLen = 4;
				if (i2 + seqLen > ln.size())
					break;
				out.append(ln, i2, seqLen);
				i2 += seqLen;
				if (c != 0x1b)
					++cols;
			}
			out += "\x1b[0m\x1b[K";
		}
		fwrite(out.data(), 1, out.size(), stdout);
		std::fflush(stdout);
#endif
}


private:
	// Interpret one CSI sequence (parameters + final byte) as an SGR change and
	// update `cur`. Only the subsets the screens use are handled: m (bold), 2
	// (dim/faint), 0 (reset), 30-37 / 90-97 (foreground), 40-47 / 100-107
	// (background). Unknown sequences leave the attributes unchanged.
#ifdef _WIN32
	static void apply_sgr(const std::string& params, char fin, WORD& cur, WORD defAttr)
	{
#ifdef _WIN32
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
	#else
		(void)params; (void)fin; (void)cur; (void)defAttr;
	#endif
}
#else
	static void apply_sgr(const std::string&, char, uint16_t&, uint16_t) {}
#endif


	// Decode a UTF-8 sequence of `len` bytes into a wchar_t (0 on failure).
#ifdef _WIN32
	static WCHAR decode_utf8(const char* p, size_t len)
	{
		unsigned char b0 = static_cast<unsigned char>(p[0]);
		if (len == 1)
			return (WCHAR)b0;
		if ((b0 & 0xE0) == 0xC0 && len >= 2)
			return (WCHAR)(((b0 & 0x1F) << 6) | ((unsigned char)p[1] & 0x3F));
		if ((b0 & 0xF0) == 0xE0 && len >= 3)
			return (WCHAR)(((b0 & 0x0F) << 12) | (((unsigned char)p[1] & 0x3F) << 6) | ((unsigned char)p[2] & 0x3F));
		if ((b0 & 0xF8) == 0xF0 && len >= 4)
			return (WCHAR)(((b0 & 0x07) << 18) | (((unsigned char)p[1] & 0x3F) << 12) | (((unsigned char)p[2] & 0x3F) << 6) | ((unsigned char)p[3] & 0x3F));
		return (WCHAR)b0;
	}
#else
	static uint32_t decode_utf8(const char* p, size_t len) { (void)p; (void)len; return 0; }
#endif


	// Force a full window repaint by nudging the console window rectangle. This is
	// the reliable Windows mechanism for "buffer is correct but window shows blank".
	void force_repaint()
	{
#ifdef _WIN32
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
	#else
	std::fflush(stdout);
#endif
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

inline std::wstring u2w(const std::string& s)
{
#ifdef _WIN32
	if (s.empty())
		return {};
	int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
	if (len <= 0)
		return {};
	std::wstring out((size_t)len, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), len);
	return out;
#else
	return plat::u82w(s);
#endif
}

// Extension-based type tag for the browser (a UI hint only; the engine does the
// real format detection). Never claims more than the extension can tell us.
inline std::string type_tag(const fs::path& p, bool isDir)
{
	if (isDir)
		return "folder";
	std::wstring ext = p.extension().wstring();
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
		load_config();
		m_screen.enter();
		m_cwd = fs::current_path();
		refresh();
		// Synthetic startup redraw: draw the first frame BEFORE the input loop
		// blocks on read_key(), so the first screen is visible without any keypress.
		{
			std::vector<std::string> boot;
			boot.push_back(std::string(status::c_bold()) + "kyl4conv" + status::c_reset());
			boot.push_back(" Loading...");
			m_screen.draw(boot);
		}
		tui_log("run: pre-loop mode=" + std::to_string((int)m_mode));
		while (!m_quit)
		{
			tui_log("run: loop mode=" + std::to_string((int)m_mode));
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
		save_config();
		m_screen.exit();
		return 0;
	}

private:
	// ---- persistence (%APPDATA%\kyl4conv\config.txt) ----
	static std::wstring config_path()
	{
#ifdef _WIN32
		wchar_t buf[MAX_PATH];
		DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
		if (n == 0 || n >= MAX_PATH)
			return {};
		fs::path dir = fs::path(buf) / L"kyl4conv";
#else
		const char* home = std::getenv("HOME");
		if (!home)
			return {};
		fs::path dir = fs::path(home) / ".config" / "kyl4conv";
#endif
		std::error_code ec;
		fs::create_directories(dir, ec);
		return (dir / L"config.txt").wstring();
	}

	void load_config()
	{
		std::wstring path = config_path();
		if (path.empty())
			return;
		std::ifstream f{fs::path(path)};
		if (!f)
			return;
		std::string line;
		bool inQueue = false;
		while (std::getline(f, line))
		{
			if (line.empty())
				continue;
			if (line == "[queue]")
			{
				inQueue = true;
				continue;
			}
			if (inQueue)
			{
				m_selected.push_back(u2w(line));
				continue;
			}
			auto eq = line.find('=');
			if (eq == std::string::npos)
				continue;
			std::string k = line.substr(0, eq), v = line.substr(eq + 1);
			if (k == "level") m_level = std::clamp(std::stoi(v), kLevelMin, kLevelMax);
			else if (k == "threads") m_threads = std::stoi(v);
			else if (k == "verify") m_verify = (v == "1");
			else if (k == "deletesource") m_deleteSource = (v == "1");
			else if (k == "sort") m_sort = std::clamp(std::stoi(v), 0, 2);
			else if (k == "typefilter") m_typeFilter = std::clamp(std::stoi(v), 0, 3);
			else if (k == "showhidden") m_showHidden = (v == "1");
		}
	}

	void save_config()
	{
		std::wstring path = config_path();
		if (path.empty())
			return;
		std::ofstream f{fs::path(path)};
		if (!f)
			return;
		f << "level=" << m_level << "\n"
		  << "threads=" << m_threads << "\n"
		  << "verify=" << (m_verify ? 1 : 0) << "\n"
		  << "deletesource=" << (m_deleteSource ? 1 : 0) << "\n"
		  << "sort=" << m_sort << "\n"
		  << "typefilter=" << m_typeFilter << "\n"
		  << "showhidden=" << (m_showHidden ? 1 : 0) << "\n"
		  << "[queue]\n";
		for (const auto& sel : m_selected)
			f << w2u(sel) << "\n";
	}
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
	bool m_verify = false; // verify is opt-in (matches the CLI default)
	bool m_deleteSource = false; // delete each source after a successful conversion
	size_t m_optFocus = 0;  // 0=hc_level 1=threads 2=verify 3=delete-source
	bool m_pendingConvert = false; // set by the S key: start conversion without review
	std::wstring m_filter;      // '/'-mode filter on the browser list
	bool m_filtering = false;   // true while typing into the filter
	bool m_help = false;        // key-help overlay shown
	int m_sort = 0;            // 0 name, 1 size, 2 type
	int m_typeFilter = 0;      // 0 all, 1 .pkg, 2 .zar, 3 images
	bool m_showHidden = false; // list hidden/system dirs too
	int m_lastW = 0, m_lastH = 0; // console size at last frame (resize detection)

	int m_lastRc = 0;
	std::string m_lastMsg;

	// Per-batch-item conversion record for the Results screen.
	struct ResultItem
	{
		std::string inputName;    // original input path (UTF-8)
		uint64_t inputSize = 0;   // original size in bytes (file size, or recursive folder total)
		std::string outputName;   // resolved output archive path (empty when not converted)
		uint64_t outputSize = 0;  // archive size in bytes (0 when not converted)
		int rc = 0;               // 0 = converted, 4 = inspected, other = failed
		bool hasSize = false;     // false when the input size could not be measured
	};
	std::vector<ResultItem> m_results;
	std::mutex m_liveMx;                 // guards m_liveDone
	std::vector<std::string> m_liveDone; // names finished so far in this run

	static constexpr int kLevelMin = 2;
	static constexpr int kLevelMax = 12;

	// ---- directory listing ----
	// Hidden/system directories that are never useful conversion inputs and must
	// not be listed in the browser (e.g. $RECYCLE.BIN at a drive root, $Recycle.Bin
	// on older systems, System Volume Information). Comparison is case-insensitive
	#ifdef _WIN32
#define plat_wcsnicmp _wcsnicmp
#else
#define plat_wcsnicmp wcsncasecmp
#endif
// because Windows filenames are case-insensitive.
	static bool is_hidden_system_dir(const std::wstring& name)
	{
		if (name.size() == 12 && plat_wcsnicmp(name.c_str(), L"$RECYCLE.BIN", 12) == 0)
			return true;
		if (name.size() == 12 && plat_wcsnicmp(name.c_str(), L"$Recycle.Bin", 12) == 0)
			return true;
		if (name.size() == 24 && plat_wcsnicmp(name.c_str(), L"System Volume Information", 24) == 0)
			return true;
		return false;
	}

	// Enumerate the system's drives for the top-level drive selector. Returns the ready
	// fixed/removable/network drives as "C:", "D:", ... in ascending order. Optical drives
	// and empty removable slots are skipped (they cannot hold conversion inputs usefully).
	static std::vector<std::wstring> list_drives()
	{
#ifdef _WIN32
#else
		std::vector<std::wstring> drives;
		const char* home = std::getenv("HOME");
		if (home)
			drives.push_back(plat::u82w(home));
		drives.push_back(L"/");
		return drives;
#endif
}

	// Total size in bytes of an input: the file size for a regular file, or the recursive
	// sum of regular files for a directory (symlinks/inaccessible entries skipped). Returns
	// false only when the path cannot be stat'd at all.
	static bool measure_input_size(const std::wstring& path, uint64_t& outBytes)
	{
		namespace fs = std::filesystem;
		std::error_code ec;
		if (fs::is_directory(path, ec))
		{
			uint64_t total = 0;
			for (fs::recursive_directory_iterator it(path, fs::directory_options::skip_permission_denied, ec), end;
			     it != end && !ec; it.increment(ec))
			{
				if (it->is_regular_file(ec))
				{
					uintmax_t sz = it->file_size(ec);
					if (!ec)
						total += (uint64_t)sz;
				}
			}
			outBytes = total;
			return true;
		}
		uintmax_t sz = fs::file_size(path, ec);
		if (ec)
			return false;
		outBytes = (uint64_t)sz;
		return true;
	}

	// Format a byte count for the Results summary (e.g. "1.23 GB", "456.0 MB", "12.3 KB").
	static std::string fmt_size(uint64_t bytes)
	{
		const double kb = 1024.0, mb = kb * 1024.0, gb = mb * 1024.0;
		char buf[64];
		if (bytes >= (uint64_t)gb)
			snprintf(buf, sizeof(buf), "%.2f GB", (double)bytes / gb);
		else if (bytes >= (uint64_t)mb)
			snprintf(buf, sizeof(buf), "%.1f MB", (double)bytes / mb);
		else if (bytes >= (uint64_t)kb)
			snprintf(buf, sizeof(buf), "%.1f KB", (double)bytes / kb);
		else
			snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)bytes);
		return buf;
	}

	// Format a compression ratio as a percentage (e.g. "38.0%").
	static std::string fmt_pct(double pct)
	{
		char buf[32];
		snprintf(buf, sizeof(buf), "%.1f%%", pct);
		return buf;
	}

	// Render a progress bar of `width` cells from a 0..1 fraction.
	static std::string bar_str(double frac, int width)
	{
		if (frac < 0) frac = 0;
		if (frac > 1) frac = 1;
		int fill = (int)(frac * width);
		return std::string(status::c_green()) + "[" + std::string((size_t)fill, '=') +
		       std::string((size_t)(width - fill), ' ') + "]" + status::c_reset();
	}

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
			e.name = it->path().filename().wstring();
			std::error_code sec;
			e.isDir = it->is_directory(sec);
			if (e.isDir)
			{
				// Hidden/system dirs (recycle bin etc.) only when toggled in.
				if (!m_showHidden && is_hidden_system_dir(e.name))
					continue;
				e.tag = "folder";
			}
			else
			{
				e.size = it->is_regular_file(sec) ? it->file_size(sec) : 0;
				e.tag = type_tag(it->path(), false);
			}
			(e.isDir ? dirs : files).push_back(e);
		}
		auto cmp = [](const Entry& a, const Entry& b) { return a.name < b.name; };
		auto cmpSize = [](const Entry& a, const Entry& b)
		{
			if (a.isDir != b.isDir) return a.isDir; // folders first regardless
			return a.size > b.size;
		};
		auto cmpType = [](const Entry& a, const Entry& b)
		{
			if (a.isDir != b.isDir) return a.isDir;
			return a.tag < b.tag;
		};
		auto c = m_sort == 1 ? cmpSize : (m_sort == 2 ? cmpType : cmp);
		std::sort(dirs.begin(), dirs.end(), c);
		std::sort(files.begin(), files.end(), c);
		// Type filter: .pkg / .zar / images.
		if (m_typeFilter)
		{
			auto extOf = [&](const Entry& e)
			{
				size_t d = e.name.find_last_of(L'.');
				std::wstring ext = d == std::wstring::npos ? std::wstring() : e.name.substr(d);
				for (auto& ch : ext) ch = (wchar_t)towlower(ch);
				return ext;
			};
			auto want = [&](const Entry& e)
			{
				if (e.isDir) return true;
				std::wstring ext = extOf(e);
				if (m_typeFilter == 1) return ext == L".pkg";
				if (m_typeFilter == 2) return ext == L".zar";
				return ext == L".exfat" || ext == L".ffpfsc" || ext == L".ffpkg";
			};
			files.erase(std::remove_if(files.begin(), files.end(),
				  [&](const Entry& e) { return !want(e); }), files.end());
		}
		// '/'-mode filter: case-insensitive substring match on the entry name.
		if (!m_filter.empty())
		{
			auto match = [&](const Entry& e)
			{
				return plat_wcsnicmp(e.name.c_str(), m_filter.c_str(), m_filter.size()) == 0 ||
				       std::wstring(e.name).find(m_filter) != std::wstring::npos;
			};
			dirs.erase(std::remove_if(dirs.begin(), dirs.end(),
				  [&](const Entry& e) { return !match(e); }), dirs.end());
			files.erase(std::remove_if(files.begin(), files.end(),
				  [&](const Entry& e) { return !match(e); }), files.end());
		}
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

	// Key-help overlay: replaces the current frame while shown; any key closes it.
	static std::vector<std::string> help_lines()
	{
		std::vector<std::string> lines;
		lines.push_back(std::string(status::c_bold()) + "kyl4conv  —  keys" + status::c_reset());
		lines.push_back(" " + std::string(40, '-'));
		auto row = [&](const std::string& k, const std::string& v)
		{
			lines.push_back(line_of("   ", status::c_green(), k, status::c_reset(),
				  std::string(std::max(1, 22 - (int)k.size()), ' '), v));
		};
		lines.push_back(line_of(" ", status::c_bold(), "Browse", status::c_reset()));
		row("Up/Down", "move");
		row("Home/End", "top / bottom");
		row("PageUp/PgDn", "page the list");
		row("o / T / H", "sort / type filter / hidden");
		row("c", "clear selection");
		row("1-9 / Left/Right", "jump / cycle drives");
		row("/", "start filter (type to narrow)");
		row("Space", "toggle selection");
		row("Enter / S", "open folder / convert");
		row("Esc / Backspace", "clear filter/selection, go up");
		row("click / dbl-click", "move cursor / confirm");
		row("?", "this help");
		row("q", "quit");
		lines.push_back(line_of(" ", status::c_bold(), "Options", status::c_reset()));
		row("Up/Down/Tab", "field · Left/Right change");
		row("S", "start now · Enter review");
		lines.push_back(" " + std::string(40, '-'));
		lines.push_back(line_of(" ", status::c_dim(), "any key closes this help", status::c_reset()));
		return lines;
	}

	bool browse()
	{
		tui_log("browse: enter");
		// Resize detection: conhost's buffer-size events are unreliable, so compare
		// the polled console size against the last frame and redraw when it changed.
		if (m_screen.width() != m_lastW || m_screen.height() != m_lastH)
		{
			m_lastW = m_screen.width();
			m_lastH = m_screen.height();
		}
		int h = m_screen.height();
		// Line budget: title, drive bar, path, (optional) selection, separator, list,
		// separator, help = up to 8 chrome lines; the list gets the rest.
		int listH = std::max(3, h - 7);

		for (;;)
		{
			// Keep the cursor visible.
			if (m_cursor < m_scroll)
				m_scroll = m_cursor;
			if (m_cursor >= m_scroll + (size_t)listH)
				m_scroll = m_cursor - (size_t)listH + 1;

			// Enumerate drives and resolve the current drive EVERY frame (cheap) so the
			// selector bar and its highlight stay in sync after a drive jump or folder
			// navigation, and pick up drives inserted/removed while the TUI is open.
			std::vector<std::wstring> drives = list_drives();
			std::wstring curDrive;
			if (!m_cwd.empty())
			{
				std::wstring root = m_cwd.root_path().wstring();
				if (root.size() >= 2)
					curDrive = root.substr(0, 2); // "C:"
			}

			std::vector<std::string> lines;
			lines.push_back(std::string(status::c_bold()) + "kyl4conv  —  select inputs" + status::c_reset());

			// Drive selector bar: one entry per drive, the current one highlighted.
			// Number keys 1..9 jump to that drive (see the key handler below).
			{
				std::string bar = line_of(" ", status::c_dim(), "Drives:", status::c_reset());
				for (size_t i = 0; i < drives.size(); i++)
				{
					std::string label = w2u(drives[i]);
					bool active = (drives[i] == curDrive);
					std::string num = std::to_string(i + 1);
					if (active)
						bar += line_of("  [", status::c_green(), status::c_bold()) + num + ":" + label + status::c_reset() + "]";
					else
						bar += line_of("   ", status::c_dim()) + num + ":" + label + " ";
				}
				lines.push_back(bar);
			}

			{
				std::string flags;
				if (m_sort) flags += line_of(" sort=", status::c_cyan(),
					 m_sort == 1 ? "size" : "type", status::c_reset());
				if (m_typeFilter) flags += line_of(" type=", status::c_cyan(),
					 m_typeFilter == 1 ? ".pkg" : (m_typeFilter == 2 ? ".zar" : "images"), status::c_reset());
				if (m_showHidden) flags += line_of(" hidden=on", status::c_cyan());
				if (!flags.empty())
					lines.push_back(line_of(" ", status::c_dim(), "View:", flags, status::c_reset()));
			}
			lines.push_back(line_of(" ", status::c_dim(), "Path: ", m_cwd.string(),
				(m_filtering || !m_filter.empty())
					? line_of("  ", status::c_green(), "filter: ", w2u(m_filter), status::c_reset())
					: std::string(), status::c_reset()));
			if (!m_selected.empty())
				lines.push_back(line_of(" ", status::c_green(), std::to_string(m_selected.size()) + " selected", status::c_reset()));
			lines.push_back(" " + std::string(40, '-'));

			int shown = 0;
			for (size_t i = m_scroll; i < m_entries.size() && shown < listH; ++i, ++shown)
			{
				const Entry& e = m_entries[i];
				bool cur = (i == m_cursor);
				std::wstring full = (m_cwd / e.name).wstring();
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
				"1-9/Left/Right drive · Up/Down/Home/End/PgUp/PgDn move · / filter · T type · o sort · H hidden · Space toggle · c clear · Enter/S convert · Esc up · ? help · q quit", status::c_reset()));

			if (m_help)
				lines = help_lines();
			tui_log("browse: draw n=" + std::to_string(lines.size()));
			m_screen.draw(lines);

			KeyEvent k = read_key();
			tui_log("browse: key=" + std::to_string((int)k.key) + " ch=" + std::to_string(k.ch) +
			        " cursor=" + std::to_string(m_cursor) + " entries=" + std::to_string(m_entries.size()));
			if (m_help)
			{
				m_help = false;
				continue;
			}
			// Mouse click moves the cursor to the clicked list row.
			if (k.key == Key::Click)
			{
				int top = 5 + (m_selected.empty() ? 0 : 1);
				int row = k.my - top;
				if (row >= 0 && row < listH && (size_t)row < m_entries.size() - m_scroll)
					m_cursor = m_scroll + (size_t)row;
				continue;
			}
			// '/' enters (or, while filtering, appends to) the filter; '?' toggles help.
			if (k.key == Key::Char && k.ch == L'/' && !m_filtering)
			{
				m_filtering = true;
				continue;
			}
			if (k.key == Key::Char && k.ch == L'?' && !m_filtering)
			{
				m_help = true;
				continue;
			}
			if (m_filtering && k.key == Key::Char)
			{
				m_filter.push_back((wchar_t)k.ch);
				refresh();
				continue;
			}
			if (m_filtering && k.key == Key::Backspace)
			{
				if (!m_filter.empty()) m_filter.pop_back();
				refresh();
				continue;
			}
			// Number keys 1..9 jump to the corresponding drive in the selector bar.
			if (k.key == Key::Char && k.ch >= L'1' && k.ch <= L'9' && !m_filtering)
			{
				int idx = k.ch - L'1';
				if (idx < (int)drives.size())
				{
					m_cwd = fs::path(drives[idx]);
					refresh();
				}
				continue;
			}
			// Left/Right cycle through the drives in the selector bar (wrapping).
			if ((k.key == Key::Left || k.key == Key::Right) && !drives.empty())
			{
				int dir = (k.key == Key::Right) ? 1 : -1;
				// Find the current drive's position (or start from the beginning/end).
				int cur = -1;
				for (size_t i = 0; i < drives.size(); i++)
					if (drives[i] == curDrive) { cur = (int)i; break; }
				int next;
				if (cur < 0)
					next = (dir > 0) ? 0 : (int)drives.size() - 1;
				else
					next = (cur + dir + (int)drives.size()) % (int)drives.size();
				m_cwd = fs::path(drives[next]);
				refresh();
				continue;
			}
			if (k.key == Key::Resize) { continue; }
			if (k.key == Key::Home)  { m_cursor = 0; }
			else if (k.key == Key::End) { if (!m_entries.empty()) m_cursor = m_entries.size() - 1; }
			else if (k.key == Key::PageUp)   { m_cursor = m_cursor >= (size_t)listH ? m_cursor - (size_t)listH : 0; }
			else if (k.key == Key::PageDown) { m_cursor = std::min(m_cursor + (size_t)listH, m_entries.empty() ? 0 : m_entries.size() - 1); }
			else if (k.key == Key::Char && k.ch == L'o') { m_sort = (m_sort + 1) % 3; refresh(); }
			else if (k.key == Key::Char && k.ch == L'T') { m_typeFilter = (m_typeFilter + 1) % 4; refresh(); }
			else if (k.key == Key::Char && k.ch == L'H') { m_showHidden = !m_showHidden; refresh(); }
			else if (k.key == Key::Char && k.ch == L'c') { m_selected.clear(); }
			else if (k.key == Key::Up)   { if (m_cursor > 0) m_cursor--; }
			else if (k.key == Key::Down) { if (m_cursor + 1 < m_entries.size()) m_cursor++; }
			else if (k.key == Key::Char && k.ch == L' ')
			{
				// Space toggles the current entry into/out of the selection.
				if (!m_entries.empty() && !m_entries[m_cursor].isParent)
				{
					std::wstring full = (m_cwd / m_entries[m_cursor].name).wstring();
					auto it = std::find(m_selected.begin(), m_selected.end(), full);
					if (it != m_selected.end())
						m_selected.erase(it);
					else
						m_selected.push_back(full);
				}
			}
			else if (k.key == Key::Escape || k.key == Key::Backspace)
			{
				if (m_filtering || !m_filter.empty())
				{
					m_filtering = false;
					m_filter.clear();
					refresh();
				}
				else if (!m_selected.empty())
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
			else if (k.key == Key::Enter || (k.key == Key::Char && (k.ch == L's' || k.ch == L'S')))
			{
				// Enter (or S) is a direct single-item action on the hovered entry.
				// If nothing has been toggled in with Space, the item under the cursor
				// is used — hovering IS selecting, so Space is never required.
				if (m_entries.empty())
					continue;
				const Entry& e = m_entries[m_cursor];
				if (!m_selected.empty())
				{
					// A selection exists: act on the whole selection.
					m_mode = Mode::Options;
					m_optFocus = 0;
					return false;
				}
				if (e.isParent)
				{
					go_up();
					continue;
				}
				if (e.isDir)
				{
					// Folders cannot be converted directly; the direct action for a
					// folder is to open it.
					m_cwd = m_cwd / e.name;
					refresh();
					continue;
				}
				// A convertible file: direct single-item conversion.
				m_selected.clear();
				m_selected.push_back((m_cwd / e.name).wstring());
				m_mode = Mode::Options;
				m_optFocus = 0;
				return false;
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
				"Up/Down field · Left/Right change · Tab field · ", status::c_green(), "S start",
				status::c_dim(), " · Enter review · Esc back", status::c_reset()));

			if (m_help)
				lines = help_lines();
			tui_log("browse: draw n=" + std::to_string(lines.size()));
			m_screen.draw(lines);
			tui_log("options: drawn, waiting for key");

			KeyEvent k = read_key();
			tui_log("options: key=" + std::to_string((int)k.key) + " ch=" + std::to_string(k.ch));
			if (m_help)
			{
				m_help = false;
				continue;
			}
			if (k.key == Key::Char && k.ch == L'?')
			{
				m_help = true;
				continue;
			}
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
			else if (k.key == Key::Char && (k.ch == L's' || k.ch == L'S'))
			{
				// Dedicated start key: kick off the conversion immediately, skipping
				// the review screen. Enter still goes to review for a second look.
				tui_log("options: S pressed -> pendingConvert, mode=Confirm");
				m_pendingConvert = true;
				m_mode = Mode::Confirm;
				return; // leave the Options loop so the dispatch loop routes to Confirm
			}
			else if (k.key == Key::Enter)
			{
				tui_log("options: Enter pressed -> mode=Confirm");
				m_mode = Mode::Confirm;
				return; // leave the Options loop so the dispatch loop routes to Confirm
			}
			else if (k.key == Key::Escape || (k.key == Key::Char && (k.ch == L'q' || k.ch == L'Q')))
			{
				m_mode = Mode::Browse;
				return; // leave the Options loop so the dispatch loop routes to Browse
			}
		}
	}

	// Run the conversion for the current selection. Reached from the Confirm screen
	// (Enter) or immediately when the Options screen's S key set m_pendingConvert.
	// Leaves the alternate screen so the engine's progress output prints cleanly,
	// then shows Results.
	bool run_conversion(std::function<int(const std::wstring&, int, int, bool, bool)> convert)
	{
		int hw = (int)std::thread::hardware_concurrency();
		if (hw <= 0) hw = 8;

		// Run the conversions on a worker thread while this thread draws a live
		// progress frame inside the alternate screen (the engine's Dashboard
		// mirrors bytes-done/total into status::g_live).
		int nth = (m_threads <= 0) ? hw : m_threads;
		m_results.clear();
		int okCount = 0, inspectCount = 0;
		std::atomic<bool> workerDone{false};
		status::g_live.active = true; // before the worker can construct a Dashboard
		status::g_cancel = false;
		status::g_cancelled = false;
		status::g_live.item = 0;
		status::g_live.items = m_selected.size();
		status::g_live.doneItems = 0;
		{
			std::lock_guard<std::mutex> lk(m_liveMx);
			m_liveDone.clear();
		}
		std::thread worker([&]
		{
			status::g_live.items = m_selected.size();
			size_t idx = 0;
			for (const auto& sel : m_selected)
			{
				status::g_live.item = ++idx;
				status::phase("Converting: " + w2u(sel));
				g_lastOutputPath.clear();
				int rc = convert(sel, m_level, nth, m_verify, m_deleteSource);
				{
					std::lock_guard<std::mutex> lk(m_liveMx);
					m_liveDone.push_back(w2u(sel));
				}
				status::g_live.doneItems = idx;

				ResultItem item;
				item.inputName = w2u(sel);
				item.rc = rc;
				item.hasSize = measure_input_size(sel, item.inputSize);
				if (rc == 0)
				{
					item.outputName = w2u(g_lastOutputPath);
					std::error_code sec;
					uintmax_t osz = fs::file_size(g_lastOutputPath, sec);
					if (!sec)
						item.outputSize = (uint64_t)osz;
					okCount++;
				}
				else if (rc == 4)
					inspectCount++; // inspected but nothing to pack (e.g. metadata-only .pkg)
				m_results.push_back(std::move(item));
			}
			workerDone = true;
		});

		auto t0 = std::chrono::steady_clock::now();
		auto lastLog = t0;
		while (!workerDone.load())
		{
			uint64_t done = status::g_live.done.load();
			uint64_t total = status::g_live.total.load();
			double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
			double rate = el > 0.0 ? (double)done / el : 0.0;
			std::vector<std::string> lines;
			lines.push_back(std::string(status::c_bold()) + "kyl4conv  —  converting" + status::c_reset());
			lines.push_back(" " + std::string(40, '-'));
			{
				std::lock_guard<std::mutex> lk(m_liveMx);
				lines.push_back(line_of(" ", status::c_dim(),
					"item ", std::to_string(status::g_live.item.load()), " / ",
					std::to_string(status::g_live.items.load()),
					" · done ", std::to_string(status::g_live.doneItems.load()), status::c_reset()));
				size_t show = m_liveDone.size();
				for (size_t i = show; i > 0 && i > show - 2; i--)
					lines.push_back(line_of("   ", status::c_green(), "done", status::c_reset(),
						  "  ", m_liveDone[i - 1]));
			}
			if (!status::g_live.label.empty())
				lines.push_back(line_of(" ", status::c_cyan(), status::g_live.label, status::c_reset()));
			lines.push_back(line_of(" ", bar_str(total > 0 ? (double)done / (double)total : 0.0, 32),
				  "  ", status::fmt_bytes((double)done), " / ", status::fmt_bytes((double)total)));
			lines.push_back(line_of(" ", status::c_dim(),
				  status::fmt_rate(rate), " · eta ", status::fmt_duration(rate > 0 ? (double)(total - done) / rate : -1),
				  status::c_reset()));
			KeyEvent k = try_key();
			if (k.key == Key::Escape || (k.key == Key::Char && (k.ch == L'q' || k.ch == L'Q')))
				status::g_cancel = true;
			tui_log("browse: draw n=" + std::to_string(lines.size()));
			m_screen.draw(lines);
			if (std::chrono::steady_clock::now() - lastLog > std::chrono::seconds(2))
			{
				lastLog = std::chrono::steady_clock::now();
				tui_log("live pid=" + std::to_string(plat_pid()) + " done=" + std::to_string(done) + " total=" + std::to_string(total) +
				        " label=" + status::g_live.label);
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
		worker.join();
		status::g_live.active = false;

		m_lastRc = (okCount + inspectCount == (int)m_selected.size()) ? 0 : 1;
		if (status::g_cancelled.load())
			m_lastMsg = "cancelled after " + std::to_string(okCount) + " of " +
			            std::to_string(m_selected.size()) + " converted.";
		if (inspectCount > 0 && okCount == 0)
			m_lastMsg = std::to_string(inspectCount) + " of " + std::to_string(m_selected.size()) +
			            " inspected — nothing to pack (metadata-only packages carry no game content).";
		else if (inspectCount > 0)
			m_lastMsg = std::to_string(okCount) + " converted, " + std::to_string(inspectCount) +
			            " inspected with nothing to pack (of " + std::to_string(m_selected.size()) + ").";
		else
			m_lastMsg = std::to_string(okCount) + " of " + std::to_string(m_selected.size()) + " converted successfully.";
		m_pendingConvert = false;
		m_screen.enter();
		m_mode = Mode::Results;
		return false;
	}

	bool confirm(std::function<int(const std::wstring&, int, int, bool, bool)> convert)
	{
		for (;;)
		{
			// Arrived via the dedicated S key on Options: start immediately, no review.
			if (m_pendingConvert)
			{
				tui_log("confirm: pendingConvert set -> running conversion");
				return run_conversion(convert);
			}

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
			{
				// Pre-run estimate: raw size, prudent compressed estimate (0.75x + 64 MiB
				// structure overhead), and free space on the output volume.
				uint64_t raw = 0;
				bool haveRaw = false;
				for (const auto& sel : m_selected)
				{
					uint64_t sz = 0;
					if (measure_input_size(sel, sz)) { raw += sz; haveRaw = true; }
				}
				if (haveRaw)
				{
					uint64_t est = (uint64_t)((double)raw * 0.75) + (64ull << 20);
					lines.push_back(line_of(" Raw      : ", status::c_dim(), fmt_size(raw),
						  "  est. archive ", status::c_dim(), fmt_size(est), status::c_reset()));
					std::wstring root = m_selected.empty() ? std::wstring() : (m_selected[0].c_str(), std::wstring());
					if (!m_selected.empty())
					{
						fs::path pp(m_selected[0]);
						root = pp.root_path().wstring();
					}
					if (!root.empty() && root.size() >= 2)
					{
						uint64_t freeBytes = 0;
						std::wstring vol = root;
						if (vol.size() > 2 && vol.back() != L'\\') vol += L'\\';
						if (!plat::free_space(vol, freeBytes))
							freeBytes = 0;
						lines.push_back(line_of(" Free     : ", status::c_dim(),
								  fmt_size(freeBytes),
								  est > freeBytes
									? line_of("  ", status::c_red(), "NOT ENOUGH", status::c_reset())
									: std::string(), status::c_reset()));
					}
				}
			}
			lines.push_back(" hc_level : " + std::to_string(m_level));
			lines.push_back(" threads  : " + (m_threads <= 0 ? "auto (" + std::to_string(hw) + ")" : std::to_string(m_threads)));
			lines.push_back(" verify   : " + std::string(m_verify ? "on" : "off"));
			if (m_deleteSource)
				lines.push_back(line_of(" ", status::c_red(), "delete-source: ON", status::c_reset(),
				                      status::c_dim(), "  (sources removed after success)", status::c_reset()));
			lines.push_back(" " + std::string(40, '-'));
			lines.push_back(line_of(" ", status::c_dim(), "Enter convert · Esc back · q quit", status::c_reset()));
			tui_log("browse: draw n=" + std::to_string(lines.size()));
			m_screen.draw(lines);
			tui_log("confirm: drawn (review), waiting for key");

			KeyEvent k = read_key();
			tui_log("confirm: key=" + std::to_string((int)k.key) + " ch=" + std::to_string(k.ch));
			if (k.key == Key::Enter)
				return run_conversion(convert);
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
		// Per-item results: status + input name, then a summary line with the original size,
		// the resolved archive, its size, and the compression ratio (archive / original).
		for (const auto& item : m_results)
		{
			std::string mark;
			if (item.rc == 0)
				mark = line_of(status::c_green(), "OK", status::c_reset());
			else if (item.rc == 4)
				mark = line_of(status::c_yellow(), "INSPECTED", status::c_reset());
			else
				mark = line_of(status::c_red(), "FAIL", status::c_reset());
			lines.push_back(line_of("   ", mark, "  ", item.inputName));

			if (item.rc == 0)
			{
				std::string summary = line_of("       ", status::c_dim());
				if (item.hasSize)
					summary += fmt_size(item.inputSize);
				else
					summary += "?";
				summary += status::c_reset() + line_of("  ->  ", status::c_dim()) + item.outputName;
				if (item.outputSize > 0)
				{
					summary += line_of("  ", status::c_dim()) + fmt_size(item.outputSize);
					if (item.hasSize && item.inputSize > 0)
					{
						double pct = 100.0 * (double)item.outputSize / (double)item.inputSize;
						summary += line_of("  (", status::c_dim()) + fmt_pct(pct) + line_of(")", status::c_dim());
					}
				}
				lines.push_back(summary);
			}
		}
		lines.push_back(" " + std::string(40, '-'));
		lines.push_back(line_of(" ", status::c_dim(), "Enter back to browser · q quit", status::c_reset()));
			tui_log("browse: draw n=" + std::to_string(lines.size()));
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
#ifdef _WIN32
#else
	fprintf(stderr, "--- console state (POSIX) ---\n");
	fprintf(stderr, "g_isTty          : %d\n", (int)status::g_isTty);
	fprintf(stderr, "g_useAnsi        : %d\n", (int)status::g_useAnsi);
#endif
}

// Entry point. Returns 0 on normal quit, 100 if there is no TTY (caller should
// fall back to the CLI), 3 on an internal error (message already printed).
// `convert` performs the actual conversion for one input;
// the bool is the delete-source flag (the callback removes the source on success).
#ifdef _WIN32
#else
struct RawConsole
{
	termios saved_{};
	bool ok_ = false;
	RawConsole()
	{
		if (::tcgetattr(0, &saved_) == 0)
		{
			termios ti = saved_;
			ti.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
			ti.c_cc[VMIN] = 1;
			ti.c_cc[VTIME] = 0;
			ok_ = (::tcsetattr(0, TCSANOW, &ti) == 0);
			std::fputs("\x1b[?25l", stdout);
			std::fflush(stdout);
		}
	}
	~RawConsole()
	{
		if (ok_)
		{
			::tcsetattr(0, TCSANOW, &saved_);
			std::fputs("\x1b[?25h", stdout);
			std::fflush(stdout);
		}
	}
};
#endif

inline int run(std::function<int(const std::wstring&, int, int, bool, bool)> convert)
{
#ifdef _WIN32
	{
		HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
		DWORD cm = 0;
		BOOL ok = GetConsoleMode(h, &cm);
		tui_log("run: isTty=" + std::to_string((int)status::g_isTty) +
		        " useAnsi=" + std::to_string((int)status::g_useAnsi) +
		        " outh=" + std::to_string((uintptr_t)h) +
		        " gcm=" + std::to_string((int)ok) + " mode=0x" + std::to_string(cm) +
		        " err=" + std::to_string(GetLastError()));
	}
#else
	tui_log("run: isTty=" + std::to_string((int)status::g_isTty) +
	        " useAnsi=" + std::to_string((int)status::g_useAnsi));
#endif
	if (!status::g_isTty || !status::g_useAnsi)
		return 100;
#ifdef _WIN32
#else
	RawConsole raw;
	(void)raw;
#endif
	// Catch SEH exceptions (access violations, etc.) that C++ catch(...) does not
	// catch on MinGW: log them, leave the alt screen, and report.
	#ifdef _WIN32
	SetUnhandledExceptionFilter(tui_unhandled_filter);
#else
	(void)0;
#endif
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