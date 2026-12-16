#include "uwp_draw_state.h"
#include <array>
#include <bit>
#include <cassert>
#include <cstdio>
#include <utility>

struct blend_state
{
	std::uint8_t enable_mask{1};
	std::array<float, 4> constant_color{};
};

struct depth_state
{
	bool stencil_test_enabled{true}, two_sided_stencil_test_enabled{};
	struct face { std::uint8_t func_ref{}; } front, back;
};

static void test_boundaries()
{
	// VkPipeline is an opaque pointer on the Xbox. No dereference is needed.
	uwp_draw::dynamic_state<const int*> state;
	int first{}, second{};
	blend_state color;
	depth_state depth;
	const auto check = [&](const int* pipeline, unsigned recording, bool reload, bool fixed, bool expected)
	{
		const auto [blend, stencil] = state.prepare(recording, pipeline, reload, fixed, color, depth);
		assert(blend == expected && stencil == expected);
	};
	check(&first, 1, false, true, true);
	check(&first, 1, false, true, false);
	check(&second, 1, false, true, true);
	check(&first, 1, false, true, true);
	check(&first, 2, false, true, true);
	check(&first, 2, false, true, false);
	check(&first, 2, true, true, true);
	check(&first, 2, false, true, false);
	state.invalidate();
	check(&first, 2, false, true, true);
	for (unsigned i = 0; i < 2; ++i) check(nullptr, 2, false, true, true);
	check(&first, 2, false, true, true);
	for (unsigned i = 0; i < 2; ++i) check(&first, 0, false, true, true);
	check(&first, 2, false, true, true);
	// Dynamic masks require the original writes every time.
	for (unsigned i = 0; i < 2; ++i) check(&first, 2, false, false, true);
	check(&first, 2, false, true, true);
}

static void test_values()
{
	uwp_draw::dynamic_state<unsigned> state;
	blend_state color;
	depth_state depth;
	const auto check = [&](bool expect_color, bool expect_refs)
	{
		const auto [blend, stencil] = state.prepare(1, 1, false, true, color, depth);
		assert(blend == expect_color && stencil == expect_refs);
	};
	check(true, true);
	for (auto& channel : color.constant_color)
	{
		for (unsigned bits : {0x80000000u, 0x7fc00001u, 0x7fc00002u, 0u})
		{
			channel = std::bit_cast<float>(bits);
			check(true, false);
			check(false, false);
		}
	}
	depth.back.func_ref = 9; // Ignored until the second face is enabled.
	check(false, false);
	depth.two_sided_stencil_test_enabled = true;
	check(false, true);
	check(false, false);
	depth.back.func_ref = 255;
	check(false, true);
	depth.front.func_ref = 255;
	check(false, true);
	depth.two_sided_stencil_test_enabled = false;
	check(false, true);
	color.enable_mask = 0;
	check(false, false);
	color.enable_mask = 8;
	check(true, false);
	depth.stencil_test_enabled = false;
	check(false, false);
	depth.stencil_test_enabled = true;
	check(false, true);
	color.enable_mask = 0;
	depth.stencil_test_enabled = false;
	check(false, false);
	color.enable_mask = 1;
	depth.stencil_test_enabled = true;
	check(true, true);
}

static void test_reloads()
{
	// Cover all dirty group combinations, including an existing reload from
	// an overlay, scissor change, new render pass or fresh command buffer.
	for (unsigned flags = 0; flags < 32; ++flags)
	{
		const bool fixed = flags & 1;
		const bool raster = flags & 2;
		const bool depth = flags & 4;
		const bool viewport = flags & 8;
		const bool explicit_reload = flags & 16;
		uwp_draw::dynamic_state<unsigned> state;
		const bool requested = state.needs_full_reload(fixed, raster, depth, viewport);
		const bool full = explicit_reload || requested;
		assert(full == (explicit_reload || viewport || (!fixed && (raster || depth))));
		assert(state.take_depth_update(full) == (full || depth));
		assert(!state.take_depth_update(false));
	}

	// A draw without valid geometry cannot consume a pending update.
	uwp_draw::dynamic_state<unsigned> state;
	assert(!state.needs_full_reload(true, false, true, false));
	state.invalidate();
	assert(!state.needs_full_reload(true, true, false, false));
	assert(state.take_depth_update(false));
	assert(!state.take_depth_update(false));

	// A previously matched pass is insufficient after a recording change.
	static_assert(uwp_draw::keep_pass(true, false, 1, 1));
	static_assert(!uwp_draw::keep_pass(false, false, 1, 1));
	static_assert(!uwp_draw::keep_pass(true, true, 1, 1));
	static_assert(!uwp_draw::keep_pass(true, false, 0, 0));
	static_assert(!uwp_draw::keep_pass(true, false, 1, 2));
}

