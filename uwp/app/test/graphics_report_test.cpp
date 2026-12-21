#include "uwp_graphics_report.h"
#include <array>
#include <cassert>
#include <cstdint>

namespace
{
	struct mapping
	{
		std::array<unsigned, 4096> io{}, ea{};
		unsigned get_addr(unsigned p) const { return ea[p >> 20] | (p & 0xfffffu); }
	};
}

int main()
{
	using namespace uwp_rsx;
	input_trace t;
	scanout_stats out;
	using report = std::array<std::uint32_t, 320>;
	auto sample = [&] { report r{}; report_graphics(r, t, out); return r; };
	assert(sample() == report{});
	t.begin("BCUS98148", 17);
	constexpr unsigned a = 0x30500000, size = 512 * 72, b = a + size;
	const auto bind = [&](unsigned addr) { t.bind(addr, 128, 72, 512, 4, 8, false); };
	const auto protect = [&](unsigned addr) { assert(t.writeback(addr, 128, 72, 512, 4, 8)); };
	// A mode label alone did not tell .73 apart from .74.
	for (int i = 0; i != 120; ++i) { bind(a); bind(b); }
	auto r = sample();
	assert(r[288] == 17 && r[306] == 2 && !r[290] && !r[295]);
	for (int i = 0; i != 120; ++i) { protect(a); protect(b); }
	assert(sample()[306] == 4);
	for (int i = 0; i != 90; ++i)
	{
		for (unsigned base : {a, b})
		{
			t.read_fault(base, true, false);
			t.download(base, size, 512, false);
			if (i) t.complete(base, size, 512);
		}
		if (!i) assert(!sample()[306]);
	}
	r = sample();
	assert(!r[306] && r[299] == 2);
	for (int index : {289, 294})
		assert(r[index] == 120 && r[index+1] == 120 && r[index+2] == 90 &&
			r[index+3] == 90 && r[index+4] == 89);
	auto later = r;
	later[291] += 100;
	check_input_progress(later, r);
	assert(later[306] == 8);
	later[306] = 0;
	++later[293];
	check_input_progress(later, r);
	assert(!later[306]);
	later = r;
	later[289] += 100;
	check_input_progress(later, r);
	assert(later[306] == 2);
	later = r;
	later[290] += 100;
	check_input_progress(later, r);
	assert(later[306] == 4);
	t.targets[32].flushed = 0;
	assert(sample()[306] == 8);
	t.begin("BCUS98148", 1);
	for (int i = 0; i != 120; ++i) t.bind(a, 128, 72, 512, 4, 5, false);
	assert(sample()[304] == 120 && sample()[306] == 1);
	mapping m;
	m.io.fill(~0u);
	m.ea.fill(~0u);
	const unsigned high = 0x500fe000;
	const auto accept = [&](unsigned address) { return input_trace::relocated(m,address,128,72,512,4,8); };
	assert(!accept(high) && !accept(0xc0000000) && !accept(0xffffffff) && !accept(a));
	m.io[0x500] = 0x1000000;
	m.ea[0x10] = 0x50000000;
	assert(accept(0x50000000) && !accept(high));
	m.io[0x501] = 0x1100000;
	m.ea[0x11] = 0x50100000;
	assert(accept(high) && !input_trace::relocated(m,high,128,72,512,4,5));
	assert(t.writeback(high,128,72,512,4,8,accept(high)));
	assert(!t.writeback(0xc0000000,128,72,512,4,8,true));
	assert(sample()[300] == 1);
	m.ea[0x11] = 0x50200000;
	assert(!accept(high));
	// An enabled global color writeback setting must not hide a bypass
	// of the selected buffer path or a later loss of protection.
	t.begin("BCUS98148", 25);
	for (unsigned i = 0; i < 60; ++i) { bind(a); bind(b); }
	assert(sample()[306] == 2);
	for (unsigned i = 0; i < 60; ++i) { protect(a); protect(b); }
	r = sample();
	later = r;
	later[294] += 60;
	check_input_progress(later, r);
	assert(later[306] & 2);
	t.begin("BCUS98372", 2);
	out.begin("BCUS98372");
	assert(out.record(1280,720,5120));
	++out.render;
	uwp_spu_images::current = uwp_spu_images::result::fast;
	uwp_spu_images::variant = 10;
	r = sample();
	assert(r[288] == 2 && !r[303] && !r[306] && r[307] == 1 && r[313] == 1280 &&
		r[314] == 720 && r[315] == 5120 && r[316] == 2561);
	out.tiles.encode(720, true, false);
	out.tiles.decode(720, false);
	assert(!out.tiles.flags && !out.tiles.counts());

	// Explicitly disabled tiling and an enabled setting with no matching
	// transfers are distinguishable from a missing trace.
	out.begin("BCUS98362");
	t.begin("BCUS98362", 0);
	r = sample();
	assert(!r[288] && r[306] == 32 && !r[315]);
	t.begin("BCUS98362", 4);
	out.tiles.decode(720, true);
	r = sample();
	assert(r[288] == 4 && r[306] == 48 && !r[315]);
	out.tiles.encode(64, false, false);
	out.tiles.encode(720, true, true);
	out.tiles.decode(720, false);
	r = sample();
	assert(r[306] == 63 && r[315] == 0x10002);
	assert(!r[305] && !r[307] && !r[314] && r[316] == 2561);
	out.tiles.encodes = 65536;
	assert(sample()[315] == 0x1ffff);
	out.tiles.decodes = UINT32_MAX;
	assert(sample()[315] == UINT32_MAX);
	t.begin("BCUS98148", 1);
	assert(!sample()[306] && !sample()[315]);
	t.begin("BCUS98372", 2);
	assert(!sample()[306] && !sample()[315]);
	out.begin("");
	t.begin("");
	assert(!sample()[306] && !sample()[315]);
}
