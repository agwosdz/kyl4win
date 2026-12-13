// Demo/test for the TUI dashboard (src/tui.h).
//
// Simulates a conversion: sets phases, updates progress in a loop, feeds stats
// and status lines, then finishes with a summary. Run interactively in a real
// console to see the full-screen dashboard; when stdout is piped/redirected the
// dashboard detects "not a TTY" and becomes a no-op (which is correct behavior).
//
// Build:
//   g++ -std=c++20 -O2 -I src tests/tui_demo.cpp -lkernel32 -o /tmp/tui_demo.exe

#ifdef _WIN32
#include <windows.h>
#endif

#include <chrono>
#include <cstdio>
#include <thread>

#include "status.h"
#include "tui.h"

int main()
{
	#ifdef _WIN32
	SetConsoleOutputCP(CP_UTF8);
#endif // needed for box/block characters to render
	status::init();              // required first: detects TTY + enables VT

	{
		tui::Dashboard dash("kyl4conv - packing directory");
		std::printf("dashboard active: %s\n", dash.active() ? "yes (full-screen TUI)" : "no (plain/no-op mode)");

		const double total = 2.5e9; // simulate 2.5 GB
		const int steps = 40;

		dash.setPhase("Verifying input integrity (SHA-256)...");
		for (int i = 0; i < 5; i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(40));
			dash.update(total * (i + 1) / 50.0, total);
		}

		dash.setPhase("Compressing");
		for (int i = 0; i < steps; i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			double done = total * 0.1 + (total * 0.8) * (i + 1) / steps;
			dash.update(done, total);
			if (i == steps / 2)
				dash.setStats("3721 raw blocks  |  output: 1.24 GB");
			if (i == steps / 3)
				dash.setStatus("2 files skipped", false);
		}

		dash.setPhase("Writing name table, file tree and footer...");
		dash.update(total, total);
		dash.setStatus("Writing footer", false);

		dash.finish("Archive created: 2.5 GB -> 1.3 GB (52%), 12s");
	}

	// Exercise the cancel path and a destructor-driven cleanup as well.
	{
		tui::Dashboard dash2("canceled operation");
		dash2.setPhase("Working...");
		dash2.update(1e6, 1e9);
		dash2.cancel();
	}
	{
		tui::Dashboard dash3("abandoned (destructor cleanup)");
		dash3.setPhase("Working...");
		dash3.update(1e6, 1e9);
		// no finish()/cancel(): destructor must restore the screen cleanly
	}

	std::printf("done\n");
	return 0;
}