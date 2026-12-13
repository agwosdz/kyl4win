// Console abstraction: the only place the TUI touches the OS console. Both
// implementations live here so app code (tui.h/tui_app.h) is platform-agnostic —
// no #ifdef _WIN32 outside this header and platform.h.
//
//   Win32 : ReadConsoleInputW / WriteConsoleOutputCharacter+Attribute / VT alt screen
//   POSIX : termios raw mode / VT input sequences / ANSI frame writes / TIOCGWINSZ
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "platform.h"

namespace console
{

enum class Key { None, Up, Down, Left, Right, Enter, Backspace, Escape, Tab, Char, Click, Home, End, PageUp, PageDown, Resize };

struct KeyEvent { Key key = Key::None; uint32_t ch = 0; int mx = 0; int my = 0; };

// Screen geometry in cells.
int width();
int height();

// Alt-screen enter/exit + cursor visibility.
void enter();
void exit();

// Render `lines` (already containing ANSI SGR escapes) as one flicker-free frame.
void draw(const std::vector<std::string>& lines);

// Blocking key read; try_* returns Key::None when nothing is pending.
KeyEvent read_key();
KeyEvent try_key();

// RAII: raw mode + hidden cursor for the duration of a TUI session.
struct Raw
{
	Raw();
	~Raw();
	Raw(const Raw&) = delete;
	Raw& operator=(const Raw&) = delete;
};

} // namespace console
// ---- implementations ----------------------------------------------------------
#ifdef _WIN32
#include <windows.h>


static void apply_sgr(const std::string& params, char fin, WORD& cur, WORD defAttr)
{
	if (fin != 'm') return;
	std::vector<std::string> ps;
	size_t start = 0;
	for (size_t i = 0; i <= params.size(); ++i)
		if (i == params.size() || params[i] == ';') { ps.push_back(params.substr(start, i - start)); start = i + 1; }
	for (const std::string& p : ps)
	{
		int v = p.empty() ? 0 : atoi(p.c_str());
		if (v == 0) cur = defAttr;
		else if (v == 1) cur |= FOREGROUND_INTENSITY;
		else if (v == 2) cur |= 0; // dim not modelled
		else if (v >= 30 && v <= 37) cur = (WORD)((cur & 0xFFF0) | (v - 30 + 1));
		else if (v >= 90 && v <= 97) cur = (WORD)((cur & 0xFFF0) | (v - 90 + 8));
		else if (v >= 40 && v <= 47) cur = (WORD)((cur & 0x00FF) | ((v - 40 + 1) << 4));
		else if (v >= 100 && v <= 107) cur = (WORD)((cur & 0x00FF) | ((v - 100 + 8) << 4)) | FOREGROUND_INTENSITY;
	}
}

static uint32_t decode_utf8(const char* p, size_t len)
{
	if (len == 0) return 0;
	unsigned char b0 = (unsigned char)p[0];
	if (len == 1) return b0;
	if ((b0 & 0xE0) == 0xC0 && len >= 2) return ((uint32_t)(b0 & 0x1F) << 6) | ((unsigned char)p[1] & 0x3F);
	if ((b0 & 0xF0) == 0xE0 && len >= 3) return ((uint32_t)(b0 & 0x0F) << 12) | ((uint32_t)((unsigned char)p[1] & 0x3F) << 6) | ((unsigned char)p[2] & 0x3F);
	if ((b0 & 0xF8) == 0xF0 && len >= 4) return ((uint32_t)(b0 & 0x07) << 18) | ((uint32_t)((unsigned char)p[1] & 0x3F) << 12) | ((uint32_t)((unsigned char)p[2] & 0x3F) << 6) | ((unsigned char)p[3] & 0x3F);
	return b0;
}

inline int console::width()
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

inline int console::height()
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

inline void console::enter()
{
	fputs("\x1b[?1049h", stdout);
	fputs("\x1b[?25l", stdout);
	fflush(stdout);
}

inline void console::exit()
{
	fputs("\x1b[0m", stdout);
	fputs("\x1b[?25h", stdout);
	fputs("\x1b[?1049l", stdout);
	fflush(stdout);
}

// Win32 draw: write chars+attrs straight into the screen buffer (the buffer IS
// the window, so no VT repaint race), then nudge a repaint.
inline void console::draw(const std::vector<std::string>& lines)
{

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
		std::fflush(stdout);
	
}

