#include "uwp_uniform_reuse.h"
#include <cstdio>
#include "cube_cache_test.h"
#include "uwp_spu_images.h"
#include "uwp_depth_clip.h"
#include "uwp_graphics.h"
#include "uwp_render_cost.h"
#include "uwp_pipeline_store.h"
#include "uwp_rsx_transfer.h"
#include "uwp_rsx_protection.h"
#include "uwp_rsx_inputs.h"
#include <array>
#include <cassert>
#include <bitset>
#include <cmath>
#include <limits>
#include <algorithm>
#include <utility>
#include <vector>
#include <thread>

struct transform_heap
{
	struct window_info
	{
		std::uint64_t offset{}, range{};
	};
	template<unsigned Alignment>
	window_info window(std::uint64_t offset, std::uint64_t bytes, std::uint64_t limit) const
	{
		static_assert(Alignment == 16);
		if (limit > (16u << 20)) return {0, ~std::uint64_t{}};
		const auto base = (offset / limit) * limit;
		if (offset + bytes > base + limit) return {offset, bytes};
		return {base, limit};
	}
};

static void test_transform_updates()
{
	// A descriptor can stay in place, advance, wrap, or cover an exact
	// allocation that straddles two windows. The shader adds vec4 indices.
	transform_heap heap;
	transform_heap::window_info desc{};
	const auto check = [&](std::uint64_t addr, unsigned size, std::uint64_t expected, unsigned limit = 65536)
	{
		auto offset = addr;
		uwp_rsx::select_transform_window(heap, desc, offset, size, limit);
		assert(desc.offset == expected && offset + size <= desc.range);
		assert(desc.offset + (offset / 16) * 16 == addr);
	};
	check(65536 - 64, 64, 0);
	check(65536, 8192, 65536);
	check(65536 + 336, 80, 65536);
	check(131072 - 256, 512, 131072 - 256);
	check((16u << 20) - 8192, 8192, (16u << 20) - 65536);
	check(0, 128, 0);
	check(131072 + 16, 64, 0, 32u << 20);

	struct updates
	{
		bool transform_constants_data_changed{};
		unsigned patch_load_offset{}, patch_load_count{};
		std::bitset<468> additional_constants;
	} state{};
	uwp_rsx::record_transform_write(state, 20, 4);
	assert(state.transform_constants_data_changed && state.patch_load_offset == 20 &&
		state.patch_load_count == 4 && !state.additional_constants.any());
	uwp_rsx::record_transform_write(state, 467, 1);
	uwp_rsx::record_transform_write(state, 19, 3);
	uwp_rsx::record_transform_write(state, 0, 1);
	uwp_rsx::record_transform_write(state, 20, 2);

	// Full register files and shaders with a compact constant lookup table
	// must retain all earlier writes without duplicating overlaps or gaps.
	std::array<unsigned, 468> full{};
	uwp_rsx::visit_transform_writes(state, 468, std::array<unsigned, 0>{},
		[&](unsigned dst, unsigned src) { assert(dst == src); ++full[dst]; });
	for (unsigned i = 0; i < full.size(); ++i)
		assert(full[i] == unsigned(i == 0 || i == 467 || (i >= 19 && i <= 23)));

	const std::array<unsigned, 6> ids{2, 19, 20, 23, 24, 467};
	std::array<unsigned, 6> compact{};
	uwp_rsx::visit_transform_writes(state, 6, ids,
		[&](unsigned dst, unsigned src) { compact[dst] += src; });
	assert((compact == std::array<unsigned, 6>{0, 19, 20, 23, 0, 467}));
	state = {};
	uwp_rsx::record_transform_write(state, 468, 1);
	uwp_rsx::record_transform_write(state, 10, 0);
	assert(!state.transform_constants_data_changed && !state.additional_constants.any());
	uwp_rsx::record_transform_write(state, 466, 4);
	assert(state.patch_load_count == 2);
	uwp_rsx::record_transform_write(state, 467, ~0u);
	assert(state.additional_constants.count() == 1 && state.additional_constants[467]);
}

static void test_input_trace()
{
	uwp_rsx::input_trace trace;
	std::array<std::uint8_t, 256> data{};
	const auto bind = [&] { trace.bind(0x30308000, 256, 128, 1024, 4, 8, false); };
	const auto get = [&] { trace.get(0x30310000, 256, data.data()); };
	const auto& t = trace.targets[0];
	trace.begin("BCUS98372");
	bind();
	assert(!trace.enabled && !t.binds);
	trace.begin("BCUS98148");
	trace.bind(0x30300000, 1280, 720, 5120, 4, 8, false);
	trace.bind(0xffff8000, 256, 128, 1024, 4, 8, false);
	trace.bind(0x30300000, 256, 128, 64, 4, 8, false);
	assert(!t.binds);
	bind();
	get();
	data.fill(32);
	get();
	data[0] = 255;
	get();
	assert(t.binds == 1 && t.reads == 3 && t.zero_samples == 1 && t.uniform_samples == 1);
	trace.get(0x30307f80, 256, data.data());
	trace.get(0x30327f80, 256, data.data());
	trace.get(0x30310000, 64, data.data());
	assert(t.reads == 3 && data[0] == 255);
	for (unsigned i = 0; i < 65; ++i) trace.bind(0x10000000, 1280, 720, 5120, 4, 8, false);
	get();
	assert(t.reads == 3);
	bind();
	get();
	assert(t.binds == 2 && t.reads == 4);
	trace.bind(0x30308000, 256, 128, 1024, 4, 8, true);
	get();
	assert(trace.targets[1].reads == 1 && trace.targets[1].blit && t.reads == 4);
	for (unsigned i = 0; i < 33; ++i) trace.bind(0x40000000 + i * 65536, 96, 64, 384, 4, 8, false);
	assert(trace.dropped == 1);
	trace.begin("BCUS98148");
	get();
	assert(!t.binds && !t.reads && !trace.targets[1].reads && !trace.dropped);

	// Two tightly packed 36 KiB buffers share the first 64 KiB page.
	constexpr unsigned base = 0x30500000u, bytes = 512 * 72, second = base + bytes;
	constexpr unsigned local = 0xc0080000u;
	const auto select = [&] { return trace.writeback(base, 128, 72, 512, 4, 8); };
	const auto bind_small = [&](unsigned address) { trace.bind(address, 128, 72, 512, 4, 8, false); };
	const auto& left = trace.targets[32];
	const auto& right = trace.targets[33];
	bind_small(base);
	bind_small(second);
	// A second thread can rebind the left buffer during the shared-page
	// lookup. Simulate observing a publication one ahead of our clock.
	trace.targets[32].last = trace.serial.load() + 1;
	assert(trace.owner(base) == &left);
	trace.targets[32].last = trace.serial.load() - 1;
	assert(select() && left.protected_binds == 1 && !left.queued);
	assert(trace.writeback(second, 128, 72, 512, 4, 8));
	assert(trace.writeback(0x40000000u - bytes, 128, 72, 512, 4, 8));
	assert(!trace.writeback(0x40000001u - bytes, 128, 72, 512, 4, 8));
	assert(!trace.writeback(0, 128, 72, 512, 4, 8));
	assert(!trace.writeback(0xffffffffu, 128, 72, 512, 4, 8));
	assert(!trace.writeback(local, 128, 72, 512, 4, 8));
	assert(!trace.writeback(local, 256, 128, 1024, 4, 8));
	assert(!trace.writeback(local, 512, 256, 2048, 4, 8));
	assert(!trace.writeback(base, 128, 71, 512, 4, 8));
	assert(!trace.writeback(base, 128, 72, 1024, 4, 8));
	assert(!trace.writeback(base, 128, 72, 512, 2, 8));
	assert(!trace.writeback(base, 128, 72, 512, 4, 9));
	trace.download(base, bytes, 512, false);
	trace.download(second - 512, 512, 512, true);
	trace.download(second - 512, 513, 512, true);
	trace.download(base, 1, 2048, true);
	trace.download(base, 0, 512, true);
	trace.complete(base, bytes, 512);
	trace.complete(base, bytes + 1, 512);
	trace.get(base, 256, data.data());
	trace.get(second, 256, data.data());
	trace.read_fault(base, true, false);
	trace.read_fault(base + 1, false, true);
	trace.read_fault(second - 1, false, false);
	trace.read_fault(second + bytes, true, false);
	bind_small(base);
	trace.read_fault(second, false, true);
	trace.download(second, bytes, 512, false);
	trace.complete(second, bytes, 512);
	trace.bind(base, 128, 72, 512, 4, 8, true);
	trace.read_fault(base, true, false);
	trace.download(base, 512, 512, true);
	trace.complete(base, 512, 512);
	assert(left.spu_faults == 1 && left.ppu_faults == 1 && left.other_faults == 1);
	assert(right.ppu_faults == 1 && !right.spu_faults && !right.other_faults);
	assert(left.queued == 2 && left.tiled == 1 && left.flushed == 1 && left.reads == 1);
	assert(right.queued == 1 && !right.tiled && right.flushed == 1 && right.reads == 1);
	trace.bind(local, 256, 128, 1024, 4, 8, false);
	trace.transfer(local, 1024, base);
	trace.transfer(local, 128 * 1024 + 1, base);
	trace.transfer(local, 4096, local);
	trace.transfer(base, 4096, second);
	assert(trace.copies_to_main == 2 && trace.matched_copies == 1 && t.transfer_reads == 1);
	trace.begin("BCUS98372");
	assert(!select() && !trace.enabled);
	trace.begin("BCUS98148");
	assert(select() && trace.enabled && !left.queued && !left.flushed && !left.protected_binds);
	assert(!left.spu_faults && !left.ppu_faults && !left.other_faults && !trace.copies_to_main && !t.transfer_reads);
	trace.begin("BCUS98148");
	assert(select()); // Selection is independent of diagnostic capacity.
	assert(trace.producer.binds == 1 && !trace.producer.aliases);
	for (unsigned format : {4u, 5u})
	{
		assert(!trace.writeback(base, 128, 72, 512, 4, format));
		assert(!trace.writeback(local, 128, 72, 512, 4, format));
		assert(!trace.writeback(base, 128, 72, 1024, 4, format));
		assert(!trace.writeback(base, 128, 72, 512, 2, format));
	}
	assert(trace.producer.binds == 1 && trace.producer.aliases == 2);
	assert(!trace.writeback(base, 128, 72, 512, 4, 14)); // Other byte order
	assert(!trace.writeback(base, 128, 72, 512, 4, 15));
	assert(trace.producer.aliases == 2);
	// Change write masks on the same framebuffer. Unrelated MRT writes,
	// stale slots from a previous pass and depth-only draws do not count.
	std::array<bool, 4> writable{};
	const std::array<std::uint8_t, 4> slots{2, 1, 0, 3};
	assert(!trace.writes_input(writable, slots, 2));
	writable[0] = true;
	assert(!trace.writes_input(writable, slots, 2));
	writable[1] = true;
	assert(!trace.writes_input(writable, slots, 1));
	assert(trace.writes_input(writable, slots, 2));
	writable[2] = true;
	assert(trace.writes_input(writable, slots, 1));
	assert(!trace.writes_input(writable, slots, 0));
	trace.producer.lookup(false, true, 300); // Warm lookup
	trace.producer.lookup(true, true, 200);
	trace.producer.lookup(true, false, 500); // Pre-existing placeholder
	trace.producer.lookup(true, true, 100);
	assert(trace.producer.lookups == 4 && trace.producer.inline_ready == 2);
	assert(trace.producer.unavailable == 1 && trace.producer.max_inline_us == 200);
	trace.begin("BCUS98372");
	assert(!trace.producer.binds && !trace.producer.lookups && !trace.producer.max_inline_us);
	assert(!trace.writeback(base, 128, 72, 512, 4, 4));
	assert(!trace.producer.aliases);
	trace.transfer(local, 1024, base);
	assert(!select() && !trace.enabled && !trace.copies_to_main);
}

static void test_texture_protection()
{
	using watch = uwp_rsx::texture_upload_watch;
	using reason = watch::reason;
	constexpr auto mask = watch::classify(true, 1, 1024, 1024, 1u << 20, true, false);
	constexpr auto rewrite = watch::classify(true, 1, 512, 512, 1u << 20, false, true);
	static_assert(mask == reason::mask && rewrite == reason::rewrite);
	static_assert(watch::classify(true, 1, 512, 512, 1u << 20, false, false) == reason::ordinary);
	static_assert(watch::classify(false, 1, 128, 128, 16384, true, true) == reason::ordinary);
	static_assert(watch::classify(true, 2, 128, 128, 20480, true, true) == reason::ordinary);
	static_assert(watch::classify(true, 1, 1025, 128, 131200, true, true) == reason::ordinary);
	static_assert(watch::classify(true, 1, 128, 1025, 131200, true, true) == reason::ordinary);
	static_assert(watch::classify(true, 1, 512, 512, (1u << 20) + 1, true, true) == reason::ordinary);
	static_assert(watch::classify(true, 1, 64, 64, 4095, true, true) == reason::ordinary);
	static_assert(watch::classify(true, 1, 64, 64, 4096, true, false) == reason::mask);

	uwp_rsx::texture_protection p;
	unsigned searches = 0, writes = 0;
	std::vector<unsigned> queue{1, 2, 3, 4};
	const auto apply = [&](unsigned count)
	{
		return p.try_read_only([&] { ++searches; return count; },
			[&](unsigned prefix)
			{
				assert(prefix == 3 && !writes);
				queue.erase(queue.begin(), queue.begin() + prefix);
			},
			[&] { assert(queue.size() == 1 && queue.front() == 4); ++writes; });
	};
	{
		const watch first_bind(mask);
		assert(!apply(3) && !searches);
	}
	p.begin("BCUS98148");
	assert(!apply(3) && !searches);
	{
		const watch first_bind(mask);
		// A concurrent unrelated protection must not inherit this hint.
		std::thread other([&] { assert(!apply(3)); });
		other.join();
		assert(!searches && apply(3));
		{
			const watch nested(reason::ordinary);
			assert(!apply(0));
		}
		assert(apply(0));
	}
	assert(!apply(0));
	{
		const watch dirty(rewrite);
		assert(apply(0));
	}
	assert(p.immediate == 3 && p.conflicts == 1 && p.masks == 2 && p.rewrites == 1);
	assert(searches == 3 && writes == 3);
	assert(p.end() && !p.end());

	// Preserve LBP2's earlier behavior even with no hint. No state carries
	// into an unrelated title on the next boot.
	p.begin("BCUS98372");
	assert(!p.immediate && !p.conflicts && !p.masks && !p.rewrites);
	searches = writes = 0;
	queue = {1, 2, 3, 4};
	assert(apply(3) && apply(0));
	assert(p.immediate == 2 && p.conflicts == 1 && searches == 2 && writes == 2);
	p.begin("OTHER");
	assert(!apply(0) && !p.immediate && !p.conflicts && searches == 2 && writes == 2);
	const watch first_bind(mask);
	assert(apply(0) && p.masks == 1);
	assert(p.end() && !apply(0) && searches == 3);
}

static void test_color_rebind()
{
	enum class format { argb, xrgb_one, xrgb_zero, other };
	struct mapping { unsigned a; };
	struct target
	{
		struct { int format = 0; } info;
		mapping native_component_map{2};
		format guest = format::argb;
		unsigned sample_count = 1, updates = 0, pixel = 0x46801234;
		unsigned samples() const { return sample_count; }
		format get_surface_color_format() const { return guest; }
		void set_format(format next) { guest = next; }
		void set_native_component_layout(mapping next) { native_component_map = next; ++updates; }
	} image;
	const auto layout = [](format f)
	{
		return std::pair{f == format::other ? 1 : 0,
			mapping{f == format::argb ? 2u : f == format::xrgb_one ? 1u : 0u}};
	};
	const auto bind = [&](format next) { return uwp_rsx::rebind_color_alias(image, next, layout); };
	assert(!bind(format::argb) && !bind(format::other));
	assert(bind(format::xrgb_one) && image.native_component_map.a == 1);
	assert(!bind(format::xrgb_one));
	assert(bind(format::xrgb_zero) && !image.native_component_map.a);
	assert(bind(format::argb) && image.native_component_map.a == 2);
	image.sample_count = 4;
	assert(!bind(format::xrgb_one));
	assert(image.updates == 3 && image.guest == format::argb && image.pixel == 0x46801234);

	struct descriptor { unsigned ref_address; } old_view{42}, other{52};
	std::array<descriptor*, 16> slots{};
	slots[1] = slots[15] = &old_view;
	slots[2] = &other;
	assert(uwp_rsx::color_alias_units(slots, 42) == 0x8002);
	assert(!uwp_rsx::color_alias_units(slots, 100));
}

