// Test the ANSI-aware visible-width clipping from tui_app::Screen.
// Replicates the two static helpers and checks them against tricky inputs.
#include <cstdio>
#include <string>
#include <vector>

// --- copy of the helpers under test ---
static size_t visible_width(const std::string& s)
{
	size_t cols = 0;
	size_t i = 0;
	while (i < s.size())
	{
		unsigned char c = static_cast<unsigned char>(s[i]);
		if (c == 0x1b && i + 1 < s.size() && s[i + 1] == '[')
		{
			i += 2;
			while (i < s.size() && (s[i] < 0x40))
				++i;
			if (i < s.size())
				++i;
			continue;
		}
		if ((c & 0x80) == 0) { ++cols; ++i; }
		else if ((c & 0xE0) == 0xC0) { ++cols; ++i; while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) ++i; }
		else if ((c & 0xF0) == 0xE0) { ++cols; ++i; while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) ++i; }
		else if ((c & 0xF8) == 0xF0) { ++cols; ++i; while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) ++i; }
		else { ++i; }
	}
	return cols;
}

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
			break;
		if ((c & 0x80) == 0) { out.push_back(s[i]); ++cols; ++i; }
		else
		{
			size_t seqLen = 1;
			if ((c & 0xE0) == 0xC0) seqLen = 2;
			else if ((c & 0xF0) == 0xE0) seqLen = 3;
			else if ((c & 0xF8) == 0xF0) seqLen = 4;
			if (i + seqLen > s.size()) break;
			out.append(s, i, seqLen);
			++cols;
			i += seqLen;
		}
	}
	return out;
}

static int g_pass = 0, g_fail = 0;
static void check(bool cond, const std::string& name)
{
	if (cond) { ++g_pass; printf("  [PASS] %s\n", name.c_str()); }
	else { ++g_fail; printf("  [FAIL] %s\n", name.c_str()); }
}

int main()
{
	printf("== visible_width ==\n");
	check(visible_width("hello") == 5, "plain ASCII");
	check(visible_width("\x1b[1mhello\x1b[0m") == 5, "ANSI bold wrapper");
	check(visible_width("\x1b[32m[x]\x1b[0m rest") == 8, "ANSI + plain");
	// em-dash U+2014 = E2 80 94 (3 bytes, 1 column). Build via explicit bytes
	// so the hex escape does not swallow the following character.
	{
		std::string s = "a";
		s.push_back((char)0xE2); s.push_back((char)0x80); s.push_back((char)0x94);
		s.push_back('b');
		check(visible_width(s) == 3, "em-dash is 1 column");
	}
	// middle dot U+00B7 = C2 B7 (2 bytes, 1 column)
	{
		std::string s = "a";
		s.push_back((char)0xC2); s.push_back((char)0xB7);
		s.push_back('b');
		check(visible_width(s) == 3, "middle-dot is 1 column");
	}
	{
		std::string s = "\x1b[2mdim\x1b[0m ";
		s.push_back((char)0xC2); s.push_back((char)0xB7);
		s += " sep"; // dim(3) + space(1) + dot(1) + space(1) + sep(3) = 9
		check(visible_width(s) == 9, "ANSI + multibyte mix");
	}

	printf("== clip_visible ==\n");
	// No clipping needed: unchanged.
	check(clip_visible("hello", 10) == "hello", "short string unchanged");
	// Plain truncation.
	check(clip_visible("hello world", 5) == "hello", "plain truncate to 5");
	// ANSI preserved, content clipped at visible width.
	std::string r = clip_visible("\x1b[1mhello world\x1b[0m", 5);
	check(visible_width(r) == 5, "ANSI-wrapped clip has 5 visible cols");
	check(r.find("\x1b[1m") != std::string::npos, "clip keeps opening ANSI");
	// Never lands mid-escape: result must not contain a dangling ESC.
	check(r.find("\x1b") == r.rfind("\x1b") && (r.size() < 2 || r[r.size()-1] != '\x1b'), "no dangling ESC at end");
	// Multibyte not split. Build the input via explicit bytes.
	{
		std::string input = "a";
		input.push_back((char)0xE2); input.push_back((char)0x80); input.push_back((char)0x94);
		input += "bcd";
		std::string m = clip_visible(input, 2); // 'a' + em-dash = 2 cols
		check(visible_width(m) == 2, "multibyte clip: 2 visible cols");
		std::string want = "a";
		want.push_back((char)0xE2); want.push_back((char)0x80); want.push_back((char)0x94);
		check(m == want, "multibyte kept whole");
	}
	// Long ANSI-heavy line truncated to width.
	std::string longLine = "\x1b[2m" + std::string(100, 'x') + "\x1b[0m";
	std::string c = clip_visible(longLine, 20);
	check(visible_width(c) == 20, "long ANSI line clipped to 20 cols");

	printf("\n==== %d passed, %d failed ====\n", g_pass, g_fail);
	return g_fail == 0 ? 0 : 1;
}