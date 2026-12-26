#include "../uwp_scanout.h"

#include <cassert>
#include <limits>
#include <utility>
#include <vector>

struct overlay
{
	unsigned dst_x, dst_y, dst_w, dst_h;
};

static void test_label_drain()
{
	using namespace uwp_rsx;
	static_assert(!uwp_rsx_progress::paired(1, 5, 2868));
	static_assert(!uwp_rsx_progress::paired(2, 1, 2868));
	static_assert(!uwp_rsx_progress::paired(2, 4, 2868));
	static_assert(!uwp_rsx_progress::paired(2, 5, 249));
	static_assert(uwp_rsx_progress::paired(2, 5, 250));
	static_assert(uwp_rsx_progress::paired(2, 7, 2868));
	{
		using namespace uwp_rsx_progress;
		retry_scope vblank(1'000, 1);
		remember_pair(1'250);
		assert(!recently_paired(1'250));
		retry_scope other(1'100, 4);
		remember_pair(1'249);
		assert(!recently_paired(1'250));
		remember_pair(1'250);
		assert(!recently_paired(1'249) && recently_paired(1'250));
		assert(recently_paired(2'750) && !recently_paired(2'751));
		scanout_stats session;
		session.begin("BCUS98372");
		assert(!recently_paired(1'250));
		std::atomic<std::uint64_t> permit{};
		label_drain recent;
		assert(recent.defer(10'000'005, 1'000'005, recent.normal, false, permit, true));
		assert(recent.defer(10'200'004, 1'200'004, recent.normal, false, permit, true));
		assert(!recent.defer(10'200'005, 1'200'005, recent.normal, false, permit, true));
	}
	std::atomic<std::uint64_t> eligible{};
	for (auto timeout : {0u, 999'999u, 1'000'001u, 6'000'000u})
	{
		label_drain custom;
		assert(!custom.defer(10'000'000, 1'100'000, timeout, true, eligible));
		assert(!custom.extended && !eligible.load());
	}
	label_drain empty, first, competing;
	assert(!empty.defer(10'000'000, 1'000'001, empty.normal, false, eligible));
	assert(!empty.defer(10'100'000, 1'100'001, empty.normal, true, eligible));
	assert(!first.defer(10'000'000, 1'000'000, first.normal, true, eligible));
	assert(first.defer(10'000'005, 1'000'005, first.normal, true, eligible));
	assert(first.extended);
	assert(first.defer(11'868'000, 2'868'000, first.normal, true, eligible));
	assert(!competing.defer(12'000'000, 1'001'003, first.normal, true, eligible));
	assert(first.defer(12'067'999, 3'067'999, first.normal, false, eligible));
	assert(!first.defer(12'068'000, 3'068'000, first.normal, false, eligible));
	label_drain sustained;
	assert(sustained.defer(25'000'005, 1'000'005, first.normal, true, eligible));
	assert(sustained.defer(29'999'999, 5'999'999, first.normal, true, eligible));
	assert(!sustained.defer(30'000'000, 6'000'000, first.normal, true, eligible));

	tile_trace t;
	t.begin(true);
	t.expired = 55;
	t.paired = 5;
	t.extended = 3;
	t.released = 2;
	t.extra_time(1'025'001);
	t.extra_time(1'025'000);
	t.image_flags = tile_trace::bad_layout | tile_trace::volume_alias;
	t.streamed = 70000;
	t.tiled_targets = 4097;
	assert(t.detail32()[0] == 0xc302235fu && t.detail32()[1] == 0x6fffffffu);
	t.extra_time(UINT64_MAX);
	assert(t.detail32()[0] == 0xc3ff235fu);
	t.begin(false);
	assert(t.detail32()[0] == 0 && t.detail32()[1] == 0);
	t.begin(true);
	assert(t.detail32()[0] == 0xc3000000u && t.detail32()[1] == 0);
}

static void test_stream_linear()
{
	using converter = uwp_rsx::atlas_background;
	constexpr unsigned pitch = 5120, height = 720, bytes = pitch * height;
	std::vector<std::uint8_t> source((pitch + 256) * height + 1), output(bytes + 256, 0xab), reference(bytes);
	auto* const src = source.data() + 1;
	auto* const dst = output.data() + 64 + (64 - (reinterpret_cast<std::uintptr_t>(output.data()) & 63u));
	assert(!converter::stream_linear<2>(dst + 4, src, pitch, height, pitch, pitch));
	assert(!converter::stream_linear<2>(dst, src, pitch, height, pitch - 4, pitch));
	assert(!converter::stream_linear<2>(dst, src, pitch, height, UINT32_MAX, pitch));
	assert(!converter::stream_linear<2>(dst, src, pitch, height, pitch, pitch + 256));
	assert(!converter::stream_linear<4>(dst, src, pitch - 4, height, pitch - 4, pitch - 4));
	assert(!converter::stream_linear<4>(dst, src, pitch, 80, pitch, pitch));
	assert(!converter::stream_linear<4>(dst, src, pitch, UINT32_MAX, pitch, pitch));
	converter c;
	c.count = 1;
	c.gaps[0] = {0, 0, pitch / 4, height, 0, pitch};
	for (unsigned unit : {2u, 4u})
	for (unsigned step : {pitch, pitch + 256})
	for (unsigned frame = 0; frame < 2; ++frame)
	{
		for (unsigned i = 0; i < step * height; ++i) src[i] = static_cast<std::uint8_t>(i * 71 + (i >> 10) + frame * 53);
		const bool streamed = unit == 2 ? converter::stream_linear<2>(dst, src, pitch, height, step, pitch)
			: converter::stream_linear<4>(dst, src, pitch, height, step, pitch);
#if defined(__AVX2__)
		assert(streamed);
#else
		assert(!streamed);
#endif
		if (unit == 2) c.stage<2>(reference.data(), src, step);
		else c.stage<4>(reference.data(), src, step);
		if (!streamed) std::memcpy(dst, reference.data(), bytes);
		assert(!std::memcmp(dst, reference.data(), bytes) && dst[-1] == 0xab && dst[bytes] == 0xab);
		for (unsigned i = 0; i < bytes; ++i) assert(dst[i] == src[i / pitch * step + ((i % pitch) ^ (unit - 1))]);
	}
}

static void check_atlas(unsigned w, unsigned h, unsigned pitch, const std::vector<overlay>& sections)
{
	using byte = std::uint8_t;
	uwp_rsx::atlas_background plan;
	const unsigned length = (h - 1) * pitch + w * 4;
	assert(!plan.plan(w, h, pitch, length - 1, sections));
	assert(plan.plan(w, h, pitch, length, sections));
	std::vector<byte> guest(length), staged(plan.bytes), covered(w * h);
	for (const auto& s : sections)
		for (unsigned y = s.dst_y; y < s.dst_y + s.dst_h; ++y)
			for (unsigned x = s.dst_x; x < s.dst_x + s.dst_w; ++x)
				covered[y * w + x] = 1;
	unsigned saved = 0;
	for (auto c : covered) saved += c * 4;
	assert(saved == plan.saved && plan.pixels_bytes + saved == w * h * 4);

	// A later frame can have entirely new guest data at the same address.
	for (unsigned frame = 1; frame <= 2; ++frame)
	for (unsigned unit : {2u, 4u})
	{
		for (unsigned i = 0; i < length; ++i) guest[i] = static_cast<byte>(i * 73 + (i >> 9) + 57 * frame);
		if (unit == 2) plan.stage<2>(staged.data(), guest.data(), pitch);
		else plan.stage<4>(staged.data(), guest.data(), pitch);
		auto written = covered;
		unsigned previous = 0;
		for (unsigned i = 0; i < plan.count; ++i)
		{
			const auto& r = plan.gaps[i];
			assert(r.offset >= previous && !(r.offset & 511u) && !(r.stride & 255u));
			assert(r.w && r.h && r.w * 4 <= r.stride && r.x + r.w <= w && r.y + r.h <= h);
			previous = r.offset + r.stride * r.h;
			assert(previous <= plan.bytes);
			for (unsigned y = 0; y < r.h; ++y)
			for (unsigned x = 0; x < r.w; ++x)
			{
				auto& c = written[(r.y + y) * w + r.x + x];
				assert(!c);
				c = 1;
				for (unsigned b = 0; b < 4; ++b)
					assert(staged[r.offset + y * r.stride + x * 4 + b] ==
						guest[(r.y + y) * pitch + (r.x + x) * 4 + (b ^ (unit - 1))]);
			}
		}
		for (auto c : written) assert(c == 1);
	}
}

static void test_linear_uploads()
{
	using plan = uwp_rsx::atlas_background;
	using u8 = std::uint8_t;
	struct image
	{
		struct bytes
		{
			void* ptr;
			unsigned size;
			std::pair<void*, unsigned> raw() const { return {ptr, size}; }
		} data;
		unsigned width_in_texel, height_in_texel, width_in_block, height_in_block, pitch_in_block;
		unsigned depth = 1, level{}, layer{}, border{};
	};
	struct command { const void* src; unsigned length; const void* dst{}; };
	struct options
	{
		int element_size, block_length;
		bool require_swap, require_deswizzle, require_upload;
		std::vector<command> deferred_cmds;
	};

	constexpr unsigned w = 1280, h = 720;
	for (unsigned pitch : {5120u, 5376u})
	{
		const unsigned size = pitch * h;
		std::vector<u8> input(size), output(size, 193);
		const image source{{input.data(), size}, w, h, w, h, pitch / 4};
		for (int unit : {2, 4})
		{
			const options request{unit, 4 / unit, true, false, true, {{input.data(), size}}};
			assert(plan::linear(source, request, pitch, size));
			plan current;
			current.count = 1;
			current.gaps[0] = {0, 0, w, h, 0, pitch};
			for (unsigned i = 0; i < size; ++i) input[i] = static_cast<u8>(i * 59 + (i >> 10) + unit);
			if (unit == 2) current.stage<2>(output.data(), input.data(), pitch);
			else current.stage<4>(output.data(), input.data(), pitch);
			for (unsigned i = 0; i < size; ++i)
				assert(output[i] == ((i % pitch < w * 4) ? input[i ^ (unit - 1)] : 193));

			for (unsigned condition = 0; condition < 16; ++condition)
			{
				auto src = source;
				auto copy = request;
				switch (condition)
				{
				case 0: src.border = 1; break;
				case 1: src.layer = 1; break;
				case 2: src.level = 1; break;
				case 3: src.depth = 2; break;
				case 4: src.data.size--; break;
				case 5: src.width_in_block--; break;
				case 6: src.pitch_in_block--; break;
				case 7: copy.block_length++; break;
				case 8: copy.element_size = 0; break;
				case 9: copy.require_deswizzle = true; break;
				case 10: copy.require_upload = false; break;
				case 11: copy.require_swap = false; break;
				case 12: copy.deferred_cmds.clear(); break;
				case 13: copy.deferred_cmds.front().src = nullptr; break;
				case 14: copy.deferred_cmds.front().length--; break;
				case 15: copy.deferred_cmds.push_back({input.data(), size}); break;
				}
				assert(!plan::linear(src, copy, pitch, size));
				assert(!plan::compact_pitch(src, copy, pitch, size, 4));
			}
			assert(!plan::linear(source, request, pitch, size - 1));
			assert(!plan::linear(source, request, pitch - 1, size));
		}
	}

	// The guest stride can be either wider or narrower than the
	// destination alignment. Validate every live channel and padding byte.
	for (unsigned texel : {2u, 4u, 8u, 16u})
	for (unsigned unit : {2u, 4u})
	for (unsigned padding : {0u, 1104u})
	{
		if (unit > texel) continue;
		const unsigned row = 2032, columns = row / texel, rows = 288;
		const unsigned pitch = row + padding, bytes = pitch * rows;
		std::vector<u8> input(bytes), output(2048 * rows, 0x55);
		for (unsigned i = 0; i < bytes; ++i) input[i] = static_cast<u8>(i * 37 + (i >> 11));
		const image src{{input.data(), bytes}, columns, rows, columns, rows, pitch / texel};
		options copy{static_cast<int>(unit), static_cast<int>(texel / unit), true, false, true, {{input.data(), bytes}}};
		const auto stride = plan::compact_pitch(src, copy, pitch, bytes, texel);
		assert(stride == 2048);
		plan current;
		current.count = 1;
		current.gaps[0] = {0, 0, row / 4, rows, 0, stride};
		if (unit == 2) current.stage<2>(output.data(), input.data(), pitch);
		else current.stage<4>(output.data(), input.data(), pitch);
		for (unsigned y = 0; y < rows; ++y)
		for (unsigned x = 0; x < stride; ++x)
			assert(output[y * stride + x] == (x < row ? input[y * pitch + (x ^ (unit - 1))] : 0x55));
		assert(!plan::compact_pitch(src, copy, pitch, bytes, 0));
		assert(!plan::compact_pitch(src, copy, pitch, bytes - 1, texel));
		auto altered = src;
		--altered.width_in_texel;
		--altered.width_in_block;
		if (texel == 2) assert(!plan::compact_pitch(altered, copy, pitch, bytes, texel));
		copy.deferred_cmds.front().dst = input.data();
		assert(!plan::compact_pitch(src, copy, pitch, bytes, texel));
	}

	uwp_rsx::tile_trace trace;
	trace.begin(true);
	trace.linear_loads = 400;
	trace.other_loads = 700;
	trace.upload_us = 1999;
	trace.temporary_us = 523011;
	const auto detail = trace.detail16();
	assert(detail[0] == (400u | 700u << 16) && detail[1] == (1u | 523u << 16));
	trace.linear_loads = trace.other_loads = UINT32_MAX;
	trace.upload_us = trace.temporary_us = UINT64_MAX;
	assert(trace.detail16()[0] == UINT32_MAX && trace.detail16()[1] == UINT32_MAX);
	trace.begin(false);
	assert(!trace.detail16()[0] && !trace.detail16()[1]);
}

static void test_atlas()
{
	check_atlas(1280, 720, 5120, {{0, 0, 1280, 576}});
	check_atlas(1280, 720, 5376, {{19, 67, 1121, 585}, {0, 0, 700, 81}, {33, 170, 200, 240}});
	check_atlas(1280, 720, 5120, {{320, 0, 960, 720}, {320, 0, 960, 720}});
	for (unsigned edge = 0; edge < 32; ++edge)
		check_atlas(287, 261, 1172, {{edge, edge, 236, 219}});

	uwp_rsx::atlas_background plan;
	const auto rejected = [&](const std::vector<overlay>& list)
	{
		return !plan.plan(1280, 720, 5120, 5120 * 720, list);
	};
	assert(rejected({}) && rejected({{0, 0, 1280, 0}}));
	assert(rejected({{0, 0, 1281, 300}}) && rejected({{0, 0, UINT32_MAX, 300}}));
	assert(rejected({{0, 0, 1280, 4}}) && rejected({{0, 0, 1280, 720}}));
	assert(rejected(std::vector<overlay>(13, {0, 0, 1280, 400})));
	std::vector<overlay> fragmented;
	for (unsigned i = 0; i < 12; ++i) fragmented.push_back({1 + 100 * i, 1, 80, 700});
	assert(rejected(fragmented));
	const std::vector<overlay> stripe{{0, 0, 1280, 360}};
	assert(!plan.plan(1280, 720, 5116, UINT32_MAX, stripe));
	assert(!plan.plan(1280, 720, 5121, UINT32_MAX, stripe));
	assert(!plan.plan(4096, 4096, 16384, UINT32_MAX, std::vector<overlay>{{0, 0, 4096, 2048}}));

	uwp_rsx::tile_trace trace;
	trace.begin(true);
	trace.partial_loads = 3;
	trace.full_loads = 2;
	trace.aliases = 5;
	trace.saved_bytes = (7ull << 20) - 1;
	assert(trace.lbp3() && trace.detail15()[0] == 0x20003 && trace.detail15()[1] == 0x50006);
	trace.saved_bytes = UINT64_MAX;
	trace.partial_loads = trace.full_loads = trace.aliases = UINT32_MAX;
	assert(trace.detail15()[0] == UINT32_MAX && trace.detail15()[1] == UINT32_MAX);
	trace.begin(false);
	assert(!trace.lbp3() && !trace.detail15()[0] && !trace.detail15()[1]);
}

static void test_temporary_views()
{
	uwp_rsx::temporary_views<unsigned> views;
	std::array<unsigned, 128> releases{};
	const auto release = [&](unsigned id) { assert(id && ++releases.at(id) == 1); };
	const auto any = [](unsigned) { return true; };
	views.watch(1);
	assert(!views.retire(1)); // No command recording.
	views.begin(31, release);
	views.watch(2);
	views.watch(3);
	assert(views.retire(3));
	assert(!views.take(any)); // Another sampler in this draw.
	views.finish_bindings();
	assert(!views.take([](unsigned v) { return v == 2; }));
	assert(views.take(any) == 3 && !views.take(any));
	views.watch(3);
	assert(views.retire(3));
	views.begin(31, release);
	assert(!releases[3]);
	views.begin(32, release);
	assert(!releases[2] && releases[3] && !views.retire(2));
	views.finish_bindings();
	assert(!views.take(any));

	// Four retired images maximum. Discarding a watch leaves disposal
	// with the original owner. Reset only releases owned images.
	for (unsigned v = 4; v < 9; ++v)
	{
		views.watch(v);
		assert(views.retire(v) == (v != 8));
	}
	views.finish_bindings();
	for (unsigned v = 9; v < 64; ++v) views.watch(v);
	assert(!views.retire(9));
	assert(views.take([](unsigned v) { return v == 6; }) == 6);
	assert(views.retire(63));
	views.begin(0, release);
	views.begin(0, release);
	for (unsigned i = 1; i < releases.size(); ++i)
		assert(releases[i] == unsigned(i == 3 || i == 4 || i == 5 || i == 7 || i == 63));

	uwp_rsx::tile_trace trace;
	trace.begin(true);
	trace.recycled = 5;
	trace.allocated = 11;
	trace.provision_us = 3111;
	trace.refresh_us = 42999;
	assert(trace.detail17()[0] == 0xb0005 && trace.detail17()[1] == 0x2a0003);
	trace.recycled = trace.allocated = UINT32_MAX;
	trace.provision_us = trace.refresh_us = UINT64_MAX;
	assert(trace.detail17()[0] == UINT32_MAX && trace.detail17()[1] == UINT32_MAX);
	trace.lookup_us = 1999;
	trace.lock_us = 3499;
	trace.background_us = 5000;
	trace.sections_us = 7020;
	trace.misses = 76543;
	trace.backgrounds = 27;
	trace.compact_loads = 413;
	trace.compact_bytes = (12u << 20) + 321;
	const auto detail = trace.detail18();
	assert(detail[0] == (1u | 3u << 16) && detail[1] == (5u | 7u << 16));
	assert(detail[2] == (65535u | 27u << 16) && detail[3] == (413u | 12u << 16));
	trace.typeless_us = 1999;
	trace.scaled_us = 2678;
	trace.direct_us = 3000;
	trace.native_us = 4096;
	trace.input_regions = 95;
	trace.saved_commands = 6;
	trace.multi_calls = 7;
	trace.batched_calls = 8;
	const auto paths = trace.detail19();
	assert(paths[0] == (1u | 2u << 16) && paths[1] == (3u | 4u << 16));
	assert(paths[2] == (5u | 6u << 16) && paths[3] == (7u | 8u << 16));
	trace.typeless_us = trace.scaled_us = trace.direct_us = trace.native_us = UINT64_MAX;
	trace.input_regions = trace.saved_commands = trace.multi_calls = trace.batched_calls = UINT32_MAX;
	for (auto word : trace.detail19()) assert(word == UINT32_MAX);
	trace.color_regions = 272;
	trace.depth_regions = 31;
	trace.merged_regions = 255;
	trace.merged_calls = 9;
	trace.merged_us = 6729;
	trace.multi_conversion_us = 12229;
	trace.remapped = 12;
	trace.protected_masks = 1;
	const auto conversion = trace.detail20();
	assert(conversion[0] == (17u | 1u << 16) && conversion[1] == (15u | 9u << 16));
	assert(conversion[2] == (6u | 12u << 16) && conversion[3] == (12u | 1u << 16));
	trace.padded_singles = 245;
	trace.aligned_singles = 1490;
	trace.observe_single(1138);
	trace.observe_single(1137);
	assert(trace.detail22()[0] == (245u | 1490u << 16) && trace.detail22()[1] == 1138);
	assert(trace.detail20() == conversion);
	trace.padded_singles = trace.aligned_singles = UINT32_MAX;
	trace.observe_single(UINT64_MAX);
	for (auto word : trace.detail22()) assert(word == UINT32_MAX);
	trace.color_regions = trace.depth_regions = trace.merged_regions = trace.merged_calls = UINT32_MAX;
	trace.merged_us = trace.multi_conversion_us = UINT64_MAX;
	trace.remapped = trace.protected_masks = UINT32_MAX;
	for (auto word : trace.detail20()) assert(word == UINT32_MAX);
	trace.begin(false);
	for (auto word : trace.detail22()) assert(!word);
	for (auto word : trace.detail20()) assert(!word);
	for (auto word : trace.detail19()) assert(!word);
	for (auto word : trace.detail18()) assert(!word);
	assert(!trace.detail17()[0] && !trace.detail17()[1]);
}

static void test_single_conversion()
{
	using plan = uwp_rsx::color_conversion;
	struct region
	{
		unsigned dst_x, dst_y, dst_w, dst_h, dst_z{}, level{};
	};
	// Simulate the image reads, the existing word permutations and the
	// image writes. The padded footprint must match a tight copy even
	// when the two image formats have different texel widths.
	for (unsigned row : {128u, 252u, 260u, 1276u, 5116u})
	for (unsigned a : {1u, 2u, 4u})
	for (unsigned b : {1u, 2u, 4u})
	{
		constexpr unsigned rows = 7;
		region r{3, 5, row / b, rows};
		plan scratch;
		const auto pitch = scratch.single_pitch(r, r.dst_x + r.dst_w, r.dst_y + rows, (row / a) * a, r.dst_w * b);
		assert(pitch > row && pitch - row < 256 && !(pitch & 255u));
		assert(scratch.bytes == pitch * rows);
		const auto in_length = pitch / a, out_length = pitch / b;
		std::vector<std::uint8_t> tight(row * rows), padded(scratch.bytes, 0x5a);
		for (unsigned i = 0; i < tight.size(); ++i) tight[i] = static_cast<std::uint8_t>(i * 73 + (i >> 8));
		for (unsigned y = 0; y < rows; ++y)
			std::memcpy(padded.data() + y * in_length * a, tight.data() + y * row, row);
		for (unsigned mask : {0u, 1u, 2u, 3u})
		{
			for (unsigned y = 0; y < rows; ++y)
				for (unsigned x = 0; x < row; ++x)
					assert(padded[(y * out_length * b + x) ^ mask] == tight[(y * row + x) ^ mask]);
		}
	}

	plan scratch;
	const auto trial = [&](region r, unsigned src, unsigned dst)
	{
		return scratch.single_pitch(r, 1280, 1024, src, dst);
	};
	assert(!trial({0, 0, 31, 3}, 124, 124)); // Too narrow.
	assert(!trial({0, 0, 1279, 1}, 5116, 5116));
	assert(!trial({0, 0, 1279, 2}, 5112, 5116));
	assert(!trial({0, 0, 1279, 2}, 2558, 2558)); // Partial shuffle word.
	assert(!trial({0, 0, 1279, 2, 0, 1}, 5116, 5116));
	assert(!trial({0, 0, 1279, 2, 1}, 5116, 5116));
	assert(!trial({2, 0, 1279, 2}, 5116, 5116));
	assert(!trial({0, 0, 1278, 820}, 5112, 5112)); // Padding exceeds 4 MiB.
	assert(!scratch.bytes);
	assert(trial({0, 0, 1280, 720}, 5120, 5120) == 5120); // Already aligned.
	assert(!trial({0, 0, 1279, 2}, 5116, 5116)); // Storage already claimed.
	scratch = {};
	assert(trial({0, 0, 1023, 1024}, 4092, 4092) == 4096 && scratch.bytes == plan::capacity);
}

static void test_converted_regions()
{
	using plan = uwp_rsx::color_conversion;
	struct region
	{
		unsigned dst_x, dst_y, dst_w, dst_h, dst_z, level;
	};
	region r[plan::limit]{};
	std::uint32_t offset{}, pitch{};
	for (unsigned bytes : {4u, 12u, 64u, 128u, 252u, 256u, 260u, 512u})
	for (unsigned height : {1u, 3u, 16u, 32u})
	{
		plan group;
		for (unsigned i = 0; i < plan::limit; ++i)
		{
			r[i] = {0, 0, bytes / 4, height, i, 0};
			const auto prior = group.bytes;
			assert(group.append(r, i, bytes / 4, height, plan::limit, bytes, bytes, offset, pitch));
			assert(offset >= prior && !(offset & 511u) && pitch >= bytes && !(pitch & 255u));
			assert(group.bytes == offset + pitch * height && group.bytes <= plan::capacity);
		}
		assert(!group.append(r, plan::limit, 1, 1, 1, 4, 4, offset, pitch));
	}

	plan group;
	r[0] = {0, 0, 8, 8, 0, 0};
	r[1] = {7, 0, 8, 8, 0, 0};
	const auto append = [&](unsigned index, unsigned src = 32, unsigned dst = 32)
	{
		return group.append(r, index, 16, 8, 2, src, dst, offset, pitch);
	};
	assert(append(0) && !append(1));
	r[1].level = 1;
	assert(append(1));
	r[2] = {8, 0, 8, 8, 0, 0};
	assert(!append(2, 32, 16) && !append(2, 14, 14) && !append(2, 65536, 65536));
	r[2].dst_z = 2;
	assert(!append(2));
	r[2].dst_z = 0;
	assert(append(2));
	group.bytes = plan::capacity - 256;
	assert(!append(0));

	struct copy
	{
		unsigned bufferRowLength, bufferOffset;
		struct { unsigned mipLevel, baseArrayLayer; } imageSubresource;
		struct { int x, y, z; } imageOffset;
		struct { unsigned width, height, depth; } imageExtent;
	};
	for (unsigned n = 1; n <= 64; ++n)
	{
		copy input[64]{}, output[64]{};
		for (unsigned i = 0; i < n; ++i)
		{
			input[i] = {64, i * 8192, {}, {0, int(i * 32), 0}, {32, 32, 1}};
			output[i] = {128, i * 8192, {}, {0, 0, int(i)}, {64, 32, 1}};
		}
		assert(plan::compact(input, n, 4, false) == 1 && input[0].imageExtent.height == 32 * n);
		assert(plan::compact(output, n, 2, true) == 1 && output[0].imageExtent.depth == n);
	}
	copy gaps[] = {
		{64, 0, {}, {}, {32, 1, 1}},
		{64, 512, {}, {0, 1, 0}, {32, 1, 1}}, // Padding
		{64, 768, {0, 1}, {0, 2, 0}, {32, 1, 1}}, // Another layer
		{64, 1024, {1, 1}, {0, 3, 0}, {32, 1, 1}}, // Another level
		{64, 1280, {1, 1}, {1, 4, 0}, {32, 1, 1}}}; // Shifted
	assert(plan::compact(gaps, 5, 4, false) == 5);

	using uwp_rsx::watch_mask;
	assert(watch_mask(true, true, 2048, 2048, 1, 4u << 20));
	assert(watch_mask(true, true, 512, 512, 9, 349524));
	assert(!watch_mask(false, true, 128, 128, 8, 21845));
	assert(!watch_mask(true, false, 128, 128, 8, 21845));
	assert(!watch_mask(true, true, 128, 128, 8, 4095));
	assert(!watch_mask(true, true, 2048, 2048, 8, (4u << 20) + 1));
}

static void test_color_snapshot()
{
	using plan = uwp_rsx::color_snapshot;
	struct region
	{
		unsigned dst_x, dst_y, dst_w, dst_h, src_w, src_h, dst_z{}, level{};
	};
	region r[] = {{0, 0, 8, 4, 8, 4}, {0, 4, 4, 4, 4, 4}, {4, 4, 4, 4, 4, 4}};
	assert(plan::covers(8, 8, r, 3));
	assert(!plan::covers(8, 8, r, 2));
	assert(!plan::covers(8, 8, r, 0));
	assert(!plan::covers(8, 8, r, plan::limit + 1));
	std::swap(r[1], r[2]);
	assert(plan::covers(8, 8, r, 3));
	r[1].dst_x = 3; // Equal total area with an overlap and a hole.
	assert(!plan::covers(8, 8, r, 3));
	r[1].dst_x = UINT32_MAX;
	assert(!plan::covers(8, 8, r, 3));
	r[1].dst_x = 4;
	r[2].src_w = 3;
	assert(!plan::covers(8, 8, r, 3));
	r[2].src_w = 4;
	r[2].dst_z = 1;
	assert(!plan::covers(8, 8, r, 3));
	r[2].dst_z = 0;
	r[0].level = 1;
	assert(!plan::covers(8, 8, r, 3));

	// Compare the geometric proof with a pixel oracle over every pair
	// of fitting nonempty rectangles on a small surface.
	std::vector<region> choices;
	for (unsigned x = 0; x < 5; ++x)
		for (unsigned y = 0; y < 4; ++y)
			for (unsigned w = 1; w <= 5 - x; ++w)
				for (unsigned h = 1; h <= 4 - y; ++h)
					choices.push_back({x, y, w, h, w, h});
	for (const auto& a : choices)
		for (const auto& b : choices)
		{
			const region pair[] = {a, b};
			unsigned pixels[4][5]{};
			for (const auto& t : pair)
				for (unsigned y = t.dst_y; y < t.dst_y + t.dst_h; ++y)
					for (unsigned x = t.dst_x; x < t.dst_x + t.dst_w; ++x)
						++pixels[y][x];
			bool exact = true;
			for (const auto& row : pixels)
				for (unsigned n : row) exact &= n == 1;
			assert(plan::covers(5, 4, pair, 2) == exact);
		}
}

int main()
{
	test_label_drain();
	test_stream_linear();
	test_single_conversion();
	test_converted_regions();
	test_color_snapshot();
	test_temporary_views();
	test_atlas();
	test_linear_uploads();
	using stats = uwp_rsx::scanout_stats;
	static_assert(stats::tiled_default("BCUS98372"));
	static_assert(!stats::tiled_default("BCUS98148") && !stats::tiled_default(""));
	static_assert(!stats::tiled_default("BCUS98362X") && !stats::tiled_default("LittleBigPlanet 3"));
	static_assert(!stats::tiled_default("NPUA80662") && !stats::tiled_default("BCUS98119"));
	stats report;
	for (auto title : {"BCUS98362", "NPUA81116", "BCES02068", "NPEA00515", "BCJS30095", "NPJA00123"})
	{
		assert(stats::tiled_default(title));
		report.begin(title);
		// Main-memory tiling must never switch on local pitch overrides.
		assert(!report.record(1280, 720, 5120) && !report.enabled);
		assert(report.tiles.flags == 32 && !report.tiles.counts() && report.stage_linear());
		report.tiles.encode(720, true, true);
		report.tiles.decode(720, false);
		assert(report.tiles.counts() == 0x10001 && report.tiles.flags == 39);
	}
	report.begin("BCUS98148");
	assert(!report.tiles.flags && !report.tiles.counts() && !report.stage_linear());
	assert(!report.record(1280, 720, 5120) && !report.width.load());
	report.begin("BCUS98372");
	assert(report.stage_linear() && !report.tiles.lbp3());
	assert(report.record(1280, 720, 5120));
	assert(report.width == 1280 && report.height == 720 && report.pitch == 5120);
	report.pitch_rejected = 3;
	report.begin("BCUS98372");
	assert(!report.pitch_rejected.load() && !report.width.load());
	report.begin("");
	assert(!report.stage_linear() && !report.record(1280, 720, 5120));

	constexpr unsigned local = 0xc0000000u, bytes = 5120 * 720;
	constexpr auto reject = [](unsigned pitch, bool swizzled, bool supported, unsigned address)
	{
		return stats::reject_pitch(1280, 720, 5120, pitch, swizzled, supported, address, local, bytes);
	};
	static_assert(reject(5376, false, true, local));
	static_assert(!reject(5120, false, true, local));
	static_assert(!reject(0, false, true, local));
	static_assert(!reject(5376, true, true, local));
	static_assert(!reject(5376, false, false, local));
	static_assert(!reject(5376, false, true, local - 4));
	static_assert(!reject(5376, false, true, local + 4));
	static_assert(!stats::reject_pitch(1280, 1, 5120, 5376, false, true, local, local, bytes));
	static_assert(!stats::reject_pitch(1280, 720, 5116, 5120, false, true, local, local, bytes));
	static_assert(!stats::reject_pitch(1280, 720, 5120, 5376, false, true, 0xfffff000u, local, 0xffffffffu));

	// A padded Vulkan row can end exactly at the last active pixel.
	constexpr unsigned offset = 256, span = 5376 * 719 + 5120;
	static_assert(stats::map_bytes(1280, 720, 5120, 0, 5120, bytes, bytes) == bytes);
	static_assert(stats::map_bytes(1280, 720, 5120, offset, 5376, span, span + offset) == span);
	static_assert(!stats::map_bytes(1280, 720, 5120, offset, 5376, span - 1, span + offset));
	static_assert(!stats::map_bytes(1280, 720, 5120, offset, 5376, span, span + offset - 1));
	static_assert(!stats::map_bytes(1280, 720, 5120, 0, 5116, bytes, bytes));
	static_assert(!stats::map_bytes(1280, 720, 5116, 0, 5120, bytes, bytes));
	static_assert(!stats::map_bytes(1280, 720, 5120, 1, 5120, bytes, bytes + 1));
	static_assert(!stats::map_bytes(1280, 0, 5120, 0, 5120, bytes, bytes));
	constexpr auto largest = std::numeric_limits<std::uint64_t>::max();
	static_assert(!stats::map_bytes(1280, 720, 5120, 0, largest - 3, largest, largest));
	static_assert(!stats::map_bytes(1280, 720, 5120, largest - 3, 5120, largest, largest));
}
