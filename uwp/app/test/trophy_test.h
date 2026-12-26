#pragma once

#include "uwp_trophy.h"
#include <cassert>

inline void trophy_test()
{
	using namespace uwp_trophy;
	using report = std::array<word, 2>;
	constexpr auto stalled = [](word game)
	{
		wide wait = 0;
		for (word i = 1; i <= 100; ++i)
			wait += 2'000'000 / 100 + grace_us(game, i, i == 100);
		return wait;
	};
	static_assert(stalled(0) == 7'000'000 && stalled(1) == 7'000'000 && stalled(5) == 7'000'000);
	static_assert(stalled(2) == 2'150'000 && stalled(3) == 2'150'000 && stalled(4) == 2'150'000);
	static_assert(grace_us(4, 1, false) == 50'000 && grace_us(4, 2, false) == 50'000);
	static_assert(grace_us(4, 3, false) == 0 && grace_us(4, 100, true) == 50'000);

	// Use the same comparison loop as the Xbox loader with a memory file.
	struct file
	{
		std::string_view bytes;
		bool short_read{};
		explicit operator bool() const { return true; }
		std::size_t size() const { return bytes.size(); }
		std::size_t read(void* out, std::size_t count)
		{
			if (short_read || bytes.size() < count) return 0;
			std::memcpy(out, bytes.data(), count);
			bytes.remove_prefix(count);
			return count;
		}
	};
	const auto verify = [](std::string_view original, std::string_view local,
		bool bad_source = false, bool bad_copy = false, bool surplus = false)
	{
		installed_set files;
		assert(files.add(".", 0, false) && files.add("..", 0, false));
		assert(files.add("TROPUSR.DAT", 12345, true));
		assert(files.add("TROPCONF.SFM", local.size(), true));
		if (surplus) assert(files.add("OLD.PNG", 1, true));
		file src{original, bad_source};
		files.match("TROPCONF.SFM", original.size(), [&]{ return file{local, bad_copy}; },
			[&](void* out, std::size_t n){ return src.read(out, n); });
		return files.finish();
	};
	const std::string large(131073, 'x');
	auto changed = large;
	changed.back() = 'y';
	assert(verify(large, large).reason == result::current && verify(large, large).matched == 1);
	assert(verify(large, changed).reason == result::content);
	assert(verify(large, "truncated").reason == result::layout);
	assert(verify(large, large, true).reason == result::unreadable);
	assert(verify(large, large, false, true).reason == result::unreadable);
	assert(verify(large, large, false, false, true).reason == result::layout);
	assert(verify("English", "Deutsch").reason == result::content);
	installed_set missing;
	assert(!missing.add("subfolder", 0, false) && missing.finish().reason == result::layout);
	assert(missing.add("A.PNG", 1, true) && !missing.add("A.PNG", 1, true));
	static_assert(!asset("TROPUSR.DAT") && !asset("tropusr.dat") && !asset("TROPUSR.DAT."));
	static_assert(asset("TROP001.PNG") && !asset("..") && !asset("dir/name") && !asset("dir\\name"));
	static_assert(icon("ICON0.PNG") && icon("TROP001.PNG") && !icon("TROPCONF.SFM") && !icon("TROPUSR.DAT"));

	observer trace;
	assert(trace.read() == report{});
	const auto first = trace.begin(10);
	trace.advance(first, phase::header, 20);
	trace.advance(first, phase::install, 30);
	assert((trace.read(130) == report{100, 0x13000014}));
	trace.advance(first, phase::user, 230);
	trace.advance(first, phase::sync, 235);
	trace.advance(first, phase::callbacks, 240);
	trace.backlog(first, 5);
	trace.backlog(first, 1);
	assert((trace.read(245) == report{200 | (5u << 16), 0x1605001e}));
	trace.advance(first, phase::done, 2240);
	trace.advance(first, phase::idle, 2250);
	assert((trace.read(5000) == report{200 | (2000u << 16), 0x1705001e}));
	const auto second = trace.begin(2300);
	trace.backlog(first, 50);
	trace.advance(second, phase::idle, 2305);
	assert((trace.read(5000) == report{0, 0x29000005}));
	const auto third = trace.begin(10);
	trace.advance(third, phase::install, 20);
	trace.verified(third, {result::content, 75}, 314);
	trace.verified(second, {result::current, 9}, 315);
	report fields{};
	assert((trace.read(81'139, &fields)[0] & 65535u) == 65535);
	assert((fields == report{81'119, (294u << 16) | (75u << 4) | 4u}));
	trace.advance(third, phase::done, 81'140);
	trace.read(200'000, &fields);
	assert(fields[0] == 81'120);
	trace.reset();
	trace.read(200'001, &fields);
	assert(fields == report{});
	trace.advance(second, phase::done, 5001);
	assert(trace.read() == report{});
	for (word i = 0; i < 20; ++i) trace.begin(10);
	const auto last = trace.begin(10);
	trace.advance(last, phase::callbacks, 70010);
	trace.backlog(last, 512);
	assert((trace.read(140010) == report{0xffff0000, 0xf6ffffff}));
}