static void test_view_changes()
{
	// Model the same sequence with all state writes and with the filtered
	// commands. Negative heights and reversed depth ranges are intentional.
	struct view
	{
		int height{}, left{}, zmin{}, zmax{};
		bool operator==(const view&) const = default;
	};
	uwp_draw::dynamic_state<unsigned> state;
	view source{720, 0, 0, 1}, applied{};
	unsigned bounds{}, applied_bounds{}, old_writes{}, writes{};
	for (unsigned i = 0; i < 10'170; ++i)
	{
		const bool viewport = !(i % 37), scissor = !(i % 23);
		const bool raster = !(i % 2), depth = !(i % 3);
		const bool overlay = !(i % 113), new_pass = !(i % 64);
		if (viewport)
		{
			source.height = -source.height;
			std::swap(source.zmin, source.zmax);
		}
		if (scissor) source.left = (source.left + 1) % 32;
		if (depth) ++bounds;
		if (overlay || new_pass)
		{
			applied = {};
			applied_bounds = 0;
		}
		const bool forced = overlay || new_pass || scissor;
		const bool full = state.needs_full_reload(true, raster, depth, viewport) || forced;
		if (forced || raster || depth || viewport) old_writes += 2;
		if (state.take_depth_update(full)) applied_bounds = bounds;
		if (full)
		{
			applied = source;
			writes += 2;
		}
		assert(applied == source && applied_bounds == bounds);
	}
	assert(writes < old_writes);
	std::printf("10170 synthetic draws, viewport and scissor writes %u -> %u\n", old_writes, writes);
}

// Count dynamic commands, not GPU time. Model the effective state seen by
// every draw and compare it to a driver receiving the original command stream.
static void workload(unsigned run)
{
	constexpr unsigned draws = 10'175;
	uwp_draw::dynamic_state<unsigned> state;
	blend_state color;
	depth_state depth;
	std::array<float, 4> applied{};
	unsigned front{}, back{}, baseline{}, written{};
	for (unsigned i = 0; i < draws; ++i)
	{
		const auto group = i / run;
		const auto pipeline = 1 + group % 7;
		const auto recording = 1 + i / 512;
		const bool reload = i % 64 == 0;
		color.enable_mask = group % 4 != 0;
		color.constant_color[3] = static_cast<float>(group % 17);
		depth.stencil_test_enabled = group % 3 != 0;
		depth.two_sided_stencil_test_enabled = group % 2 != 0;
		depth.front.func_ref = static_cast<std::uint8_t>(group);
		depth.back.func_ref = static_cast<std::uint8_t>(255 - depth.front.func_ref);
		const auto [blend, stencil] = state.prepare(recording, pipeline, reload, true, color, depth);
		const unsigned faces = depth.two_sided_stencil_test_enabled ? 2 : 1;
		baseline += !!color.enable_mask + faces * depth.stencil_test_enabled;
		written += blend + faces * stencil;
		if (reload || i % run == 0)
		{
			assert(blend == !!color.enable_mask && stencil == depth.stencil_test_enabled);
		}
		if (blend) applied = color.constant_color;
		if (stencil)
		{
			front = depth.front.func_ref;
			back = depth.two_sided_stencil_test_enabled ? depth.back.func_ref : front;
		}
		if (color.enable_mask) assert(applied == color.constant_color);
		if (depth.stencil_test_enabled)
		{
			assert(front == depth.front.func_ref);
			assert(back == (depth.two_sided_stencil_test_enabled ? depth.back.func_ref : front));
		}
	}
	if (run == 1) assert(written == baseline);
	else assert(written < baseline);
	std::printf("%u synthetic draws, groups of %u, blend and stencil writes %u -> %u\n",
		draws, run, baseline, written);
}

int main()
{
	test_boundaries();
	test_values();
	test_reloads();
	test_view_changes();
	workload(1);
	workload(8);
}