static void test_hud_streams()
{
	// Simulate a weak hit with a stable anchor but a different atlas UV.
	struct range { unsigned uv; };
	struct weak_cache
	{
		range old{12};
		virtual const range* find_vertex_range(std::uint32_t address, std::uint32_t)
		{
			return address == 0x1000 ? &old : nullptr;
		}
		virtual ~weak_cache() = default;
	};
	using streams = uwp_rsx::hud_streams;
	uwp_rsx::reflection_sampling r{};
	auto& hud = r.hud;
	uwp_rsx::hud_vertex_cache<weak_cache, range> cache(hud);
	static_assert(!streams::supports("BCUS98372"));
	{
		r.begin("BCUS98148", true, 100);
		assert(hud.enabled && !hud.candidate && !hud.refreshed && !hud.draws);
		hud.draw(true, 8, true, false, true);
		assert(hud.candidate && hud.prioritize && !hud.queue_only && hud.draws == 1);
		cache.old.uv = 12;
		const auto* cached = cache.find_vertex_range(0x1000, 128);
		const unsigned current_uv = cached ? cached->uv : 24;
		assert(current_uv == 24 && hud.refreshed == 1 && hud.refreshed_bytes == 128);
		assert(!cache.find_vertex_range(0x1000, streams::max_bytes));
		assert(cache.find_vertex_range(0x1000, streams::max_bytes + 1));
		assert(!cache.find_vertex_range(0x2000, 128));
		assert(hud.refreshed == 2 && hud.refreshed_bytes == 128 + streams::max_bytes);

		// State transitions do not require a different shader.
		hud.draw(true, 8, true, true, true);
		assert(cache.find_vertex_range(0x1000, 128));
		hud.draw(true, 8, false, false, true);
		assert(cache.find_vertex_range(0x1000, 128));
		hud.draw(false, 8, true, false, true);
		assert(cache.find_vertex_range(0x1000, 128));
		hud.draw(true, 8, true, false, false);
		assert(cache.find_vertex_range(0x1000, 128));
		hud.draw(true, 9, true, false, true);
		assert(cache.find_vertex_range(0x1000, 128));
		hud.draw(true, 0, true, false, true);
		assert(cache.find_vertex_range(0x1000, 128));
		assert(hud.refreshed == 2 && hud.draws == 1);
	}
	// LBP2 uses the same draw shape only for priority. The normal
	// vertex cache must still hit even when a menu pipeline is absent.
	r.begin("BCUS98372", true, 100);
	assert(hud.queue_only && !hud.enabled && !hud.candidate && !hud.prioritize);
	for (unsigned bit = 0; bit < 16; ++bit)
	{
		hud.draw(true, 1u << bit, true, false, true);
		assert(hud.prioritize && !hud.candidate && cache.find_vertex_range(0x1000, 128));
		hud.draw(true, 1u << bit, true, true, true);
		assert(!hud.prioritize);
	}
	static_assert(!streams::matches(true, 0, true, false, true));
	static_assert(!streams::matches(true, 9, true, false, true));
	static_assert(!streams::matches(false, 8, true, false, true));
	static_assert(!streams::matches(true, 8, false, false, true));
	static_assert(!streams::matches(true, 8, true, false, false));
	hud.draw(true, 8, true, false, true);
	assert(hud.prioritize && hud.draws == 17 && !hud.refreshed && !hud.refreshed_bytes);
	r.begin("BCUS98245", true, 100);
	assert(!hud.queue_only && !hud.prioritize);
	hud.draw(true, 8, true, false, true);
	assert(!hud.enabled && !hud.prioritize && !hud.draws && !hud.refreshed && !hud.refreshed_bytes);
	assert(cache.find_vertex_range(0x1000, 128));
}

static void test_pipeline_store()
{
	using uwp_shader::compatible_pass;
	constexpr auto color = 0x1002cull;
	constexpr auto depth = 0x17e00ull;
	// Every combination of general and optimal layouts must match. The
	// number of targets and the depth format are always significant.
	for (unsigned colors = 0; colors <= 4; ++colors)
	for (unsigned ds = 0; ds < 2; ++ds)
	{
		auto key = (colors ? color : 0ull) | (ds ? depth : 0ull);
		for (unsigned i = 0; i < colors + ds; ++i)
			key |= (i == colors ? 3ull : 2ull) << (22 + 3 * i);

		for (unsigned mask = 0; mask < (1u << (colors + ds)); ++mask)
		{
			auto other = key;
			for (unsigned i = 0; i < colors + ds; ++i)
				if (mask & (1u << i))
					other -= (i == colors ? 2ull : 1ull) << (22 + 3 * i);
			assert(compatible_pass(other, colors) == key);
			for (const auto flag : { 1ull << 37, 1ull << 42, 1ull << 63 })
				assert(compatible_pass(other | flag, colors) == (other | flag));
			assert(compatible_pass(other, colors + 1) == other);
			if (colors) assert(compatible_pass(other, colors - 1) == other);
		}
	}
	constexpr auto feedback = color | (4ull << 22) | (1ull << 25);
	static_assert(compatible_pass(feedback, 2) == feedback);
	static_assert(compatible_pass(0, 256) == 0);
	constexpr auto general = 1ull << 22;
	for (unsigned samples : {1, 2, 4, 8})
	for (unsigned format = 1; format <= 255; ++format)
	{
		const auto bits = (samples << 16) | format;
		assert(compatible_pass(bits | general, 1) == (bits | (2ull << 22)));
	}
	static_assert(compatible_pass(0x10000ull | general, 1) == (0x10000ull | general));
	static_assert(compatible_pass(0x3002cull | general, 1) == (0x3002cull | general));
	struct record
	{
		std::uint64_t vertex_program_hash{}, fragment_program_hash{}, pipeline_storage_hash{}, extra{};
	};
	uwp_shader::recent_descriptors<record> files;
	const record a{1, 2, 3, 4};
	assert(!files.matches(a));
	files.remember(a);
	for (unsigned i = 0; i < 15; ++i) assert(files.matches(a));
	assert(!files.matches(a));
	files.remember(a);
	assert(!files.matches(record{1, 2, 3, 5})); // same bucket and hashes, different data
	assert(!files.matches(a));
	std::array<std::thread, 6> writers;
	for (unsigned i = 0; i < writers.size(); ++i)
		writers[i] = std::thread([&, i]
		{
			for (unsigned j = 0; j < 100; ++j)
			{
				files.remember(record{1, 2, 3, i});
				assert(!files.matches(record{1, 2, 3, 7}));
			}
		});
	for (auto& worker : writers) worker.join();
}

