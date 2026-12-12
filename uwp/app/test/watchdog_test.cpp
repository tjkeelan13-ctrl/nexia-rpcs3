#include "uwp_watchdog.h"
#include <cassert>
#include <iostream>

int main()
{
	using namespace uwp_diagnostics;
	observation o;
	detector d;
	// Five minutes with no frames but real compilation/link progress.
	for (unsigned i = 0; i < 300; ++i)
	{
		if (i % 60 == 0) ++o.built;
		if (i % 65 == 0) ++o.loaded;
		++o.present;
		assert(d.tick(i, o, false, false) == event::none);
	}
	++o.frame;
	o.busy = 1;
	o.gated = 2;
	o.work = {17, 22, 3, 4, 4416, 5120};
	assert(d.tick(300, o, false, false) == event::none);
	for (unsigned i = 301; i < 390; ++i)
	{
		++o.present;
		assert(d.tick(i, o, false, false) == event::none);
	}
	assert(d.tick(390, o, false, false) == event::stall);
	assert(d.tick(450, o, false, false) == event::none);
	assert(d.current[2] == 150 && d.current[11] == 2 && d.current[12] == 1);
	const std::string id(32, 'b');
	const auto body = encode(event::stall, id, "0.1.35.23", 0, 0, d);
	assert(valid(body) && d.history.size() == 12);
	assert(!valid(body + "\n"));
	assert(!valid(body + ";1,2"));
	assert(!valid(body.substr(0, 18)));
	assert(!valid(encode(event::test, id, "0.1.35.23|user", 0, 0, d)));
	assert(!valid(encode(event::stall, "https://example.com/path?secret=1", "0.1.35.23", 0, 0, d)));
	assert(!valid(encode(event::stall, id, "0.1.35.24", 4096, 0, d)));
	assert(valid(encode(event::interrupted, id, "0.1.35.24", 4095, UINT32_MAX, d)));
	assert(valid(encode(event::previous, id, "0.0.0.0", 64, 0, detector{})));
	std::cout << body << '\n';
	++o.frame;
	++o.present;
	assert(d.tick(451, o, false, false) == event::recovery);
	assert(d.tick(452, o, false, false) == event::none);
	assert(d.tick(800, o, true, false) == event::none);
	assert(d.tick(1200, o, true, false) == event::none);
	assert(d.tick(1201, o, false, false) == event::none);
	assert(d.tick(1202, o, true, true) == event::failure);
	assert(d.tick(1203, o, false, true) == event::none);
	detector display;
	assert(display.tick(0, o, false, false) == event::none);
	++o.frame;
	assert(display.tick(90, o, false, false) == event::stall);
	assert((classify("VK_ERROR_OUT_OF_DEVICE_MEMORY") & memory_error) != 0);
	assert((classify("GPU device was lost") & device_lost) != 0);
	assert((classify("LLVM: Failed to load module E:/private") & link_error) != 0);
	assert((classify("UWP stall: no new frame") & frame_gap) != 0);
	assert(classify("unrelated game message https://private") == 0);
}