inline console::KeyEvent console::read_key()
{

	HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
	for (;;)
	{
		INPUT_RECORD ir;
		DWORD n = 0;
		if (!::ReadConsoleInputW(hin, &ir, 1, &n))
		{
			// stdin is not a console (piped/redirected): do not spin — yield and
			// report None so callers can decide (the app exits on repeated None).
			::Sleep(50);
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

}

inline console::KeyEvent console::try_key()
{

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

}

inline console::Raw::Raw()
{
	HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
	DWORD mode = 0;
	if (GetConsoleMode(hin, &mode))
	{
		DWORD cleared = (mode & ~(ENABLE_QUICK_EDIT_MODE | ENABLE_INSERT_MODE)) | ENABLE_MOUSE_INPUT;
		if (cleared != mode)
			SetConsoleMode(hin, cleared);
	}
	enter();
}

inline console::Raw::~Raw() { exit(); }

#else // POSIX
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <cstdio>

inline int console::width()
{
	struct winsize ws{};
	if (::ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 20)
		return ws.ws_col;
	return 80;
}

inline int console::height()
{
	struct winsize ws{};
	if (::ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row >= 8)
		return ws.ws_row;
	return 24;
}

inline void console::enter()
{
	fputs("\x1b[?1049h", stdout);
	fputs("\x1b[?25l", stdout);
	fflush(stdout);
}

inline void console::exit()
{
	fputs("\x1b[0m", stdout);
	fputs("\x1b[?25h", stdout);
	fputs("\x1b[?1049l", stdout);
	fflush(stdout);
}

inline void console::draw(const std::vector<std::string>& lines)
{
	int w = width(), hgt = height();
	std::string out;
	out.reserve(8192);
	out += "\x1b[H";
	for (int row = 0; row < hgt && row < (int)lines.size(); ++row)
	{
		out += "\x1b[" + std::to_string(row + 1) + ";1H";
		const std::string& ln = lines[row];
		size_t cols = 0, i = 0;
		while (i < ln.size() && cols < (size_t)w)
		{
			unsigned char c = (unsigned char)ln[i];
			size_t seqLen = 1;
			if ((c & 0xE0) == 0xC0) seqLen = 2;
			else if ((c & 0xF0) == 0xE0) seqLen = 3;
			else if ((c & 0xF8) == 0xF0) seqLen = 4;
			if (i + seqLen > ln.size()) break;
			out.append(ln, i, seqLen);
			i += seqLen;
			if (c != 0x1b) ++cols;
		}
		out += "\x1b[0m\x1b[K";
	}
	fwrite(out.data(), 1, out.size(), stdout);
	fflush(stdout);
}

// Shared VT-sequence parser for read_key/try_key.
static bool console_read_seq(console::KeyEvent& out)
{
	unsigned char c2 = 0;
	if (::read(0, &c2, 1) <= 0) { out = {console::Key::Escape, 0}; return true; }
	if (c2 != '[') { out = {console::Key::Escape, 0}; return true; }
	std::string params;
	char fin = 0;
	for (;;)
	{
		unsigned char pc = 0;
		if (::read(0, &pc, 1) <= 0) break;
		if (pc >= 0x40 && pc <= 0x7e) { fin = (char)pc; break; }
		params.push_back((char)pc);
	}
	if (params.size() >= 2 && params[0] == '<')
	{
		int btn = 0, mx = 0, my = 0;
		sscanf(params.c_str() + 1, "%d;%d;%d", &btn, &mx, &my);
		out = {console::Key::Click, 0, mx, my};
		return true;
	}
	if (fin == 'A') { out = {console::Key::Up, 0}; return true; }
	if (fin == 'B') { out = {console::Key::Down, 0}; return true; }
	if (fin == 'C') { out = {console::Key::Right, 0}; return true; }
	if (fin == 'D') { out = {console::Key::Left, 0}; return true; }
	if (fin == 'H') { out = {console::Key::Home, 0}; return true; }
	if (fin == 'F') { out = {console::Key::End, 0}; return true; }
	if (params == "5~") { out = {console::Key::PageUp, 0}; return true; }
	if (params == "6~") { out = {console::Key::PageDown, 0}; return true; }
	out = {console::Key::None, 0};
	return true;
}

inline console::KeyEvent console::read_key()
{
	unsigned char c = 0;
	if (::read(0, &c, 1) <= 0)
	{
		usleep(50000);
		return {Key::None, 0};
	}
	if (c == '\r' || c == '\n') return {Key::Enter, 0};
	if (c == 0x7f || c == 0x08) return {Key::Backspace, 0};
	if (c == 0x1b) { KeyEvent k; console_read_seq(k); return k; }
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
	uint32_t cp = 0;
	unsigned char b0 = (unsigned char)seq[0];
	if (seq.size() == 1) cp = b0;
	else if ((b0 & 0xE0) == 0xC0) cp = ((uint32_t)(b0 & 0x1F) << 6) | ((unsigned char)seq[1] & 0x3F);
	else if ((b0 & 0xF0) == 0xE0) cp = ((uint32_t)(b0 & 0x0F) << 12) | ((uint32_t)((unsigned char)seq[1] & 0x3F) << 6) | ((unsigned char)seq[2] & 0x3F);
	else if ((b0 & 0xF8) == 0xF0) cp = ((uint32_t)(b0 & 0x07) << 18) | ((uint32_t)((unsigned char)seq[1] & 0x3F) << 12) | ((uint32_t)((unsigned char)seq[2] & 0x3F) << 6) | ((unsigned char)seq[3] & 0x3F);
	else cp = b0;
	return {Key::Char, cp};
}

inline console::KeyEvent console::try_key()
{
	unsigned char c = 0;
	if (::read(0, &c, 1) <= 0)
		return {Key::None, 0};
	if (c == '\r' || c == '\n') return {Key::Enter, 0};
	if (c == 'q' || c == 'Q') return {Key::Escape, 0};
	if (c == 0x1b) { KeyEvent k; console_read_seq(k); return k; }
	return {Key::None, 0};
}

inline console::Raw::Raw()
{
	struct termios ti;
	if (::tcgetattr(0, &ti) == 0)
	{
		ti.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
		ti.c_cc[VMIN] = 1;
		ti.c_cc[VTIME] = 0;
		::tcsetattr(0, TCSANOW, &ti);
	}
	enter();
}

inline console::Raw::~Raw()
{
	struct termios ti;
	if (::tcgetattr(0, &ti) == 0)
	{
		ti.c_lflag |= (tcflag_t)(ICANON | ECHO);
		::tcsetattr(0, TCSANOW, &ti);
	}
	exit();
}
#endif
