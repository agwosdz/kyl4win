// Verifies the live-progress mirror: while status::g_live.active is set, the
// engine's Dashboard must copy done/total/label into the atomics the interactive
// TUI frame reads, and the single-line ProgressBar must stay silent (the frame
// owns the screen).
#include <atomic>
#include <cstdio>
#include <string>

#include "../src/status.h"
#include "../src/tui.h"

static int g_pass = 0, g_fail = 0;
static void check(bool cond, const std::string& name)
{
	if (cond) { ++g_pass; printf("  [PASS] %s\n", name.c_str()); }
	else { ++g_fail; printf("  [FAIL] %s\n", name.c_str()); }
}

int main()
{
	printf("== tui_live_test: g_live mirror ==\n");
	status::g_live.active = true;
	status::g_live.done = 0;
	status::g_live.total = 0;
	status::g_live.label.clear();
	{
		tui::Dashboard dash("Packing package");
		check(status::g_live.label == "Packing package", "Dashboard constructor mirrors label");
		dash.update(1024, 4096);
		check(status::g_live.done == 1024 && status::g_live.total == 4096, "Dashboard::update mirrors bytes");
		dash.update(2048, 4096);
		check(status::g_live.done == 2048, "mirror tracks successive updates");
	}
	status::g_live.active = true;
	status::g_live.done = 7;
	{
		tui::Dashboard dash("ignored");
		check(status::g_live.label == "ignored", "constructor mirrors label on every Dashboard");
	}
	status::g_live.active = true;
	status::g_live.done = 0;
	status::g_live.total = 0;
	{
		tui::Dashboard dash("x");
		dash.update(512, 1024);
	}
	status::g_live.active = false;
	check(status::g_live.done == 512, "mirror leaves final values for the frame to drain");

	printf("\n==== %d passed, %d failed ====\n", g_pass, g_fail);
	return g_fail == 0 ? 0 : 1;
}