static void test_scene_queue()
{
	static_assert(uwp_work::draw_hash(3, 4, 0, 0, 0, 0, 1) != uwp_work::draw_hash(4, 3, 0, 0, 0, 0, 1));
	uwp_work::draw_queue<unsigned> q;
	std::array<uwp_work::demand, 80> signals;
	for (unsigned i = 0; i < signals.size(); ++i)
	{
		signals[i] = std::make_shared<uwp_work::draw_demand>(0);
		q.push(signals[i], i);
	}
	// New requests can raise the priority of work already in line.
	for (unsigned i : {20u, 56u, 18u})
	{
		signals[i]->hits = 20;
		assert(*q.take() == i);
	}
	signals[28]->hits = 100;
	signals[79]->hits = 200; // outside the old 64-entry scan
	assert(*q.take() == 0);
	assert(*q.take() == 79);
	++signals[70]->hits; // recently requested beats stale high demand
	assert(*q.take() == 70);
	assert(*q.take() == 28);
	assert(*q.take() == 1);
	q.clear();
	assert(!q.take());

	// One worker noticing a batch of visible materials must not consume
	// its siblings' priority. Four claims ago the scene changed entirely.
	for (unsigned i = 0; i < signals.size(); ++i)
	{
		signals[i]->hits = (i >= 10 && i <= 18) ? 1000 - i : 0;
		q.push(signals[i], i);
	}
	for (const auto i : {10u, 11u, 12u, 0u})
		assert(*q.take() == i);
	signals[77]->hits = 7;
	signals[78]->hits = 6;
	signals[79]->hits = 5;
	for (const auto i : {77u, 78u, 79u, 1u})
		assert(*q.take() == i);
	// Cold jobs can still finish in arrival order. Hits from the
	// previous scene no longer give them permanent priority.
	assert(*q.take() == 2);
	q.clear();

	// More than 256 pending jobs formerly left a permanently unscanned
	// middle. A hot job there must be noticed without draining either end.
	for (unsigned i = 0; i < 512; ++i)
		q.push(std::make_shared<uwp_work::draw_demand>(i == 224), i);
	std::array<bool, 512> taken{};
	for (unsigned i = 0; i < taken.size(); ++i)
	{
		auto job = q.take();
		assert(job && !taken.at(*job));
		taken[*job] = true;
		if (i == 2) assert(taken[224]);
	}
	assert(!q.take() && q.clear().deep == 1);

	// One claim per token, including while new work enters the queue.
	std::array<std::atomic<unsigned>, 512> seen{};
	std::atomic<unsigned> ready{};
	std::array<std::thread, 4> consumers;
	for (auto& worker : consumers)
	{
		worker = std::thread([&]
		{
			for (unsigned i = 0; i < 128; ++i)
			{
				auto tokens = ready.load();
				while (!tokens || !ready.compare_exchange_weak(tokens, tokens - 1))
					tokens = ready.load();
				auto job = q.take();
				assert(job && *job < seen.size());
				++seen[*job];
			}
		});
	}
	for (unsigned i = 0; i < seen.size(); ++i)
	{
		q.push(signals[i % signals.size()], i);
		++signals[(i + 11) % signals.size()]->hits;
		++ready;
	}
	for (auto& worker : consumers) worker.join();
	for (const auto& item : seen) assert(item == 1);
	assert(!ready && !q.take());

	static_assert(uwp_work::assist(0, 0) && uwp_work::assist(1, 0));
	static_assert(!uwp_work::assist(2, 959) && uwp_work::assist(2, 960));
	static_assert(!uwp_work::assist(3, 1151) && uwp_work::assist(3, 1152));
	static_assert(!uwp_work::assist(uwp_work::private_lane, 4000));
	static_assert(!uwp_work::assist(4, 1279) && uwp_work::assist(4, 1280));
	static_assert(!uwp_work::assist(5, 1407) && uwp_work::assist(5, 1408));
	static_assert(!uwp_work::assist(4, 4096, true) && !uwp_work::assist(5, 4096, true));
	static_assert(uwp_work::draw_lanes == 8 && uwp_work::private_lane >= uwp_work::draw_lanes);
	static_assert(uwp_work::shared_pool(true, 2, 8) && !uwp_work::shared_pool(false, 2, 8));
	static_assert(!uwp_work::shared_pool(true, 2, 7) && !uwp_work::shared_pool(true, 8, 8));
	static_assert(!uwp_work::assist(6, 1791) && uwp_work::assist(6, 1792));
	static_assert(!uwp_work::assist(6, 4096, true));
	static_assert(!uwp_work::assist(7, 2047) && uwp_work::assist(7, 2048));
	static_assert(!uwp_work::assist(7, 4096, true));
	static_assert(uwp_work::assist(4, 1301) && !uwp_work::assist(5, 1301) &&
		!uwp_work::assist(6, 1301) && !uwp_work::assist(7, 1301));
	static_assert(uwp_work::assist_delay(6, 1792, false, false, true) == 0);
	static_assert(uwp_work::assist_delay(6, 1792, false, true, true) == 16'000);
	static_assert(uwp_work::assist_delay(6, 1792, true, true, true) == 500'000);
	static_assert(uwp_work::assist_delay(5, 1407, false, true, true) == 500'000);
	static_assert(uwp_work::assist_delay(5, 1408, false, true, false) == 500'000);
	static_assert(uwp_work::assist_delay(3, 1152, true, true, true) == 0);

	// Simulate an LBP1 scene change. A repeat HUD miss should get ahead
	// of a handful of scenery misses without displacing a whole model.
	std::array<uwp_work::demand, 143> cold;
	for (unsigned i = 0; i < cold.size(); ++i)
	{
		cold[i] = std::make_shared<uwp_work::draw_demand>(0);
		q.submit(i % 4, 1, cold[i], i);
	}
	cold[100]->hits += 4 * uwp_work::miss_weight(false);
	cold[140]->hits += 20 * uwp_work::miss_weight(false);
	cold[142]->hits += uwp_work::miss_weight(true);
	assert(*q.take(6, 1000) == 140);
	assert(*q.take(6, 1001) == 142);
	assert(*q.take(6, 1002) == 100);
	cold[141]->hits += uwp_work::miss_weight(true);
	assert(*q.take(6, 1003) == 0); // oldest job still gets its turn
	assert(*q.take(6, 1004) == 141);
	while (q.take(6, 1005)) {}
	assert(q.pending() == 15 && q.clear().cold_claims == 128);
	for (unsigned i = 0; i < 12; ++i)
		q.submit(0, 0, std::make_shared<uwp_work::draw_demand>(0), i);
	assert(*q.take(5) == 0 && !q.take(5));
	for (unsigned i = 1; i <= 6; ++i) assert(*q.take(4) == i);
	assert(!q.take(4) && q.pending() == 5);
	for (unsigned i = 7; i < 12; ++i) assert(*q.take(1) == i);
	assert(!q.take());
	q.clear();

	uwp_work::draw_priority priority;
	priority.select(1, 100, 100, 120'000, 500'000);
	assert(!priority.normal);
	priority.select(0, 2, 100, 120'000, 500'000);
	assert(!priority.normal);
	priority.select(0, 3, 1, 120'000, 500'000);
	assert(!priority.normal);
	priority.select(0, 3, 2, 33'332, 500'000);
	assert(!priority.normal);
	priority.select(0, 3, 2, 33'333, 500'000);
	assert(priority.normal);
	priority.finished(1'500'000);
	priority.select(0, 16, 4, 200'000, 1'500'001);
	assert(!priority.normal);
	priority.select(0, 16, 4, 200'000, 1'849'999);
	assert(!priority.normal);
	priority.select(0, 16, 4, 200'000, 1'850'000);
	assert(priority.normal);
	priority.finished(3'000'000);
	priority.select(0, 16, 4, 200'000, 6'000'000);
	assert(!priority.normal); // even a long pause cannot promote two in a row

	// Model the captured 192-job backlog with no further submissions.
	// No helper was assigned work, but both can claim directly, including
	// a recently requested job from the end of the queue.
	auto& shared = uwp_work::shared_draws<unsigned>;
	std::array<uwp_work::demand, 192> requests;
	for (unsigned i = 0; i < requests.size(); ++i)
	{
		requests[i] = std::make_shared<uwp_work::draw_demand>(0);
		shared.submit(i % 2, i, requests[i], i);
	}
	assert(shared.pending() == 192 && shared.assigned(0) == 96 && shared.assigned(1) == 96);
	assert(!shared.assigned(2) && !shared.assigned(3));
	++requests[191]->hits;
	assert(*shared.take(2, 400) == 191);
	++requests[100]->hits;
	assert(*shared.take(3, 500) == 100);
	assert(shared.assigned(0) == 95 && shared.assigned(1) == 95);
	std::array<std::atomic<unsigned>, 192> claimed{};
	++claimed[191];
	++claimed[100];
	std::array<std::thread, uwp_work::draw_lanes> lanes;
	for (unsigned lane = 0; lane < lanes.size(); ++lane)
		lanes[lane] = std::thread([&, lane]
		{
			while (auto job = shared.take(lane, 1000))
				++claimed.at(*job);
		});
	for (auto& worker : lanes) worker.join();
	for (const auto& count : claimed) assert(count == 1);
	for (unsigned i = 0; i < lanes.size(); ++i) assert(!shared.assigned(i));
	assert(!shared.pending());
	const auto stats = shared.clear();
	assert(stats.peak == 192 && stats.claimed == 192 && stats.deep == 2);
	assert(stats.longest_us == 1000 && stats.helpers >= 2);

	// Bursts above the bounded scan length still see both ends. An
	// abandoned session cannot leave a ticket or callback for the next.
	for (unsigned i = 0; i < 400; ++i)
		shared.submit(1, 0, std::make_shared<uwp_work::draw_demand>(i == 399), i);
	assert(*shared.take(0, 1) == 399);
	shared.clear();
	assert(!shared.take() && !shared.assigned(1) && !shared.pending());
	assert(!shared.clear().claimed);
}

static void test_persistent_scene()
{
	using namespace uwp_work;
	scene_promotions = 0;
	// A draw seen 128 times in one frame has not yet persisted. A
	// once-per-frame material has, including over an unsigned wrap.
	scene_frame = UINT32_MAX;
	draw_demand sample;
	for (unsigned i = 0; i < 128; ++i) sample.observe(false);
	assert(!sample.persistent(UINT32_MAX));
	scene_frame = 0;
	sample.observe(false);
	assert(sample.persistent(0) && sample.persistent(1) && !sample.persistent(2));
	scene_frame = 2;
	sample.observe(true);
	assert(!sample.persistent(2) && sample.hits == 137);

	// A scene transition queues a burst of one-frame variants followed
	// by three materials that are still missing on the next frame.
	// Manual lanes retain the old policy. In either order all 91 jobs
	// must finish once, and every fourth turn must take the oldest.
	for (const unsigned lane : {private_lane, 0u})
	{
		draw_queue<unsigned> queue;
		std::array<demand, 91> records;
		std::array<bool, 91> done{};
		for (unsigned i = 0; i < records.size(); ++i)
		{
			records[i] = std::make_shared<draw_demand>();
			queue.submit(lane, 1, records[i], i);
			if (i < 88)
				for (unsigned n = 0; n < 64; ++n) records[i]->observe(false);
		}
		++scene_frame;
		for (unsigned i = 88; i < 91; ++i) records[i]->observe(i == 90);
		unsigned first_wave = 0;
		for (unsigned n = 1; n <= records.size(); ++n)
		{
			const auto job = queue.take(lane, 2);
			assert(job && !done.at(*job));
			if (n % 4 == 0)
				for (unsigned i = 0; i < *job; ++i) assert(done[i]);
			if (n <= 6 && *job >= 88) ++first_wave;
			if (lane == 0 && n == 1) assert(*job == 90); // HUD weight remains active
			done[*job] = true;
		}
		assert(!queue.pending() && queue.clear().claimed == records.size());
		assert(first_wave == (lane == 0 ? 3u : 0u));
		assert(scene_promotions == first_wave);
	}

	// Across a change of scene, the old streak no longer outranks
	// material demand from the newly visible scene.
	draw_queue<unsigned> queue;
	auto old = std::make_shared<draw_demand>();
	auto next = std::make_shared<draw_demand>();
	queue.submit(1, 1, old, 0);
	queue.submit(1, 1, next, 1);
	++scene_frame;
	old->observe(false);
	scene_frame += 2;
	next->observe(false);
	next->observe(false);
	assert(*queue.take(0) == 1 && *queue.take(0) == 0);

	record_ready(1, 110);
	record_ready(3, 80);
	record_ready(30, 20);
	assert(scene_ready_us.exchange(0) == 109);
	record_ready(2, UINT64_MAX);
	assert(scene_ready_us.exchange(0) == UINT32_MAX);
}

static void test_busy_scenes()
{
	uwp_graphics::scheduler s{};
	auto frame = [&](unsigned now, unsigned idle, unsigned draws, bool enabled = true)
	{
		s.current.draws = draws;
		s.observe_submission(now, idle);
		s.next_frame(enabled, false);
		return s.active();
	};
	assert(!frame(1, 0, 900));
	assert(!frame(50'001, 0, 900)); // isolated slow frame
	assert(!frame(115'001, 44'000, 900)); // producer idle
	assert(!frame(175'001, 44'000, 50)); // too few draws
	assert(!frame(400'001, 44'000, 900)); // pause
	assert(!frame(460'001, 43'000, 900)); // counter reset
	assert(!frame(520'001, 44'000, 900));
	assert(frame(580'001, 45'000, 900));
	assert(frame(613'334, 45'000, 900));
	assert(frame(646'667, 45'000, 900));
	assert(!frame(680'000, 45'000, 900));
	assert(!frame(730'000, 45'000, 900, false));
	assert(!frame(780'000, 45'000, 900, false));
}

static void test_target_after_dense_split()
{
	using uwp_graphics::scheduler;
	using type = scheduler::upload_type;
	scheduler s;
	// Two dense frames precede an early geometry submission. No regular
	// slot has been spent, and only work in the new recording counts.
	for (unsigned i = 0; i < 2; ++i)
	{
		s.current.draws = s.current.geometry_draws = 8192;
		s.next_frame(true, true);
	}
	s.current.draws = s.current.geometry_draws = 1024;
	s.current.dense_splits = s.current.early_dense = 1;
	s.submitted();
	for (unsigned i = 0; i < 96; ++i) s.drew([] { return 1; });
	assert(!s.at_target_change(4'001));
	assert(s.pending == 96 && !s.current.batches && !s.current.target_splits);

	auto timed = s;
	assert(!timed.at_target_change(12'000));
	assert(timed.at_target_change(12'001));
	auto full = s;
	for (unsigned i = 96; i < 1023; ++i) full.drew([] { return 2; });
	assert(!full.at_target_change(4'001));
	full.drew([] { return 2; });
	assert(full.at_target_change(4'001) && full.current.batches == 1 && !full.pending);

	// Preserve the first kick, isolated spikes, lighter scenes, streams
	// and even small fresh transfers in the new recording.
	auto ordinary = [&](auto change)
	{
		auto copy = s;
		change(copy);
		assert(copy.at_target_change(4'001));
	};
	ordinary([](auto& x) { x.current.dense_splits = x.current.early_dense = 0; });
	ordinary([](auto& x) { x.dense_frames = 1; });
	ordinary([](auto& x) { x.previous_draws = 8191; });
	ordinary([](auto& x) { x.previous_stream = true; });
	ordinary([](auto& x) { x.stream_frames = 1; });
	ordinary([](auto& x) { x.uploaded(2, 1, type::plain); });

	// Deferring a target hint never consumes an upload or label slot.
	assert(s.at_label_wait(1'000));
	s.uploaded(3, scheduler::large_upload, type::plain);
	assert(s.at_upload_boundary(true));
	assert(s.current.batches == 2 && s.current.dense_splits == 1 && !s.current.target_splits);
}

static void test_sustained_geometry()
{
	using namespace uwp_graphics;
	scheduler s;
	for (unsigned i = 0; i < 2; ++i)
	{
		s.current.draws = s.current.geometry_draws = 19'192;
		s.current.host_upload_bytes = 111'952;
		s.next_frame(true, true);
		assert(s.sustained_geometry == (i != 0));
	}
	s.uploaded(1, 111'952, scheduler::upload_type::plain);
	auto draw = [&](word n, us start)
	{
		s.current.geometry_draws += n;
		while (n--) s.drew([&] { return start; });
	};
	draw(200, 1);
	assert(s.at_target_change(4'001));
	draw(600, 5'000);
	assert(!s.at_target_change(17'000) && s.current.dense_deferrals == 1);
	auto timed = s;
	assert(!timed.at_target_change(104'999));
	assert(timed.at_target_change(105'000));
	auto dependency = s;
	assert(dependency.at_label_wait(1'000));
	auto upload = s;
	upload.uploaded(2, 256u << 10, scheduler::upload_type::plain);
	assert(upload.at_target_change(17'000));
	auto full = s;
	full.pending = 4096;
	assert(full.at_target_change(17'000));
	// Independent geometry submissions clear pending work, while
	// progress towards the next useful target is frame-wide.
	for (word count : {424u, 4096u, 3072u})
	{
		draw(count, 5'000);
		++s.current.dense_splits;
		s.submitted();
	}
	draw(9'595 - s.current.geometry_draws, 180'000);
	assert(!s.at_target_change(192'000));
	draw(1, 192'000);
	assert(s.at_target_change(192'000) && s.current.batches == 2 && s.current.target_splits == 2);
	s.next_frame(true, true);
	assert(!s.sustained_geometry);
}

static void test_pipeline_burst()
{
	uwp_rsx::reflection_sampling r{};
	r.begin("BCUS98148", true, 100);
	auto& jobs = r.pipelines;
	std::array<unsigned, 8> queue{};
	const auto load = [&](unsigned i) { return queue.at(i); };

	// A quiet scene, a manual limit or a smaller pool cannot recruit spares.
	queue = {3, 1};
	assert(jobs.select(0, 2, 8, true, load) == 1);
	queue = {2, 3};
	assert(jobs.select(0, 2, 8, false, load) == 0);
	assert(jobs.select(0, 2, 7, true, load) == 0);
	assert(jobs.select(0, 1, 8, true, load) == 0);
	assert(!jobs.spare_jobs);
	assert(jobs.select(0, 2, 8, true, load) == 2);
	queue[2] = 1;
	assert(jobs.select(0, 2, 8, true, load) == 3);
	assert(jobs.spare_jobs == 2 && jobs.peak_outstanding == 6);
	queue[4] = queue[5] = 1;
	jobs.select(0, 2, 8, true, load);
	assert(jobs.peak_outstanding == 8);
	queue[6] = queue[7] = 1;
	jobs.select(0, 2, 8, true, load);
	assert(jobs.peak_outstanding == 10);
	// A manual selection or undersized pool cannot read borrowed slots.
	auto limited = [](unsigned i) { assert(i < 2); return i; };
	assert(jobs.select(0, 2, 7, true, limited) == 0);
	assert(jobs.select(0, 2, 8, false, limited) == 0);

	// Model the 89-job first scene with no completions between submissions.
	queue = {};
	r.begin("BCUS98148", true, 100);
	for (unsigned n = 0; n < 89; ++n)
	{
		const unsigned index = jobs.select(n, 2, 8, true, load);
		assert(index < (n < 4 ? 2u : 4u));
		++queue.at(index);
	}
	assert(jobs.requests == 89 && jobs.peak_outstanding == 88);
	for (unsigned i = 0; i < 4; ++i)
		assert(queue[i] >= 22 && queue[i] <= 23);
	queue = {0, 1, 4, 3};
	assert(jobs.select(3, 2, 8, true, load) == 0);

	// A new title must not inherit either the mode or its counters.
	jobs.skipped[1] = jobs.skipped_other = 17;
	r.begin("BCUS98372", true, 100);
	assert(!r.enabled && !r.pair.wide && !jobs.requests && !jobs.spare_jobs &&
		!jobs.peak_outstanding && !jobs.skipped[1] && !jobs.skipped_other);
	queue = {2, 3};
	{
		uwp_work::optimizer_wait pressure;
		pressure.begin();
		assert(jobs.select(0, 2, 8, true, load) == 0 && !jobs.spare_jobs);
		jobs.free_mib = 959;
		assert(jobs.select(0, 2, 8, true, load) == 0 && jobs.peak_outstanding == 5);
		jobs.free_mib = 960;
		queue = {1, 1};
		assert(jobs.select(0, 2, 8, true, load) == 2);
		queue = {3, 3, 2, 0};
		assert(jobs.select(0, 2, 8, true, load) == 0);
		jobs.free_mib = 1152;
		assert(jobs.select(0, 2, 8, true, load) == 3);
		queue = {3, 3, 2, 2};
		assert(jobs.select(0, 2, 8, true, load) < 2);
		assert(jobs.select(0, 2, 8, false, load) < 2);
		queue = {};
		jobs.free_mib = 1000;
		for (unsigned i = 0; i < 60; ++i)
			++queue.at(jobs.select(i, 2, 8, true, load));
		assert(queue[0] == 27 && queue[1] == 27 && queue[2] == 6 && queue[3] == 0);
		queue = {2, 3};
		jobs = {};
	}
	assert(jobs.select(0, 2, 8, true, load) == 2 && jobs.spare_jobs == 1);
}

static void test_sample_pairs()
{
	using pair = uwp_rsx::sample_pair;
	uwp_rsx::reflection_sampling r{};
	r.begin("BCUS98148", true, 100);
	auto& p = r.pair;
	p.bind(r.enabled, true, 1280, 720);
	assert(p.candidate && !p.wide && !p.draw(1, true));
	assert(p.masks[1] == 1 && p.alpha_coverage == 1);
	p.requested = true;
	p.bind(r.enabled, false, 1280, 720);
	assert(!p.wide && !p.draw(2, false));
	p.bind(r.enabled, true, 640, 360);
	assert(!p.wide);
	p.bind(r.enabled, true, 1280, 720);
	assert(p.wide && !r.direct_grid(false, 1, 0, 0, 2560, 720, 2560, 720));
	assert(r.copy_color(true, 1, 1, 4, 0, 0, 2560, 720));
	assert(!r.copy_color(false, 1, 1, 4, 0, 0, 2560, 720));

	// Execute both one-lane passes, a zero mask and an unmasked draw.
	std::array<unsigned, 2560> row{};
	for (unsigned mask : {0xffffu, 0x5555u, 0xaaaau, 0u})
	{
		const auto ctrl = p.draw(mask, false);
		assert((ctrl & pair::active) && !(ctrl & ~pair::bits));
		const unsigned lanes = pair::lanes(ctrl);
		assert(lanes == (mask & 3u));
		for (unsigned x = 0; x < row.size(); ++x)
		{
			const float frag = x + 0.5f;
			const float guest_x = frag - 0.5f * frag;
			assert(guest_x == (x / 2) + ((x & 1) ? 0.75f : 0.25f));
			if (lanes == 3 || (lanes && (x & 1u) == lanes - 1u))
				row[x] = mask;
		}
		if (lanes == 3) assert(row.front() == mask && row.back() == mask);
	}
	for (unsigned x = 0; x < row.size(); ++x)
		assert(row[x] == ((x & 1) ? 0xaaaau : 0x5555u));
	p.bind(r.enabled, false, 1280, 720);
	assert(!p.wide && !p.draw(1, true));
	r.begin("BCUS98245", true, 100);
	assert(!r.enabled && !p.requested && !p.targets);
}

static void test_lbp2_mlaa_alternates()
{
	using namespace uwp_spu_images;
	struct segment { unsigned p_type, p_vaddr, p_filesz, p_memsz, p_offset, p_flags; };
	struct synthetic_elf
	{
		struct
		{
			unsigned e_ehsize = 52, e_phoff = 52, e_phentsize = 32, e_phnum = 2;
			unsigned e_shoff = 0, e_shentsize = 40, e_shnum = 0;
		} header;
		// Deliberately differ from the original program's file and LS offsets.
		std::array<segment, 2> progs{{
			{1, 0x3200, 0x600, 0x640, 0x200, 5},
			{1, 0x4000, 0x100, 0x100, 0x800, 6}
		}};
	};
	constexpr std::string_view serial = "BCUS98372";
	constexpr std::string_view title = "Disable SPU MLAA - LittleBigPlanet 2 (01)";
	constexpr std::string_view early = "SPU-976d2128f08c362731413b75c934101b76c3d73b";
	constexpr std::string_view shared = "SPU-702d0205a89d445d15dc0f96548546c4e2e7a59f";
	const std::vector<std::uint8_t> blank(0x900, 0xcc);
	for (auto id : {early, shared})
	{
		const auto* recipe = alternate_for(id, serial);
		assert(recipe && recipe->number == (id == early ? 8u : 10u));
		assert(managed_key(id, serial, title));
		assert(managed_key("BCUS98372-" + std::string(id), serial));
		assert(!managed_key("BCUS98362-" + std::string(id), serial));
		assert(!managed_key(id, serial, title, true));
		assert(!managed_key(id, serial, "My custom patch"));
		assert(!managed_key(id, "BCUS98362", title));
		auto image = blank;
		const synthetic_elf elf{};
		std::vector<std::uint32_t> applied;
		auto different = std::string(id);
		different.back() = '0';
		assert(apply_alternate(different, serial, image, elf, false, applied) == result::absent);
		assert(apply_alternate(id.substr(0, 12), serial, image, elf, false, applied) == result::absent);
		for (const auto other : {"", "BCUS98148", "BCUS98245", "BCUS98362", "BCUS98372X"})
			assert(apply_alternate(id, other, image, elf, false, applied) == result::absent);
		assert(apply_alternate(id, serial, image, elf, true, applied) == result::restored);
		assert(applied.empty() && image == blank);
		applied.push_back(0x1234);
		assert(apply_alternate(id, serial, image, elf, false, applied) == result::rejected);
		assert(applied == std::vector<std::uint32_t>{0x1234} && image == blank);
		applied.clear();
		const auto reject = [&](auto change)
		{
			auto copy = elf;
			change(copy);
			assert(apply_alternate(id, serial, image, copy, false, applied) == result::rejected);
			assert(applied.empty() && image == blank);
		};
		reject([](auto& e) { e.progs[0].p_type = 4; });
		reject([](auto& e) { e.progs[0].p_flags = 4; });
		reject([](auto& e) { e.progs[0].p_vaddr = 0xfffffffcu; });
		reject([](auto& e) { e.progs[0].p_offset = 0xfffffffcu; });
		reject([](auto& e) { e.progs[0].p_offset += 2; });
		reject([](auto& e) { e.progs[0].p_vaddr = 0x3400; });
		reject([](auto& e) { e.progs[0].p_memsz = 0x500; });
		reject([](auto& e) { e.progs[0].p_filesz = 0x300; }); // second word file-backed, first in BSS
		reject([](auto& e) { e.progs[1] = e.progs[0]; });
		reject([](auto& e) { e.progs[1].p_vaddr = 0x3600; });
		reject([](auto& e) { e.progs[1].p_offset = 0x600; });
		reject([](auto& e) { e.header.e_phoff = 0x400; });
		reject([](auto& e) { e.header.e_shoff = 0x600; e.header.e_shnum = 1; });
		assert(apply_alternate(id, serial, std::span(image).first(0x7ff), elf, false, applied) == result::rejected);
		assert(applied.empty() && image == blank);
		const auto state = apply_alternate(id, serial, image, elf, false, applied);
		assert(state == result::fast);
		auto expected = blank;
		const std::uint8_t first[]{0x40, 0x80, 0, static_cast<std::uint8_t>(id == early ? 29 : 28)};
		const std::uint8_t second[]{0x40, 0x80, 0, 5};
		const auto v1 = id == early ? 0x36d4u : 0x36bcu;
		const auto v2 = id == early ? 0x33d0u : 0x33c0u;
		std::copy_n(first, 4, expected.begin() + (v1 - 0x3000));
		std::copy_n(second, 4, expected.begin() + (v2 - 0x3000));
		assert(image == expected && applied.size() == 2 && applied[0] == v1 && applied[1] == v2);
		record(state, recipe->number);
		assert(current == result::fast && variant == recipe->number);
		current = result::absent;
		variant = 0;
	}
	assert(!alternate_for(mlaa_hash, serial));
}

static void test_spu_images()
{
	using namespace uwp_spu_images;
	const std::string id(mlaa_hash);
	catalog index;
	const key a{"BCUS98372", "01.06"}, b{"BCUS98148", "01.01"};
	index.observe(a, id);
	index.observe(a, id);
	index.observe(a, "SPU-abc");
	index.observe(a, "PPU-" + id.substr(4));
	index.observe(a, "SPU-" + std::string(40, 'z'));
	assert(index.snapshot(a) == hashes{id});
	assert(index.snapshot(b).empty());
	assert(index.snapshot({a.first, "01.33"}).empty());
	index.observe(b, id);
	index.begin(a);
	assert(index.snapshot(a).empty() && index.snapshot(b) == hashes{id});

	// Reproduce the segment table, never the contents, of the observed program.
	struct segment { unsigned p_type, p_vaddr, p_filesz, p_memsz, p_offset; };
	const std::array<segment, 4> table{{
		{1, 0x3000, 0x8aa0, 0x8aa0, 0x100},
		{1, 0xbb00, 0x20, 0x20, 0x8c00},
		{1, 0xbc00, 0, 0x32170, 0x8c00},
		{4, 0, 0x34, 0x34, 0x8c20}
	}};
	const std::vector<std::uint8_t> untouched(0x92b4, 0xcc);
	auto image = untouched;
	auto wrong = id;
	wrong.back() = '1';
	assert(managed_key(id, a.first));
	assert(managed_key(a.first + "-" + id, a.first));
	assert(!managed_key(b.first + "-" + id, a.first));
	assert(!managed_key(a.first + "-" + wrong, a.first));
	assert(!managed_key(id + "0", a.first));
	assert(!managed_key("PPU-" + id.substr(4), a.first));
	assert(uwp_spu_images::apply(wrong, image, table, false) == result::absent);
	assert(uwp_spu_images::apply(id, image, table, true) == result::restored);
	assert(uwp_spu_images::apply(id, std::span(image).first(0x8b9f), table, false) == result::rejected);
	for (unsigned segment::*field : {&segment::p_type, &segment::p_offset, &segment::p_vaddr, &segment::p_filesz, &segment::p_memsz})
	{
		auto malformed = table;
		++(malformed[0].*field);
		assert(uwp_spu_images::apply(id, image, malformed, false) == result::rejected);
	}
	auto duplicate = table;
	duplicate[1] = table[0];
	assert(uwp_spu_images::apply(id, image, duplicate, false) == result::rejected);
	assert(image == untouched);
	assert(uwp_spu_images::apply(id, image, table, false) == result::fast);
	auto expected = untouched;
	const std::uint8_t r30[]{0x40, 0x80, 0, 0x1e}, r6[]{0x40, 0x80, 0, 6};
	std::copy_n(r30, 4, expected.begin() + 0x844);
	std::copy_n(r6, 4, expected.begin() + 0x530);
	assert(image == expected);
	record(result::fast);
	record(result::fast);
	record(result::absent);
	assert(current == result::fast);
	record(result::rejected);
	assert(current == result::mixed);
	current = result::absent;
}

static void test_sampler_checks()
{
	using uwp_graphics::sampler_checks;
	enum source { shader_read, framebuffer_storage, blit, dma };
	enum class operation { nop, copy };
	struct descriptor
	{
		source upload_context = shader_read;
		bool image_handle = true, uwp_color_source{}, is_cyclic_reference{};
		unsigned samples = 1;
		struct
		{
			operation op = operation::nop;
			bool do_not_cache{}, force_bg_load{}, external_handle{};
		} external_subresource_desc;
	};
	const descriptor plain{};
	sampler_checks checks;
	// Preserve all checks after the first unit with possible side effects.
	// In particular a fragment upload may invalidate a clean vertex unit.
	for (unsigned clean = 0; clean < 256; ++clean)
	for (unsigned refs = 0; refs < 256; ++refs)
	{
		checks.fragment = clean & 15;
		checks.vertex = clean >> 4;
		unsigned fs = refs & 15, vs = refs >> 4;
		checks.trim_prefix(fs, vs);
		unsigned pending = refs;
		for (unsigned bit = 1; bit < 256; bit <<= 1)
		{
			if (pending & bit & ~clean) break;
			pending &= ~bit;
		}
		assert((fs | (vs << 4)) == pending);
	}
	checks = {};
	const auto remember = [&]
	{
		checks.checked(checks.fragment, 0, plain, true);
		checks.checked(checks.fragment, 15, plain, true);
		checks.checked(checks.vertex, 3, plain, true);
	};
	const auto reuse = [&] { return checks.reusable(2, 7, false, 0x8001, 0, 8, 0); };
	assert(!reuse());
	remember();
	for (int draw = 0; draw < 10'000; ++draw) assert(reuse());
	assert(!checks.reusable(2, 7, false, 0x8003, 0, 8, 0));
	assert(!checks.reusable(2, 7, false, 1, 0, 1, 0));
	// An unreferenced unit can change, then return on a different shader.
	assert(checks.reusable(2, 7, false, 1, 0x8000, 8, 0) && !reuse());
	remember();
	assert(!checks.reusable(2, 7, false, 1, 0, 8, 8) && !reuse());
	remember();
	assert(!checks.reusable(2, 7, true, 1, 0, 0, 0) && !reuse()); // write, unmap, trim
	remember();
	assert(!checks.reusable(2, 8, false, 1, 0, 8, 0)); // new render targets
	remember();
	assert(!checks.reusable(3, 8, false, 1, 0, 8, 0)); // recycled command buffer
	remember();
	assert(!checks.reusable(0, 8, false, 1, 0, 8, 0));
	remember();
	assert(!checks.reusable(0, 8, false, 1, 0, 8, 0));
	checks = {}; // renderer changes context
	assert(!reuse());
	const auto reject = [&](auto change, bool color = true)
	{
		remember();
		assert(reuse());
		auto d = plain;
		change(d);
		checks.checked(checks.fragment, 15, d, color);
		assert(!reuse() && checks.fragment == 1 && checks.vertex == 8);
	};
	for (auto context : {framebuffer_storage, blit, dma})
		reject([&](auto& d) { d.upload_context = context; });
	reject([](auto& d) { d.image_handle = false; });
	reject([](auto& d) { d.samples = 2; });
	reject([](auto& d) { d.uwp_color_source = true; });
	reject([](auto& d) { d.is_cyclic_reference = true; });
	reject([](auto& d) { d.external_subresource_desc.op = operation::copy; });
	reject([](auto& d) { d.external_subresource_desc.do_not_cache = true; });
	reject([](auto& d) { d.external_subresource_desc.force_bg_load = true; });
	reject([](auto& d) { d.external_subresource_desc.external_handle = true; });
	reject([](auto&) {}, false);
}

static void test_visibility_reports()
{
	using namespace uwp_graphics;
	struct pool
	{
		std::array<word, 3> count{};
		unsigned ready{}, reads{};
		bool check_query_status(unsigned i) const { return i < ready; }
		word get_query_result(unsigned i)
		{
			assert(i < ready);
			++reads;
			return count[i];
		}
	} q;
	const std::array<word, 3> ids{0,1,2};
	word result = 0, later = 0, blocked = 0;
	bool precise = false;
	const auto probe = [&] { return probe_queries(ids, q, precise, result, later); };
	assert(!probe() && !later && !q.reads);
	q.ready = 1;
	assert(!probe() && later == 1 && q.reads == 1 && !result);
	q.ready = 2;
	q.count[1] = 4;
	assert(probe() && result == 4 && q.reads == 3); // no need to wait for the third part
	precise = true;
	result = 0;
	assert(!probe() && !result && later == 2);
	unsigned waits = 0, pauses = 0;
	const auto wait = [&] { ++waits; return true; };
	const auto pause = [&](unsigned step)
	{
		++pauses;
		if (step == 2) q.ready = 3;
	};
	q.count[2] = 7;
	assert(resolve_queries(probe, wait, pause, [] { return false; }, blocked));
	assert(waits == 1 && pauses == 3 && blocked == 1 && result == 11);
	result = 0;
	q.count = {};
	assert(resolve_queries(probe, wait, pause, [] { return false; }, blocked));
	assert(!result && waits == 1 && pauses == 3 && blocked == 1);
	q.ready = 0;
	assert(!resolve_queries(probe, [] { return false; }, pause, [] { return false; }, blocked));
	assert(!resolve_queries(probe, wait, pause, [] { return true; }, blocked));
	assert(!result && waits == 2 && pauses == 3 && blocked == 3);

	frame f;
	f.draws = 308;
	f.host_upload_bytes = (10u << 20) + 1;
	f.queries[0] = 3;
	f.finish_query(776'123, 775'000, 1'000, 17, true);
	f.draws = 400;
	f.queries[0] = 4;
	f.finish_query(33, 0, 0, 0, false);
	assert(f.queries[4] == 776'156 && f.query_cost[0] == 775'000 && f.query_cost[1] == 1'000);
	assert(f.query_cost[2] == 776'123);
	assert(f.query_cost[3] == (308u | (17u << 10) | (11u << 18) | (3u << 24) | (1u << 31)));
	f.draws = f.queries[0] = f.host_upload_bytes = UINT32_MAX;
	f.queries[2] = 1;
	f.finish_query(782'000, 781'990, 9, 256, false);
	assert(f.query_cost[3] == 0x7fffffffu);
	f.finish_query(UINT32_MAX + us{5}, UINT32_MAX, 1, 257, true);
	assert(f.queries[4] == UINT32_MAX && f.query_cost[0] == UINT32_MAX);
	assert(f.query_cost[2] == UINT32_MAX && f.query_cost[3] == UINT32_MAX);

	scheduler s;
	struct report
	{
		bool owned, active;
		word num_draws;
	};
	const report claimed{true, true, 1};
	const auto record = [&](word draws, us duration, word pending, bool enabled)
	{
		s.current.draws = draws;
		s.current.query_us = duration;
		s.current.queries[5] = pending;
		s.next_frame(enabled, false);
		s.pending = 16;
	};
	record(388, 995'476, 0, true);
	assert(!s.query_candidate());
	record(388, 995'476, 1, false);
	assert(!s.query_candidate());
	record(388, 19'999, 1, true);
	assert(!s.query_candidate());
	assert(!s.report_candidate(claimed, false));
	record(388, 995'476, 1, true);
	assert(!s.report_candidate(report{false, true, 1}, false));
	assert(!s.report_candidate(report{true, false, 1}, false));
	assert(!s.report_candidate(report{true, true, 0}, false));
	assert(!s.report_candidate(claimed, true));
	s.pending = 15;
	assert(!s.at_query_boundary());
	assert(!s.report_candidate(claimed, false));
	s.pending = 16;
	s.current.batches = 2;
	assert(!s.at_query_boundary());
	assert(!s.report_candidate(claimed, false));
	s.current.batches = 1;
	assert(s.report_candidate(claimed, false));
	assert(s.at_query_boundary() && s.current.batches == 2 && s.current.queries[2] == 1 && !s.pending);
	assert(s.current.target_splits == 1);
	record(44, 20'000, 1, true);
	assert(s.at_query_boundary());
	s.pending = 16;
	assert(!s.at_query_boundary() && s.current.batches == 1);
	assert(!s.report_candidate(claimed, false));

	// A tiny first report spent nearly a second waiting behind a long
	// recording. Start the next frame's prefix while the CPU builds the
	// rest, still using no more than two early launches in total.
	auto delayed_state = [](word draws, word ordinal, word guest, us fence, bool split, bool enabled)
	{
		scheduler state;
		state.current.draws = draws;
		state.current.queries[0] = ordinal;
		state.current.queries[5] = 1;
		state.current.query_us = 998'191;
		state.current.finish_query(998'191, fence, 0, guest, split);
		state.next_frame(enabled, false);
		state.pending = 96;
		return state;
	};
	assert(!delayed_state(191,1,7,998'000,false,true).lead_candidate());
	assert(!delayed_state(469,2,7,998'000,false,true).lead_candidate());
	assert(!delayed_state(469,1,65,998'000,false,true).lead_candidate());
	assert(!delayed_state(469,1,7,49'999,false,true).lead_candidate());
	assert(!delayed_state(469,1,7,998'000,true,true).lead_candidate());
	assert(!delayed_state(469,1,7,998'000,false,false).lead_candidate());
	auto lead = delayed_state(469,1,7,998'000,false,true);
	lead.pending = 95;
	assert(!lead.at_query_lead());
	lead.pending = 96;
	lead.upload_bytes = scheduler::mixed_upload;
	assert(!lead.at_query_lead());
	lead.upload_bytes = 0;
	lead.current.queries[0] = 1;
	assert(!lead.at_query_lead());
	lead.current.queries[0] = 0;
	assert(lead.at_query_lead() && !lead.pending && lead.current.query_lead && !lead.current.expediting);
	lead.pending = 96;
	assert(!lead.at_query_lead());
	lead.pending = 1;
	assert(!lead.at_query_boundary());
	lead.pending = 2;
	assert(lead.report_candidate(claimed, false) && lead.at_query_boundary() && lead.current.expediting);
	assert(lead.current.batches == 2 && lead.current.target_splits == 2 && lead.current.queries[2] == 1);
	lead.pending = 96;
	assert(!lead.at_query_boundary());
	lead.current.draws = 469;
	lead.current.queries[0] = 1;
	lead.next_frame(true, false);
	lead.pending = 96;
	assert(lead.lead_candidate());
	lead.current.draws = 469;
	lead.current.queries[0] = 1;
	lead.next_frame(true, false);
	lead.pending = 96;
	assert(!lead.lead_candidate());

	// Reproduce a two-draw visibility read after a 211-draw prefix.
	const auto stalled = [](std::array<word, 2> tail, bool enabled = true)
	{
		scheduler state;
		auto& f = state.current;
		f.draws = 342;
		f.queries[0] = f.queries[5] = 1;
		f.query_us = 313'348;
		f.finish_query(f.query_us, 313'340, 8, 2, false, tail);
		state.next_frame(enabled, false);
		state.pending = 192;
		return state;
	};
	const auto observed = query_dispatch{7,100,211,1,false,false}.describe(7,211,2'020);
	auto entry = stalled(observed);
	assert(entry.entry_candidate(192) && !entry.at_query_entry(191));
	assert(!stalled(observed, false).entry_candidate(211));
	assert(!stalled({0,UINT32_MAX}).entry_candidate(211));
	for (const auto flag : {1u << 12, 1u << 24, 1u << 29, 1u << 30, 1u << 31})
		assert(!stalled({observed[0] ^ flag, observed[1]}).entry_candidate(211));
	assert(!stalled({observed[0],4'001}).entry_candidate(211));
	assert(!stalled({(observed[0] & ~4095u) | 191,1}).entry_candidate(211));
	entry.current.primary_lists = 1;
	assert(!entry.at_query_entry(211));
	entry.current.primary_lists = 0;
	entry.pending = 191;
	assert(!entry.at_query_entry(211));
	entry.pending = 192;
	entry.upload_bytes = scheduler::mixed_upload;
	assert(!entry.at_query_entry(211));
	entry.upload_bytes = 0;
	assert(entry.at_query_entry(211));
	assert(entry.current.entry_lead && entry.current.query_lead && !entry.pending);
	entry.pending = 192;
	assert(!entry.at_query_entry(211));
	assert(entry.at_query_boundary() && !entry.at_query_boundary() && entry.current.batches == 2);
	entry.current.draws = 342;
	entry.current.queries[0] = 1;
	entry.next_frame(true, false);
	entry.pending = 192;
	assert(entry.lead_candidate() && !entry.entry_candidate(211));

	uwp_render_cost::counters costs;
	const std::array<word, 2> empty{};
	costs.record((3u << 20) - 1, 123, false, false, false);
	assert(costs.read() == empty);
	costs.record(3u << 20, 123, true, true, true);
	costs.record(0, 999, false, true, false);
	const auto measured = costs.read();
	assert(measured[0] == 123 && measured[1] == (1u | 2u << 10 | 1u << 20));
	assert(costs.read() == measured);
	costs = {};
	assert(costs.read() == empty);
	for (unsigned i = 0; i < 1100; ++i)
		costs.record(4u << 20, UINT64_MAX, true, true, true);
	assert((costs.read() == std::array<word, 2>{UINT32_MAX, 0x3fffffffu}));

	query_dispatch stamp{9,80,374,3,true,false};
	const auto tail = stamp.describe(9,361,1'080);
	assert(tail[0] == (374u | (13u << 12) | (3u << 24) | (1u << 29) | (1u << 31)) && tail[1] == 1'000);
	assert((stamp.describe(8,361,1'080) == std::array<word, 2>{0,UINT32_MAX}));
	assert(!(stamp.describe(9,UINT32_MAX,1'080)[0] >> 31));
	assert(!(stamp.describe(9,375,1'080)[0] >> 31));
	assert(stamp.describe(9,361,70)[1] == UINT32_MAX);
	stamp = {10,40,9000,83,true,true};
	assert(stamp.describe(10,1,UINT64_MAX)[0] == UINT32_MAX);
	assert(stamp.describe(10,1,UINT64_MAX)[1] == UINT32_MAX - 1);
	frame details;
	details.finish_query(300,200,90,16,false, tail);
	details.finish_query(250,200,40,20,false, {});
	assert(details.query_tail == tail);
}

static void test_stage_timing()
{
	using namespace uwp_graphics;
	frame f;
	us now = 100;
	unsigned reads = 0;
	const auto clock = [&] { ++reads; return now; };
	{
		stage_timer skipped(f, &frame::sampler_us, clock, false);
	}
	assert(!reads && !f.timed_us());
	{
		stage_timer surface(f, &frame::framebuffer_us, clock);
		now = 120;
		{
			stage_timer blit(f, &frame::blit_us, clock);
			now = 130;
			f.swap_wait_us += 10;
			{
				stage_timer cleanup(f, &frame::cleanup_us, clock);
				now = 145;
			}
			now = 160;
		}
		now = 190;
	}
	assert(f.timed_us() == 90 && f.framebuffer_us == 50 && f.blit_us == 15);
	assert(f.cleanup_us == 15 && f.swap_wait_us == 10 && reads == 6);
	{
		stage_timer reset(f, &frame::query_us, clock);
		now = 0;
	}
	assert(!f.query_us);
}

static void test_costly_stream()
{
	using namespace uwp_graphics;
	using point = scheduler::upload_point;
	constexpr auto copy = scheduler::upload_type::plain;
	constexpr word image = 1280 * 720 * 4;
	auto complete = [](scheduler& s, word draws, us elapsed, us idle, us texture, word bytes)
	{
		s.current.draws = draws;
		s.current.host_upload_bytes = bytes;
		s.current.texture_us = texture;
		s.observe_submission(s.previous_submit + elapsed, idle);
		s.next_frame(true, false);
	};
	// A cold transfer, even a very slow one, cannot open a stream.
	scheduler s;
	s.observe_submission(1, 0);
	complete(s, 368, 1'101'965, 20'892, 56'447, 3 * image);
	s.uploaded(1, image, copy);
	assert(!s.upload_ready(true) && !s.stream_frames && !s.active());
	complete(s, 377, 388'000, 25'000, 42'000, 3 * image);
	assert(!s.active() && !s.previous_stream && s.costly_frames == 2);
	s.uploaded(2, scheduler::stream_bytes - 1, copy);
	assert(!s.upload_ready(true));
	s.uploaded(2, 1, copy);
	assert(!s.upload_ready() && s.upload_ready(true));
	assert(!s.at_closed_upload(2, point::before_draw, true, true));
	assert(!s.at_closed_upload(2, point::blit_or_wait, true, false));
	auto changed = s;
	assert(!changed.at_closed_upload(3, point::before_draw, true, false));
	assert(!changed.upload_bytes && !changed.upload_ready(true));
	auto mixed = s;
	mixed.drew([] { return 0; });
	assert(!mixed.at_upload_boundary() && !mixed.mixed_candidate());
	assert(!mixed.at_closed_upload(2, point::before_draw, true, false));
	assert(mixed.at_closed_upload(2, point::after_clause, false, false));
	assert(mixed.current.stream_splits == 1 && mixed.current.clause_upload_splits == 1);
	assert(s.at_closed_upload(2, point::before_draw, true, false));
	assert(s.current.stream_splits == 1 && s.current.transfer_only_splits == 1);
	s.uploaded(3, image, copy);
	assert(!s.at_closed_upload(3, point::blit_or_wait, false, false));
	s.pending = 32;
	assert(s.at_label_wait(1'000) && s.current.batches == 2);
	// Cross the normal 384-draw and 500 ms gates without arming
	// generic target splits or requiring a third qualifying frame.
	complete(s, 400, 700'000, 26'000, 33'000, 3 * image);
	assert(s.costly_frames == 2 && !s.active() && !s.stream_frames);
	const auto reject = [&](word draws, us elapsed, us idle, us texture, word bytes)
	{
		auto other = s;
		complete(other, draws, elapsed, idle, texture, bytes);
		other.uploaded(5, image, copy);
		assert(!other.costly_frames && !other.upload_ready(true));
	};
	reject(377, 40'000, 27'000, 2'000, 3 * image);
	reject(377, 42'999, 27'000, 20'000, 3 * image);
	reject(377, 120'000, 27'000, 19'999, 3 * image);
	reject(377, 120'000, 66'000, 20'000, 3 * image);
	reject(377, 120'000, 25'999, 20'000, 3 * image);
	reject(31, 120'000, 27'000, 20'000, 3 * image);
	reject(377, 120'000, 27'000, 20'000, scheduler::mixed_upload - 1);
	s.next_frame(false, true);
	assert(!s.costly_frames);
}

static void test_upload_boundaries()
{
	using namespace uwp_graphics;
	using point = scheduler::upload_point;
	using type = scheduler::upload_type;
	constexpr word limit = scheduler::large_upload;
	{
		// Model a costly 64-draw flip followed by a short pass. Only the
		// per-frame totals are known, not the distribution across recordings.
		constexpr word batch = scheduler::mixed_upload;
		auto prepare = [](word draws, word bytes, us texture, bool enabled = true)
		{
			scheduler s;
			s.current.draws = s.current.geometry_draws = draws;
			s.current.texture_us = texture;
			s.uploaded(1, bytes, type::plain);
			s.next_frame(enabled, false);
			s.uploaded(2, scheduler::mixed_upload - 1, type::plain);
			for (word i = 0; i < 31; ++i) s.drew([] { return 1; });
			assert(!s.mixed_candidate());
			s.drew([] { return 1; });
			assert(!s.mixed_candidate());
			s.uploaded(2, 1, type::plain);
			return s;
		};
		assert(!prepare(31, batch, 20'000).mixed_candidate());
		assert(!prepare(384, batch, 20'000).mixed_candidate());
		assert(!prepare(64, batch - 1, 20'000).mixed_candidate());
		assert(!prepare(64, 11'059'200, 19'999).mixed_candidate());
		assert(!prepare(64, batch, 20'000, false).mixed_candidate());
		assert(prepare(32, batch, 20'000).mixed_candidate());
		auto s = prepare(64, 28'143'180, 192'073);
		assert(s.mixed_candidate() && !s.upload_ready(true));
		assert(!s.at_mixed_boundary(2, 31) && !s.at_mixed_boundary(3, 32));
		auto reset = s;
		reset.check_recording(3);
		assert(!reset.mixed_candidate() && !reset.at_mixed_boundary(3, 32));
		auto used = s;
		assert(used.at_label_wait(1'000));
		used.uploaded(3, batch, type::plain);
		for (word i = 0; i < 32; ++i) used.drew([] { return 1; });
		assert(!used.mixed_candidate());
		assert(s.at_mixed_boundary(2, 32));
		assert(s.current.mixed_splits == 1 && s.current.batches == 1 && !s.pending && !s.upload_bytes);
		s.uploaded(3, batch, type::swap);
		for (word i = 0; i < 32; ++i) s.drew([] { return 1; });
		assert(!s.mixed_candidate() && s.at_label_wait(1'000) && s.current.batches == 2);
		s.next_frame(true, false);
		assert(!s.short_stream);
	}
	{
		scheduler transition;
		transition.current.draws = transition.current.geometry_draws = 2;
		transition.next_frame(true, false);
		transition.uploaded(1, limit / 2 - 1, type::plain);
		transition.pending = 96;
		assert(!transition.burst_ready());
		transition.uploaded(1, 1, type::plain);
		transition.pending = 95;
		assert(!transition.burst_ready());
		transition.pending = 96;
		auto ordinary = transition;
		ordinary.previous_draws = 33;
		assert(!ordinary.burst_ready());
		auto reset = transition;
		assert(!reset.at_closed_upload(2, point::after_clause, false, false) && !reset.pending);
		assert(!transition.at_closed_upload(1, point::after_clause, false, true));
		assert(transition.at_closed_upload(1, point::after_clause, false, false));
		assert(transition.current.burst_splits == 1 && transition.current.batches == 1);
		transition.uploaded(2, limit / 2, type::plain);
		transition.pending = 96;
		assert(!transition.burst_ready());
		assert(transition.at_label_wait(1'000));
	}
	{
		scheduler first;
		first.uploaded(3, limit / 2, type::plain);
		first.pending = 255;
		assert(!first.burst_ready());
		first.pending = 256;
		assert(first.burst_ready() && first.upload_ready());
		assert(!first.at_closed_upload(3, point::after_clause, false, true));
		assert(first.at_closed_upload(3, point::after_clause, false, false));
		assert(first.current.burst_splits == 1 && first.current.large_splits == 1);
		assert(!first.at_closed_upload(3, point::after_clause, false, false));
		first.pending = 8;
		assert(!first.at_label_wait(5332) && first.at_label_wait(5333));
		assert(first.current.early_labels == 1 && first.current.batches == 2);
		first.pending = 40;
		assert(!first.at_label_wait(19000));
	}
	scheduler s;
	const auto draw = [&](word count, us start)
	{
		while (count--) s.drew([&] { return start; });
	};
	const auto check = [&]
	{
		const auto& f = s.current;
		assert(f.batches <= 2 && f.batches == f.target_splits + f.mixed_splits + f.large_splits + f.overlapped);
		assert(f.transfer_only_splits + f.clause_upload_splits <= f.large_splits);
		assert(f.transfer_only_splits <= 1 && f.mixed_splits <= 1 && !f.dense_splits);
	};

	// A synthetic distribution of the 77,437,441-byte transition. A
	// target bind can follow guest BEGIN before the first draw is recorded.
	s.next_frame(true, false);
	s.uploaded(1, limit - 1, type::deswizzle);
	assert(!s.at_closed_upload(1, point::before_draw, true, false));
	s.uploaded(1, 1, type::plain);
	assert(!s.at_closed_upload(1, point::after_clause, false, false));
	assert(!s.at_closed_upload(1, point::blit_or_wait, true, false));
	assert(!s.at_closed_upload(1, point::before_draw, true, true));
	assert(s.at_closed_upload(1, point::before_draw, true, false));
	assert(s.current.transfer_only_splits == 1 && s.current.batches == 1);
	check();
	s.uploaded(2, 2 * limit, type::swap);
	assert(!s.at_closed_upload(2, point::before_draw, true, false));
	draw(32, 1);
	assert(!s.at_closed_upload(2, point::before_draw, true, false));
	assert(!s.at_closed_upload(2, point::after_clause, true, false));
	assert(!s.at_closed_upload(2, point::after_clause, false, true));
	assert(s.pending == 32 && s.upload_ready());
	assert(s.at_closed_upload(2, point::after_clause, false, false));
	assert(!s.pending && !s.upload_bytes && s.current.clause_upload_splits == 1);
	s.uploaded(3, 77'437'441 - 3 * limit, type::deswizzle);
	draw(603, 2);
	assert(!s.at_closed_upload(3, point::after_clause, false, false));
	assert(s.current.draws == 635 && s.current.host_upload_bytes == 77'437'441);
	assert(s.current.batches == 2 && s.current.large_splits == 2);
	check();

	// An ordinary flush, a DMA restart or an invalid command recording
	// must never leave byte credit available on the next recording.
	s.next_frame(true, false);
	check();
	for (std::uint64_t next : {0u, 5u})
	{
		s.uploaded(4, limit, type::plain);
		draw(96, 3);
		assert(!s.at_closed_upload(next, point::after_clause, false, false));
		assert(!s.upload_ready(true) && !s.pending && !s.current.batches);
	}
	s.uploaded(6, limit, type::plain);
	s.submitted();
	assert(!s.at_closed_upload(6, point::before_draw, true, false));
	check();

	// An isolated 15 MiB burst should not consume both opportunities
	// on two nearby passes. No prior stream or dense history is required.
	s.next_frame(true, false);
	s.next_frame(true, true);
	assert(!s.previous_stream && !s.dense_frames);
	s.uploaded(7, 15'715'848, type::plain);
	draw(384, 1);
	assert(s.at_mixed_boundary(7, 384));
	draw(96, 5'000);
	assert(!s.at_target_change(9'000));
	draw(1'951, 10'000);
	assert(!s.at_target_change(16'999));
	draw(1, 16'999);
	assert(s.at_target_change(16'999));
	draw(5'740 - 384 - 2'048, 17'000);
	assert(!s.at_target_change(40'000));
	assert(s.current.mixed_splits == 1 && s.current.target_splits == 1);
	check();

	// The same reservation expires by 12 ms. Labels and large
	// transfers remain immediate even while the second hint is held.
	for (unsigned mode = 0; mode < 3; ++mode)
	{
		s.next_frame(true, true);
		s.uploaded(8, limit, type::plain);
		draw(1, 1);
		assert(s.at_closed_upload(8, point::after_clause, false, false));
		draw(96, 2);
		assert(!s.at_target_change(12'001));
		if (!mode) assert(s.at_target_change(12'002));
		else if (mode == 1) assert(s.at_label_wait(1'000));
		else
		{
			s.uploaded(9, limit, type::plain);
			assert(s.at_upload_boundary());
		}
		assert(s.current.batches == 2);
		check();
	}
}

static void test_viewport_depth()
{
	struct { float minDepth = 0.f, maxDepth = 1.f; } viewport;
	const auto restore = [&](float n, float f, bool fp64 = true, bool manual = false, bool interpreter = false)
	{
		return uwp_depth_clip::restore(viewport, n, f, fp64, manual, interpreter);
	};
	const auto window_z = [&](float normalized)
	{
		return viewport.minDepth + normalized * (viewport.maxDepth - viewport.minDepth);
	};

	assert(!restore(0, 1));
	assert(restore(1, 1) && window_z(0) == 1 && window_z(1) == 1);
	assert(!restore(1, 1));
	assert(restore(.75f, 1.f));
	assert(window_z(0) == .75f && window_z(.5f) == .875f && window_z(1) == 1.f);
	// The shader sorted its input range. Reversal is already in the
	// guest position, so its window-space value must round trip.
	assert(!restore(1.f, .75f) && window_z(.25f) == .8125f);
	for (const float w : {.5f, 1.f, 8.f, 256.f})
	{
		const float clip_z = .9375f * w;
		const float normalized = (clip_z - .75f * w) / (.25f * w);
		assert(window_z(normalized) == clip_z / w);
	}
	// Same guest bounds, different pipeline. Restore the unit viewport
	// when the program itself already supplies the output range.
	assert(restore(.75f, 1.f, true, true) && window_z(.25f) == .25f);
	assert(restore(.75f, 1.f));
	assert(restore(.75f, 1.f, true, false, true) && window_z(0) == 0);
	assert(!restore(.75f, 1.f, false));
	constexpr float nan = std::numeric_limits<float>::quiet_NaN();
	assert(!restore(-1, 1) && !restore(0, 10) && !restore(nan, 1) && !restore(0, nan));
	assert(!restore(0, std::numeric_limits<float>::infinity()));
}

static void test_cube_directions()
{
	std::array<unsigned, 2> counts{};
	uwp_graphics::check_cube(counts, true, 64, 64, 6, 0, ~0u, 7, 0, ~0u, 7);
	uwp_graphics::check_cube(counts, true, 64, 64, 12, 6, 6, 7, 2, 5, 5);
	assert(!counts[0] && !counts[1]);
	uwp_graphics::check_cube(counts, true, 64, 64, 6, 1, ~0u, 7, 1, ~0u, 7);
	uwp_graphics::check_cube(counts, true, 64, 32, 6, 0, 6, 7, 0, 3, 7);
	uwp_graphics::check_cube(counts, false, 64, 64, 6, 0, 6, 7, 0, 7, 7);
	assert(counts[0] == 3 && counts[1] == 2);
	struct scale3 { float width, height, depth; };
	uwp_rsx::reflection_sampling r;
	for (const auto serial : {"BCUS98119", "BCES00609", "NPUA80480"})
	{
		r.begin(serial, true, 100);
		assert(!r.enabled && r.sky_enabled && !r.hud.enabled);
		assert(!r.copy_color(true, 1, 1, 4, 0, 0, 1280, 720));
		for (unsigned i = 0; i < 4; ++i)
		{
			// Normalized, unnormalized, absent pitch, packed pitch mismatch.
			scale3 s = i == 2 ? scale3{1,0,0} : i == 3 ? scale3{2,1,1} : scale3{1,1,1};
			r.cube_direction(s, i == 1, 256, 256);
			for (unsigned face = 0; face < 6; ++face)
			{
				std::array<float, 3> direction{.625f, .75f, -.875f};
				direction[face / 2] = face % 2 ? -1.f : 1.f;
				const std::array<float, 3> sampled{direction[0] * s.width, direction[1] * s.height, direction[2] * s.depth};
				assert(sampled == direction);
			}
		}
		r.cube_binding(true);
		r.cube_binding(false);
		r.cube_binding(true);
		assert((r.take_sky() == std::array<std::uint32_t, 4>{4,3,1,2}));
		assert((r.take_sky() == std::array<std::uint32_t, 4>{}));
	}
	for (const auto serial : {"BCUS98125", "BCUS98372", "BCUS98362", "NPUA70046", ""})
	{
		r.begin(serial, true, 100);
		assert(!r.sky_enabled);
		scale3 s{1,1,1};
		r.cube_direction(s, true, 256, 256);
		assert(s.width == 1.f / 256 && s.height == 1.f / 256 && s.depth == 1.f);
		r.cube_binding(false);
		assert((r.take_sky() == std::array<std::uint32_t, 4>{}));
	}
	r.begin("BCUS98148", true, 100);
	scale3 s{1,0,0};
	r.cube_direction(s, true, 256, 256);
	assert(r.enabled && !r.sky_enabled && r.cubes == 1 && r.unnormalized == 1);
	assert(s.width == 1.f && s.height == 1.f && s.depth == 1.f);
}

static void test_arena_target()
{
	using uwp_graphics::scheduler;
	for (bool mk9 : {false, true})
	for (unsigned elapsed : {17'999u, 18'000u, 34'000u, 34'001u})
	for (unsigned idle : {0u, elapsed / 5, elapsed / 5 + 1})
	for (unsigned draws : {191u, 192u, 325u, 512u, 513u})
	for (unsigned skip : {0u, 1u})
	{
		scheduler s;
		s.mk9 = mk9;
		s.observe_submission(1, 0);
		for (unsigned i = 1; i <= 2; ++i)
		{
			s.current.draws = s.current.geometry_draws = draws;
			s.current.skipped_draws = skip;
			s.observe_submission(1 + i * elapsed, i * idle);
			s.next_frame(true, false);
			if (i == 1) assert(!s.active());
		}
		const bool ready = mk9 && elapsed >= 18'000 && elapsed <= 34'000 &&
			idle <= elapsed / 5 && draws >= 192 && draws <= 512 && !skip;
		assert(s.active() == ready);
		for (unsigned i = 0; i < 95; ++i) s.drew([]{ return 100u; });
		assert(!s.at_target_change(2600));
		s.drew([]{ return 101u; });
		assert(!s.at_target_change(2599));
		auto stream = s;
		stream.current.host_upload_bytes = scheduler::stream_bytes;
		assert(!stream.at_target_change(2600));
		auto blocked = s;
		blocked.current.skipped_draws = 1;
		assert(!blocked.at_target_change(2600));
		assert(s.at_target_change(2600) == ready);
		assert(s.current.target_splits == unsigned(ready) && !s.active());
		s.next_frame(false, true);
		assert(!s.active() && !s.arena_pressure);
	}
}

static void test_arena_overlap()
{
	using uwp_graphics::scheduler;
	for (bool mk9 : {false, true})
	for (unsigned idle : {7'000u, 8'000u, 8'001u})
	for (unsigned setup : {8'332u, 8'333u})
	for (unsigned draws : {255u, 256u, 332u, 512u, 513u})
	for (unsigned misses : {0u, 6u, 7u})
	for (unsigned upload : {0u, 4u})
	for (unsigned fresh : {0u, 1u})
	{
		scheduler s;
		s.mk9 = mk9;
		s.observe_submission(1, 0);
		for (unsigned i = 1; i <= 2; ++i)
		{
			s.current.draws = s.current.geometry_draws = draws;
			s.current.setup_us = setup;
			s.current.host_upload_bytes = upload;
			s.current.pipeline_requests = fresh;
			s.current.skipped_draws = misses;
			s.observe_submission(1 + i * 24'000, i * idle);
			s.next_frame(true, false);
			if (i == 1) assert(!s.active());
		}
		const bool ready = mk9 && idle <= 8'000 && setup >= 8'333 && draws >= 256 && draws <= 512 &&
			misses <= 6 && !upload && !fresh;
		assert(s.active() == ready);
		if (!ready) continue;
		s.current.skipped_draws = misses;
		for (unsigned i = 0; i < 96; ++i) s.drew([]{ return 100u; });
		for (unsigned i = 0; i < 6; ++i)
		{
			auto blocked = s;
			switch (i)
			{
			case 0: blocked.current.skipped_draws = 7; break;
			case 1: blocked.current.host_upload_bytes = 1; break;
			case 2: blocked.current.pipeline_requests = 1; break;
			case 3: blocked.current.queries[0] = 1; break;
			case 4: blocked.query_pressure = true; break;
			case 5: blocked.lead_frames = 1; break;
			}
			assert(!blocked.at_target_change(2'600));
		}
		assert(s.at_target_change(2'600));
		assert(!s.arena_tail() && !s.active());
		s.next_frame(false, false);
		assert(!s.active() && !s.arena_overlap);
	}
}

static void test_arena_tail()
{
	using uwp_graphics::scheduler;
	const auto draw = [](scheduler& s, unsigned count, unsigned time)
	{
		for (unsigned i = 0; i < count; ++i)
		{
			s.drew([=]{ return time; });
			++s.current.geometry_draws;
		}
	};
	const auto prepare = [&](unsigned setup, unsigned lead, unsigned draws = 420)
	{
		scheduler s;
		s.mk9 = true;
		s.observe_submission(1, 0);
		for (unsigned i = 1; i <= 2; ++i)
		{
			s.current.draws = s.current.geometry_draws = draws;
			s.current.setup_us = setup;
			s.observe_submission(1 + i * 22'000, i * 2'000);
			s.next_frame(true, false);
		}
		draw(s, lead, 100);
		assert(s.at_target_change(2'600));
		return s;
	};
	assert(!prepare(9'999, 120).active());
	assert(!prepare(12'000, 211).active());
	assert(!prepare(12'000, 120, 335).active());
	auto s = prepare(14'640, 120);
	assert(s.active() && s.arena_tail());
	draw(s, 159, 3'000);
	assert(!s.at_target_change(7'000)); // 279 draws
	draw(s, 1, 6'500);
	assert(!s.at_target_change(6'999));
	for (unsigned k = 0; k < 9; ++k)
	{
		auto blocked = s;
		switch (k)
		{
		case 0: blocked.current.host_upload_bytes = 4; break;
		case 1: blocked.current.skipped_draws = 1; break;
		case 2: blocked.current.queries[0] = 1; break;
		case 3: blocked.current.dense_splits = 1; break;
		case 4: blocked.lead_frames = 1; break;
		case 5: blocked.query_pressure = true; break;
		case 6: blocked.pending = 127; break;
		case 7: blocked.current.geometry_draws = 369; break;
		case 8: blocked.current.target_splits = 0; break;
		}
		assert(!blocked.at_target_change(7'000));
	}
	auto label = s;
	assert(label.at_label_wait(1'000) && !label.at_target_change(7'000));
	assert(s.at_target_change(7'000) && !s.active());
	assert(s.current.target_splits == 2 && s.current.batches == 2);
	draw(s, 144, 8'000);
	assert(!s.at_target_change(15'000));
	s.next_frame(false, false);
	assert(!s.arena_lead && !s.arena_setup && !s.active());
}

static void test_fight_feedback()
{
	using namespace uwp_graphics;
	frame g{};
	g.geometry_draws = g.draws = 320;
	g.skipped_draws = 12;
	for (unsigned gate = 0; gate < 11; ++gate)
	{
		auto trial = g;
		us dt = 20'000, fence = 3'000;
		switch (gate)
		{
		case 0: dt = 17'999; break;
		case 1: dt = 34'001; break;
		case 2: fence = 2'999; break;
		case 3: fence = dt + 1; break;
		case 4: trial.geometry_draws = 191; break;
		case 5: trial.geometry_draws = 769; break;
		case 6: trial.host_upload_bytes = 1; break;
		case 7: trial.pipeline_requests = 1; break;
		case 8: trial.queries[0] = 1; break;
		case 9: trial.skipped_draws = 41; break;
		}
		fight_feedback hint;
		hint.delivered(dt, fence, 1, trial);
		assert(!hint.take(20'000));
		hint.delivered(dt, fence, 20'001, trial);
		assert(hint.take(40'000) == (gate == 10));
		assert(!hint.take(40'001));
		hint.delivered(dt, fence, 40'001, trial);
		assert(!hint.take(106'670));
	}

	scheduler s;
	s.mk9 = true;
	s.observe_submission(1, 0);
	arena_feedback.delivered(20'000, 4'000, 1, g);
	arena_feedback.delivered(20'000, 4'000, 20'001, g);
	s.current = g;
	s.observe_submission(20'001, 7'000);
	s.next_frame(true, false);
	assert(s.fence_ready() && s.current.feedback_armed);
	for (int i = 0; i < 80; ++i)
	{
		s.drew([]{ return 100u; });
		++s.current.geometry_draws;
	}
	assert(!s.at_target_change(1'899));
	for (unsigned i = 0; i < 12; ++i)
	{
		auto b = s;
		switch (i)
		{
		case 0: b.mk9 = false; break;
		case 1: b.pending = 79; break;
		case 2: b.current.skipped_draws = 41; break;
		case 3: b.current.pipeline_requests = 1; break;
		case 4: b.current.queries[0] = 1; break;
		case 5: b.current.host_upload_bytes = 1; break;
		case 6: b.query_pressure = true; break;
		case 7: b.current.dense_splits = 1; break;
		case 8: b.lead_frames = 1; break;
		case 9: b.current.geometry_draws = 241; break;
		case 10: b.previous_stream = true; break;
		case 11: b.upload_bytes = 1; break;
		}
		assert(!b.at_target_change(5'000));
	}
	assert(s.at_target_change(1'900));
	assert(s.current.feedback_sent && !s.active() && s.current.batches == 1);
	s.next_frame(false, false);
	assert(!s.current.feedback_armed && !s.current.feedback_sent && !s.active());
	arena_feedback.delivered(0, 0, 0, {});
}

static void test_uniform_inputs()
{
	using namespace uwp_uniform;
	struct descriptor { wide resourceId = 12, offset = 768, range = 6144; };
	descriptor view{};
	inputs cache;
	wide offset = 0;
	std::array<std::uint8_t, 768> payload{};
	for (unsigned i = 0; i < payload.size(); ++i) payload[i] = i * 29;
	assert(texture_span(0).bytes == 0);
	for (unsigned mask = 1; mask < 65536; ++mask)
	{
		const auto span = texture_span(static_cast<std::uint16_t>(mask));
		unsigned start = 0, end = 16;
		while (!(mask & (1u << start))) ++start;
		while (!(mask & (1u << (end - 1)))) --end;
		assert(span.start == start * 48 && span.bytes == (end - start) * 48);
		auto& last = cache.bucket(span);
		last.remember(1, view, payload.data(), span, 768);
		assert(last.find(1, 12, view, payload.data(), span, offset) && offset == 768);
		auto different = payload;
		different[span.start + span.bytes - 1] ^= 1;
		assert(!last.find(1, 12, view, different.data(), span, offset));
		if (start)
		{
			different = payload;
			different[span.start - 1] ^= 1;
			assert(last.find(1, 12, view, different.data(), span, offset));
		}
	}
	auto& tex = cache.bucket(texture_span(5));
	const auto region5 = texture_span(5);
	tex.remember(1, view, payload.data(), region5, 0);
	payload[48] ^= 1;
	assert(!tex.find(1, 12, view, payload.data(), region5, offset)); // intervening slot
	payload[48] ^= 1;
	assert(!tex.find(1, 12, view, payload.data(), texture_span(1), offset));
	assert(!tex.find(2, 12, view, payload.data(), region5, offset));
	assert(!tex.find(1, 13, view, payload.data(), region5, offset));
	assert(!tex.find(1, 12, descriptor{13,768,6144}, payload.data(), region5, offset));
	assert(!tex.find(1, 12, descriptor{12,0,6144}, payload.data(), region5, offset));
	assert(!tex.find(1, 12, descriptor{12,768,768}, payload.data(), region5, offset));
	assert(tex.find(1, 12, view, payload.data(), region5, offset) && offset == 0);
	for (auto invalid : {region{0, 0}, region{740, 48}, region{769, 0}})
	{
		tex.remember(1, view, payload.data(), invalid, 0);
		assert(!tex.find(1, 12, view, payload.data(), invalid, offset));
	}
	tex.remember(1, view, payload.data(), region5, 5377);
	assert(!tex.find(1, 12, view, payload.data(), region5, offset));
	tex.remember(0, view, payload.data(), region5, 0);
	assert(!tex.find(0, 12, view, payload.data(), region5, offset));
	std::array<std::uint8_t, 32> state{};
	auto& first = cache.context(state);
	first.remember(1, view, state.data(), {0,32}, 32);
	assert(first.find(1, 12, view, state.data(), {0,32}, offset) && offset == 32);
	for (unsigned i = 0; i < 32; ++i)
	{
		state[i] ^= 0x80;
		assert(!first.find(1, 12, view, state.data(), {0,32}, offset));
		state[i] ^= 0x80;
	}
	// At least two distinct byte strings will alias one of 16 slots.
	// Neither a hash collision nor an offset from an earlier recording
	// can stand in for exact state, even on a reused descriptor handle.
	std::array<bool, 16> occupied{};
	bool clash = false;
	for (unsigned i = 1; i <= 17; ++i)
	{
		state[8] = static_cast<std::uint8_t>(i);
		auto& slot = cache.context(state);
		const auto ix = &slot - cache.contexts.data();
		clash |= occupied[ix];
		occupied[ix] = true;
		assert(!slot.find(1, 12, view, state.data(), {0,32}, offset));
		slot.remember(1, view, state.data(), {0,32}, 32 * i);
		assert(slot.find(1, 12, view, state.data(), {0,32}, offset) && offset == 32 * i);
		assert(!slot.find(2, 12, view, state.data(), {0,32}, offset));
		assert(!slot.find(1, 13, view, state.data(), {0,32}, offset));
		assert(!slot.find(1, 12, descriptor{13,768,6144}, state.data(), {0,32}, offset));
		assert(!slot.find(1, 12, descriptor{12,0,6144}, state.data(), {0,32}, offset));
		assert(!slot.find(1, 12, descriptor{12,768,3072}, state.data(), {0,32}, offset));
	}
	assert(clash);
	// Vary alpha and ROP between four materials. Compare every returned
	// offset against the simulated backing store before reusing it.
	unsigned context_writes = 0;
	for (unsigned recording = 2; recording < 66; ++recording)
	{
		std::array<std::uint8_t, 6144> gpu{};
		wide pos = 0;
		for (unsigned i = 0; i < 128; ++i)
		{
			const std::array<word, 8> input{0x3f800000, 0, (i & 1) << 4,
				(i & 2) ? 0x3f000000u : 0u, 0, 0x3f800000, 0, 0};
			state = std::bit_cast<decltype(state)>(input);
			auto& slot = cache.context(state);
			if (!slot.find(recording, 12, view, state.data(), {0,32}, offset))
			{
				offset = pos;
				std::memcpy(gpu.data() + pos, state.data(), state.size());
				slot.remember(recording, view, state.data(), {0,32}, pos);
				pos += 32;
				++context_writes;
			}
			assert(offset <= gpu.size() - 32 && !std::memcmp(gpu.data() + offset, state.data(), state.size()));
		}
	}
	std::printf("Fragment context writes %u / 8192, identical data\n", context_writes);
	assert(context_writes < 4096);

	// Draw two materials with identical slot counts, including a change
	// in the last referenced byte. Compare against a one-entry control
	// and verify every reuse after the simulated buffer rolls over.
	unsigned paired_writes = 0, single_writes = 0;
	record<768> single;
	for (unsigned recording = 66; recording < 130; ++recording)
	{
		std::array<std::uint8_t, 6144> gpu{};
		descriptor window{recording, 0, 6144};
		const auto part = texture_span(0x8004);
		auto& pair = cache.bucket(part);
		for (unsigned i = 0; i < 128; ++i)
		{
			if (i == 64) { window.offset += window.range; gpu.fill(0); }
			payload.back() = i & 1;
			if (!single.find(recording, recording, window, payload.data(), part, offset))
			{
				single.remember(recording, window, payload.data(), part, 0);
				++single_writes;
			}
			if (!pair.find(recording, recording, window, payload.data(), part, offset))
			{
				offset = 768 * (i & 1);
				std::memcpy(gpu.data() + offset + part.start, payload.data() + part.start, part.bytes);
				pair.remember(recording, window, payload.data(), part, offset);
				++paired_writes;
			}
			assert(offset <= gpu.size() - 768 &&
				!std::memcmp(gpu.data() + offset + part.start, payload.data() + part.start, part.bytes));
			assert(!pair.find(recording, recording + 1, window, payload.data(), part, offset));
			assert(!pair.find(recording + 1, recording, window, payload.data(), part, offset));
		}
	}
	assert(single_writes == 8192 && paired_writes == 256);
	std::printf("Alternating materials %u -> %u writes, identical referenced data\n", single_writes, paired_writes);

	// Alternate four masked programs. Recreate the backing buffer every
	// recording, mutate a referenced parameter every 13th draw and verify
	// the exact bytes at the resulting GPU address against a fresh upload.
	unsigned writes = 0;
	for (unsigned recording = 2; recording < 66; ++recording)
	{
		std::array<std::uint8_t, 6144> gpu{};
		descriptor window{recording, 0, 6144};
		wide pos = 0;
		for (unsigned i = 0; i < 256; ++i)
		{
			if (i % 13 == 0) payload[8] ^= 1;
			const auto part = texture_span((1u << (1 + i % 4)) - 1);
			auto& last = cache.bucket(part);
			if (!last.find(recording, recording, window, payload.data(), part, offset))
			{
				if (pos == window.range) { window.offset += window.range; pos = 0; gpu.fill(0); }
				offset = pos;
				std::memcpy(gpu.data() + pos, payload.data(), part.bytes);
				last.remember(recording, window, payload.data(), part, pos);
				pos += 768;
				++writes;
			}
			assert(offset <= gpu.size() - 768 && !std::memcmp(gpu.data() + offset, payload.data(), part.bytes));
		}
	}
	assert(writes < 8192);
	std::printf("Fragment parameter writes %u / 16384, identical referenced data\n", writes);
}

static void test_compact_fight_hints()
{
	using namespace uwp_graphics;
	arena_feedback.delivered(0, 0, 0, {});
	frame g{};
	g.draws = g.geometry_draws = 225;
	g.setup_us = 10'450;
	scheduler s;
	s.mk9 = true;
	s.observe_submission(1, 0);
	for (unsigned i = 1; i <= 2; ++i)
	{
		s.current = g;
		arena_feedback.delivered(22'000, 4'000, 1 + (i - 1) * 22'000, g);
		s.observe_submission(1 + i * 22'000, i * 5'000);
		s.next_frame(true, false);
		assert(s.compact_setup == i);
		if (i == 1) assert(!s.active());
	}
	auto draw = [&](unsigned count, unsigned time)
	{
		for (unsigned i = 0; i < count; ++i)
		{
			s.drew([=]{ return time; });
			++s.current.geometry_draws;
		}
	};
	draw(64, 100);
	auto no_hint = s;
	no_hint.fence_lead = false;
	assert(!no_hint.at_target_change(1900));
	assert(s.at_target_change(1900) && s.current.feedback_sent && s.arena_tail());
	draw(85, 2400);
	assert(!s.at_target_change(6500));
	draw(1, 5300);
	assert(!s.at_target_change(5399));
	auto reject = [&](auto block)
	{
		auto copy = s;
		block(copy);
		assert(!copy.at_target_change(5400));
	};
	reject([](scheduler& t){ t.current.skipped_draws = 1; });
	reject([](scheduler& t){ t.current.host_upload_bytes = 1; });
	reject([](scheduler& t){ t.current.pipeline_requests = 1; });
	reject([](scheduler& t){ t.current.queries[0] = 1; });
	reject([](scheduler& t){ t.pending = 74; });
	reject([](scheduler& t){ t.current.geometry_draws = 198; });
	reject([](scheduler& t){ t.mk9 = false; });
	assert(s.at_target_change(5400) && s.current.feedback_tail);
	assert(s.current.batches == 2 && !s.active());
	s.next_frame(false, false);
	assert(!s.compact_setup);
	arena_feedback.delivered(0, 0, 0, {});
}

static void test_combined_fight_hints()
{
	using namespace uwp_graphics;
	for (unsigned n : {95u, 96u, 119u})
	{
		scheduler s;
		s.mk9 = true;
		s.previous_draws = 360;
		s.arena_setup = s.arena_pressure = 2;
		s.fence_lead = true;
		auto draw = [&](unsigned count, unsigned time)
		{
			for (unsigned i = 0; i < count; ++i)
			{
				s.drew([=]{ return time; });
				++s.current.geometry_draws;
			}
		};
		draw(n, 100);
		assert(s.at_target_change(2000) && s.current.feedback_sent);
		if (n < 96) { assert(!s.arena_tail()); continue; }
		assert(s.arena_tail());
		draw(250 - n, 2400);
		auto pending = s;
		pending.current.pipeline_requests = 1;
		assert(!pending.at_target_change(6500));
		auto upload = s;
		upload.upload_bytes = 100;
		assert(!upload.at_target_change(6500));
		assert(!s.at_target_change(6399));
		assert(s.at_target_change(6400) && s.current.feedback_tail);
		assert(s.current.batches == 2 && !s.active());
	}
}

int main()
{
	test_compact_fight_hints();
	test_combined_fight_hints();
	test_uniform_inputs();
	test_fight_feedback();
	test_arena_target();
	test_arena_overlap();
	test_arena_tail();
	test_cube_cache();
	test_cube_directions();
	test_viewport_depth();
	{
		using scheduler = uwp_graphics::scheduler;
		scheduler s;
		const auto copy = scheduler::upload_type::plain;
		const auto point = scheduler::upload_point::before_draw;
		s.observe_submission(1000, 0);
		s.current.draws = 1100;
		s.uploaded(1, 7372800, copy);
		assert(!s.upload_ready(true));
		s.observe_submission(317750, 0);
		s.next_frame(true, false);
		s.uploaded(2, 3686400, copy);
		assert(s.stream_ready() && s.upload_ready(true) && !s.upload_ready());
		assert(!s.at_closed_upload(2, point, true, true));
		assert(s.at_closed_upload(2, point, true, false));
		assert(s.current.stream_splits == 1 && s.current.transfer_only_splits == 1);
		s.uploaded(3, 3686400, copy);
		assert(!s.stream_ready());
		s.current.draws = 1200;
		s.observe_submission(590000, 100);
		s.next_frame(true, false);
		s.uploaded(4, 3686400, copy);
		assert(!s.at_closed_upload(5, point, true, false) && !s.stream_ready());
		s.observe_submission(1100000, 200);
		assert(!s.stream_frames);
		s.next_frame(false, true);
		assert(!s.active() && !s.stream_ready());
	}
	test_visibility_reports();
	test_stage_timing();
	test_costly_stream();
	test_upload_boundaries();
	test_sampler_checks();
	test_spu_images();
	test_lbp2_mlaa_alternates();
	test_transform_updates();
	test_input_trace();
	test_hud_streams();
	test_texture_protection();
	test_pipeline_burst();
	test_pipeline_store();
	test_scene_queue();
	test_persistent_scene();
	test_busy_scenes();
	test_target_after_dense_split();
	test_sustained_geometry();
	test_sample_pairs();
	test_color_rebind();
	using namespace uwp_graphics;

	// Half-sample offsets would be truncated by a blit. Leave those,
	// real hardware MSAA and scaled renderers on their original paths.
	uwp_rsx::reflection_sampling glass;
	glass.begin("BCUS98148", true, 100);
	assert(glass.copy_color(true, 1, 1, 4, 0, 0, 1280, 720));
	assert(!glass.copy_color(false, 1, 1, 4, 0, 0, 1280, 720));
	assert(glass.copy_color(false, 1, 2, 4, 0, 1, 2560, 719));
	assert(glass.copy_color(false, 1, 4, 4, 2, 4, 2560, 1440));
	assert(!glass.copy_color(true, 1, 4, 4, 1, 0, 2560, 1440));
	assert(!glass.copy_color(false, 1, 4, 4, 0, 0, 2560, 719));
	assert(!glass.copy_color(true, 1, 4, 4, 0, 0, 4096, 4096));
	assert(!glass.copy_color(true, 4, 4, 4, 0, 0, 1280, 720));
	glass.begin("BCUS98148", true, 150);
	assert(!glass.enabled);
	glass.begin("BCUS98148", false, 100);
	assert(!glass.enabled);
	glass.begin("BCUS98148", true, 100);
	++glass.feedback;
	glass.begin("BCUS98372", true, 100);
	assert(!glass.enabled && !glass.feedback);
	assert(!glass.copy_color(true, 1, 1, 4, 0, 0, 1280, 720));

	assert(!glass.direct_grid(false, 2, 0, 0, 2560, 720, 1280, 720));
	glass.begin("BCUS98148", true, 100);
	assert(glass.direct_grid(false, 2, 0, 0, 2560, 720, 1280, 720));
	assert(glass.direct_grid(false, 4, 0, 0, 2560, 1440, 1280, 720));
	assert(!glass.direct_grid(true, 4, 0, 0, 2560, 1440, 1280, 720));
	assert(!glass.direct_grid(false, 4, 0, 2, 2560, 1440, 1280, 720));
	assert(!glass.direct_grid(false, 2, 0, 0, 1280, 720, 1280, 720));

	// Compare single-fetch coordinates against explicitly duplicated texels
	// for both edge clamp and repeat, including negative coordinates.
	for (bool repeat : {false, true})
	{
		auto sample = [&](double p, int copies)
		{
			auto pixel = [&](int i)
			{
				const int n = copies * 7;
				const int k = (repeat ? (i % n + n) % n : std::clamp(i, 0, n - 1)) / copies;
				return (k * k + 7 * k) % 11;
			};
			const double x = copies * p - 0.5;
			const int i = static_cast<int>(std::floor(x));
			return pixel(i) + (x - i) * (pixel(i + 1) - pixel(i));
		};
		for (int k = -2048; k <= 4096; ++k)
		{
			const double p = k / 256.;
			const double f = 2 * (p - std::floor(p));
			const double corrected = std::floor(p) + std::min(f, .5) + std::max(f - 1.5, 0.);
			assert(std::abs(sample(corrected, 1) - sample(p, 2)) < 1.e-9);
		}
	}

	using uwp_rsx::tile_banks;
	static_assert(tile_banks(131072, 0, 512 * 64).length == 65536);
	static_assert(tile_banks(131072, 32768, 65536).offset == 0);
	static_assert(tile_banks(131072, 32768, 65536).length == 131072);
	static_assert(tile_banks(131072, 98304, 65536).length == 65536);
	static_assert(tile_banks(131072, 131072, 64).length == 0);
	static_assert(tile_banks(1u << 26, 0, 768 * 5120).length == 768 * 5120);
	using uwp_rsx::tile_window;
	assert(tile_window(64u << 20, 0, 4u << 20, true) == (4u << 20));
	assert(tile_window(1u << 20, 65536, 983040, true) == 983040);
	assert(!tile_window(1u << 20, 65536, 983041, true));
	assert(!tile_window(1u << 20, 0xffff0000u, 131072, true));
	assert(!tile_window(1u << 20, 0, 65536, false));
	assert(!tile_window(1u << 20, 0, 0, true));

	uwp_rsx::upload_plan texture;
	constexpr auto base = 16u << 20;
	constexpr auto fallback = 4 * base + 256;
	texture.add(0, 0, base, base);
	assert(texture.bytes(fallback) == 2 * base);
	texture.add(0, 1, base / 4, base / 4);
	assert(texture.bytes(fallback) == 40u << 20);
	texture.add(0, 2, 129, 128);
	assert(texture.bytes(fallback) == (40u << 20) + 384);
	assert(texture.bytes(1024) == 1024);
	texture.add(1, 0, base, base);
	assert(texture.bytes(fallback) == fallback);
	texture = {};
	texture.add(0, 0, 32768, 1024);
	assert(texture.bytes(fallback) == 65536);
	texture.add(0, 2, 123, 123);
	assert(texture.bytes(fallback) == fallback);
	texture = {};
	texture.add(0, 0, 512, 1024);
	assert(texture.bytes(fallback) == fallback);

	uwp_rsx::blit_batch uploads;
	uploads.begin("BCUS98372");
	assert(!uploads.record(2048, 1024, 4, true));
	assert(!uploads.record(2048, 1024, 4, false));
	assert(uploads.record(32, 1, 4, true));
	uploads.submitted();
	assert(!uploads.bytes && uploads.splits == 1);
	assert(!uploads.record(1024, 1024, 4, true));
	uploads.submitted();
	assert(!uploads.record(2048, 1024, 4, true));
	uploads.begin("BCUS98148");
	assert(uploads.enabled && !uploads.bytes && !uploads.splits);
	assert(!uploads.record(2048, 1024, 4, true));
	assert(!uploads.record(2048, 1024, 4, false));
	assert(uploads.record(1, 1, 4, true));
	uploads.submitted();
	assert(!uploads.bytes && uploads.splits == 1);
	assert(!uploads.record(2048, 1024, 4, true));
	uploads.submitted();
	assert(!uploads.record(2048, 1024, 4, true));
	uploads.begin("BCUS98245");
	assert(!uploads.bytes && !uploads.splits && !uploads.record(4096, 4096, 4, true));

	{
		uwp_rsx::activity first(uwp_rsx::dma_waits);
		assert(uwp_rsx::dma_waits.load() == 1);
		uwp_rsx::activity other(uwp_rsx::dma_waits);
		assert(uwp_rsx::dma_waits.load() == 2);
	}
	assert(uwp_rsx::dma_waits.load() == 0);

	constexpr int timeout = 2;
	unsigned calls = 0, reports = 0, copies = 0;
	auto run_dma = [&](int result, unsigned delay)
	{
		calls = reports = 0;
		const int status = uwp_rsx::await_dma(timeout,
			[&] { return ++calls <= delay ? timeout : result; },
			[&](unsigned n, int) { assert(n == calls); ++reports; });
		if (!status) ++copies;
		return status;
	};
	assert(run_dma(0, 0) == 0 && calls == 1 && !reports && copies == 1);
	assert(run_dma(0, 1) == 0 && calls == 2 && reports == 2 && copies == 2);
	assert(run_dma(-4, 0) == -4 && calls == 1 && copies == 2);
	assert(run_dma(-4, 1) == -4 && calls == 2 && copies == 2);
	assert(run_dma(0, 20) == timeout && calls == uwp_rsx::dma_attempts && copies == 2);

	struct overlay { word type_index; std::atomic<bool> visible; word status_flags; };
	overlay message{3, false, 0}, cursor{7, false, 0}, dialog{9, false, 0};
	std::vector<overlay*> views;
	const auto composite = [&] { return needs_compositor(views, 3, 7, 1u); };
	assert(!composite());
	views = {&message, &cursor};
	assert(!composite());
	for (auto* item : views)
	{
		item->visible = true;
		assert(composite());
		item->visible = false;
		item->status_flags = 1;
		assert(composite());
		item->status_flags = 0;
		assert(!composite());
	}
	views.push_back(&dialog);
	assert(composite());
	for (unsigned flags = 0; flags < 64; ++flags)
		assert(copy_under_overlay(flags, true, false, false, true) == (flags == 4));
	static_assert(!copy_under_overlay(4, false, false, false, true));
	static_assert(!copy_under_overlay(4, true, true, false, true));
	static_assert(!copy_under_overlay(4, true, false, true, true));
	static_assert(!copy_under_overlay(4, true, false, false, false));
	static_assert(direct_copy(true, true, false, 1280, 720, 1280, 720, 0, 0, 1280, 720));
	static_assert(direct_copy(true, true, false, 1920, 1080, 1920, 1080, 0, 0, 1920, 1080));
	static_assert(!direct_copy(false, true, false, 1280, 720, 1280, 720, 0, 0, 1280, 720));
	static_assert(!direct_copy(true, false, false, 1280, 720, 1280, 720, 0, 0, 1280, 720));
	static_assert(!direct_copy(true, true, true, 1280, 720, 1280, 720, 0, 0, 1280, 720));
	static_assert(!direct_copy(true, true, false, 1280, 720, 1920, 1080, 0, 0, 1920, 1080));
	static_assert(!direct_copy(true, true, false, 1280, 720, 1280, 720, 1, 0, 1280, 720));
	static_assert(!direct_copy(true, true, false, 1280, 720, 1280, 720, 0, 0, 1280, 719));
	static_assert(!direct_copy(true, true, false, 0, 0, 0, 0, 0, 0, 0, 0));

	// Include an unaligned start, a non-vector tail and every byte value.
	for (const unsigned count : {0u, 1u, 7u, 257u, 1280u * 720u, 1920u * 1080u})
	{
		std::vector<std::uint8_t> src(4 * count + 2), dst(src.size(), 0x67);
		for (unsigned i = 0; i < 4 * count; ++i) src[i + 1] = (i * 31 + i / 4) % 256;
		copy_rgba_as_bgra(dst.data() + 1, src.data() + 1, count);
		assert(dst.front() == 0x67 && dst.back() == 0x67);
		for (unsigned i = 1; i <= 4 * count; i += 4)
		{
			assert(dst[i] == src[i + 2] && dst[i + 1] == src[i + 1]);
			assert(dst[i + 2] == src[i] && dst[i + 3] == src[i + 3]);
		}
	}
	scheduler s;
	unsigned reads = 0;
	auto draw = [&](unsigned count, us then)
	{
		while (count--) s.drew([&] { ++reads; return then; });
	};
	draw(500, 0);
	assert(!s.at_target_change(20'000) && reads == 0 && s.current.draws == 500);
	s.next_frame(false, true);
	assert(!s.active() && !s.current.draws);
	s.next_frame(true, true);
	draw(95, 1);
	assert(!s.at_target_change(10'000));
	s.submitted(); // existing mid-frame submission consumed all 95
	draw(96, 20'001);
	assert(!s.at_target_change(20'000) && !s.at_target_change(24'000));
	assert(s.at_target_change(24'001) && !s.at_target_change(28'002));
	draw(200, 25'000);
	assert(s.at_target_change(31'000));
	draw(200, 32'000);
	assert(!s.at_target_change(42'000) && reads == 3 && s.current.batches == 2);
	assert(!s.at_label_wait(10'000));
	s.current.direct = true;
	for (unsigned i = 1; i <= 8; ++i)
	{
		s.next_frame(true, false);
		assert(s.active() == (i < 8) && !s.current.batches && !s.current.direct && !s.pending);
	}
	draw(31, 0);
	assert(!s.at_label_wait(1000));
	draw(1, 0);
	assert(!s.at_label_wait(999) && s.at_label_wait(1000));
	assert(s.current.overlapped && s.current.batches == 1 && !s.pending && reads == 3);
	draw(500, 0);
	assert(!s.at_label_wait(90'000));
	s.next_frame(true, true);
	draw(99, 1);
	assert(s.at_label_wait(1500));
	draw(96, 2);
	assert(s.at_target_change(4002) && s.current.batches == 2);

	// A small batch is eligible only after a prolonged non-flip wait;
	// never submit an empty batch or exceed the existing per-frame cap.
	s.next_frame(true, false);
	assert(!s.at_label_wait(90'000));
	draw(1, 0);
	assert(!s.at_label_wait(14'999));
	assert(s.at_label_wait(15'000));
	assert(s.current.overlapped && s.current.batches == 1 && !s.pending);
	draw(1, 0);
	assert(!s.at_label_wait(120'000));

	// Two consecutive dense frames can spread out the second generic
	// submission, without creating any extra submission opportunities.
	{
		scheduler dense;
		auto record = [&](unsigned count, us start)
		{
			while (count--) dense.drew([&] { return start; });
		};
		auto first_pass = [&]
		{
			record(96, 1);
			assert(dense.at_target_change(4'001));
			assert(dense.current.batches == 1 && !dense.pending);
		};
		record(10'000, 1);
		dense.next_frame(true, true);
		first_pass();
		record(96, 5'000);
		assert(dense.at_target_change(9'000)); // one large frame is insufficient
		record(4096 - 192, 10'000);
		dense.next_frame(true, true);
		first_pass();
		record(1023, 5'000);
		assert(!dense.at_target_change(9'000));
		record(1, 9'000);
		assert(dense.at_target_change(9'000));
		record(10'000, 10'000);
		assert(!dense.at_target_change(30'000) && dense.current.batches == 2);
		dense.next_frame(true, true);
		first_pass();
		record(1023, 5'000);
		dense.submitted(); // a required flush consumes the previous work
		record(96, 9'000);
		assert(!dense.at_target_change(20'999));
		assert(dense.at_target_change(21'000)); // bounded on slower passes
		record(10'000, 22'000);
		dense.next_frame(true, true);
		first_pass();
		record(96, 5'000);
		assert(!dense.at_target_change(9'000));
		assert(dense.at_label_wait(1'000) && dense.current.batches == 2);
		record(10'000, 10'000);
		dense.next_frame(true, true);
		first_pass();
		record(96, 5'000);
		assert(!dense.at_target_change(9'000));
		dense.uploaded(1, 8u << 20, scheduler::upload_type::deswizzle);
		dense.uploaded(1, 8u << 20, scheduler::upload_type::deswizzle);
		assert(dense.at_upload_boundary() && dense.combined_splits == 1);
		assert(dense.current.batches == 2);
		dense.next_frame(true, true); // previous frame was light
		first_pass();
		record(96, 5'000);
		assert(dense.at_target_change(9'000));
		record(10'000, 10'000);
		dense.next_frame(false, true);
		record(10'000, 1);
		assert(!dense.at_target_change(30'000));
		dense.next_frame(true, false);
		assert(!dense.active());
	}

	// Ordinary draw boundaries still require a completed draw and share
	// both existing early-submit opportunities.
	scheduler uploads_in_pass;
	auto& u = uploads_in_pass;
	auto issue = [&] { u.drew([] { return 10; }); };
	u.next_frame(true, false);
	u.uploaded(1, (16u << 20) - 1, scheduler::upload_type::deswizzle);
	u.uploaded(0, 16u << 20, scheduler::upload_type::deswizzle);
	issue();
	assert(!u.upload_ready() && !u.large_uploads);
	u.submitted();
	u.uploaded(1, 16u << 20, scheduler::upload_type::deswizzle);
	assert(!u.upload_ready() && !u.at_upload_boundary());
	u.uploaded(1, 16u << 20, scheduler::upload_type::deswizzle);
	issue();
	assert(!u.active() && u.upload_ready() && u.at_upload_boundary());
	assert(!u.upload_ready() && !u.at_upload_boundary() && !u.pending);
	assert(u.current.batches == 1 && u.large_uploads == 2 && u.upload_splits == 1);
	u.uploaded(1, 22u << 20, scheduler::upload_type::deswizzle);
	issue();
	assert(u.at_label_wait(15'000) && !u.upload_ready());
	u.uploaded(1, 16u << 20, scheduler::upload_type::deswizzle);
	issue();
	assert(!u.at_upload_boundary() && u.current.batches == 2);
	u.next_frame(true, true);
	issue();
	assert(!u.upload_ready() && !u.at_upload_boundary());
	u.uploaded(1, 16u << 20, scheduler::upload_type::deswizzle);
	assert(u.upload_ready());
	u.submitted();
	issue();
	assert(!u.upload_ready() && u.upload_splits == 1 && !u.combined_splits);

	// Group small primary uploads in low latency mode. A normal submission, frame
	// boundary or discarded list must not transfer its credit to the next.
	constexpr auto half = scheduler::large_upload / 2;
	static_assert(scheduler::track_upload(true, true, true, false, 1));
	static_assert(!scheduler::track_upload(false, true, true, false, 1));
	static_assert(!scheduler::track_upload(true, false, true, false, 1));
	static_assert(!scheduler::track_upload(true, true, false, false, 1));
	static_assert(!scheduler::track_upload(true, true, true, true, 1));
	static_assert(!scheduler::track_upload(true, true, true, false, 6));
	u.next_frame(true, false);
	u.uploaded(1, half, scheduler::upload_type::deswizzle);
	u.submitted();
	u.uploaded(1, half, scheduler::upload_type::deswizzle);
	issue();
	assert(!u.upload_ready() && u.upload_bytes == half);
	u.next_frame(true, false);
	u.uploaded(1, half, scheduler::upload_type::deswizzle);
	u.uploaded(1, half - 1, scheduler::upload_type::deswizzle);
	u.uploaded(0, 1, scheduler::upload_type::deswizzle);
	issue();
	assert(!u.upload_ready() && u.upload_bytes == scheduler::large_upload - 1);
	u.uploaded(1, 1, scheduler::upload_type::deswizzle);
	assert(u.upload_ready());
	// The pass boundary can remain unsafe for many more conversions.
	for (unsigned i = 0; i < 1024; ++i) u.uploaded(1, half, scheduler::upload_type::deswizzle);
	assert(u.upload_bytes == scheduler::large_upload && u.at_upload_boundary());
	assert(!u.upload_bytes && !u.at_upload_boundary() && u.combined_splits == 1);
	assert(u.current.batches == 1 && u.upload_splits == 2);
	u.uploaded(1, half, scheduler::upload_type::deswizzle);
	u.uploaded(1, half, scheduler::upload_type::deswizzle);
	assert(!u.at_upload_boundary());
	u.uploaded(1, ~0u, scheduler::upload_type::deswizzle);
	issue();
	assert(u.at_upload_boundary() && u.combined_splits == 1);
	u.uploaded(1, half, scheduler::upload_type::deswizzle);
	u.uploaded(1, half, scheduler::upload_type::deswizzle);
	issue();
	assert(!u.at_upload_boundary() && u.current.batches == 2);
	u.next_frame(false, false);
	issue();
	assert(!u.upload_ready() && !u.upload_bytes);

	// Packed rather than padded bytes. The first case holds BC blocks,
	// the second RGBA texels. Neither scratch nor padding earns credit.
	using type = scheduler::upload_type;
	scheduler::host_color packed;
	packed.valid = true;
	packed.add(0, 0, 1, 1024, 1024, 8, 8256, 8256 * 1024);
	packed.add(0, 1, 1, 512, 512, 8, 4096, 4096 * 512);
	assert(packed.valid && packed.levels == 2 && packed.bytes == (10u << 20));
	scheduler::host_color plain;
	plain.valid = true;
	plain.add(0, 0, 1, 2048, 768, 4, 8192, 8192 * 768);
	assert(plain.valid && plain.bytes == (6u << 20));
	for (auto i = 0u; i < 7; ++i)
	{
		scheduler::host_color invalid;
		invalid.valid = true;
		invalid.add(i == 0, i == 1, i == 2 ? 2 : 1, i == 3 ? 0 : 1024,
			i == 4 ? 0 : 1024, i == 5 ? 16 : 4, i == 6 ? 0x40001000 : 4096, 4u << 20);
		assert(!invalid.valid);
		invalid.add(0, 0, 1, 2048, 2048, 4, 8192, 8192 * 2048);
		assert(!invalid.valid && !invalid.bytes);
	}

	// Transfer-only trigger is opt-in at a closed, safe boundary. It
	// precedes the first draw at most once per frame. It is mutually
	// exclusive with a label/target split of the same submitted list.
	scheduler streaming;
	streaming.next_frame(true, false);
	streaming.uploaded(71, packed.bytes, type::plain);
	streaming.uploaded(71, plain.bytes, type::swap);
	assert(!streaming.upload_ready() && streaming.upload_ready(true));
	assert(!streaming.at_upload_boundary() && streaming.at_upload_boundary(true));
	assert(streaming.plain_splits == 1 && streaming.swap_splits == 1 && streaming.upload_splits == 1);
	assert(!streaming.large_uploads && streaming.current.host_upload_bytes == scheduler::large_upload);
	assert(streaming.current.transfer_only_splits == 1 && streaming.current.batches == 1);
	assert(!streaming.at_upload_boundary(true) && !streaming.at_label_wait(50000));
	streaming.uploaded(72, scheduler::large_upload, type::plain);
	assert(!streaming.at_upload_boundary(true));
	streaming.drew([] { return 3; });
	assert(streaming.at_upload_boundary(true));
	assert(streaming.current.batches == 2 && streaming.current.transfer_only_splits == 1);
	streaming.uploaded(73, ~word{}, type::plain);
	assert(streaming.current.host_upload_bytes == ~word{} && !streaming.at_upload_boundary(true));
	streaming.next_frame(true, false);
	assert(!streaming.current.batches && !streaming.current.host_upload_bytes && !streaming.current.transfer_only_splits);
	streaming.uploaded(74, half, type::plain);
	streaming.uploaded(75, half, type::plain); // Rotated by a required DMA flush.
	assert(streaming.upload_bytes == half && !streaming.upload_ready(true));
	streaming.uploaded(75, half, type::swap);
	assert(streaming.upload_ready(true));
	streaming.check_recording(76);
	assert(!streaming.at_upload_boundary(true) && streaming.current.host_upload_bytes == half * 3);

	// In a dense pass, a transfer burst can retain the second hint
	// after 1024 draws, up to the original 12 ms deadline.
	streaming.next_frame(true, true);
	streaming.dense_frames = 2;
	streaming.current.batches = 1;
	streaming.uploaded(76, half, type::plain);
	for (unsigned i = 0; i < 1024; ++i) streaming.drew([] { return 1; });
	assert(!streaming.at_target_change(4001));
	assert(!streaming.at_target_change(12000));
	assert(streaming.at_target_change(12001) && !streaming.upload_bytes);

	// The .97 stall samples reported 10,595,080 and 15,715,848 bytes
	// respectively. Model one eligible recording, not inferred timings.
	for (const word bytes : {10'595'080u, 15'715'848u})
	{
		scheduler burst;
		const auto record = [&](word count, us start = 1)
		{
			while (count--) burst.drew([&] { return start; });
		};
		burst.next_frame(true, false);
		burst.uploaded(1, bytes, type::plain);
		record(383);
		assert(!burst.at_mixed_boundary(1, 383));
		record(1);
		assert(!burst.active() && burst.upload_ready(true) && burst.mixed_candidate());
		assert(burst.burst_ready() && !burst.stream_ready());
		assert(!burst.at_closed_upload(1, scheduler::upload_point::after_clause, false, true));
		assert(!burst.at_mixed_boundary(0, 384) && !burst.at_mixed_boundary(2, 384));
		assert(!burst.at_mixed_boundary(1, 95));
		assert(burst.at_mixed_boundary(1, 96));
		assert(!burst.upload_bytes && !burst.pending && !burst.current.transfer_only_splits);
		assert(burst.current.batches == 1 && burst.upload_splits == 1 && burst.plain_splits == 1);
		assert(burst.mixed_splits == 1 && burst.combined_splits == 0);
		burst.uploaded(2, bytes, type::plain);
		record(512);
		assert(!burst.at_mixed_boundary(2, 512)); // Once a frame
		assert(burst.at_label_wait(1'000)); // Required dependencies take priority
		assert(burst.current.batches == 2);

		burst.next_frame(true, true);
		assert(burst.previous_stream);
		record(384);
		assert(burst.at_target_change(4'001));
		record(1024, 5'000);
		assert(!burst.at_target_change(9'000)); // Keep last opportunity open
		burst.uploaded(4, (2u << 20) - 1, type::swap);
		assert(!burst.at_mixed_boundary(4, 1024));
		burst.uploaded(4, 1, type::swap);
		assert(burst.at_mixed_boundary(4, 1024));
		assert(burst.current.batches == 2 && burst.swap_splits == 1);
		assert(burst.mixed_splits == 2 && burst.combined_splits == 0);
		record(512);
		burst.uploaded(5, bytes, type::plain);
		assert(!burst.at_mixed_boundary(5, 512));
		burst.next_frame(true, true);
		record(384);
		assert(burst.at_target_change(4'001));
		record(96, 5'000);
		assert(!burst.at_target_change(16'999));
		assert(burst.at_target_change(17'000)); // Never postpone past 12 ms
		burst.next_frame(true, false);
		assert(!burst.previous_stream);
		record(512);
		burst.uploaded(6, (4u << 20) - 1, type::plain);
		assert(!burst.at_mixed_boundary(6, 512));
		burst.uploaded(7, 1, type::plain);
		assert(!burst.at_mixed_boundary(7, 512) && !burst.pending);
		burst.uploaded(7, bytes, type::plain);
		assert(!burst.at_mixed_boundary(7, 512) && !burst.upload_ready(true));
		record(96);
		burst.submitted();
		assert(!burst.at_mixed_boundary(7, 96));
		burst.next_frame(false, true);
		assert(!burst.previous_stream && !burst.mixed_candidate());
	}
}
