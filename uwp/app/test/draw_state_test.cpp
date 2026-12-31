#include "uwp_draw_state.h"
#include "uwp_graphics.h"
#include "uwp_mk_draw.h"
#include "uwp_rsx_transfer.h"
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

static void test_array_layout()
{
	using word = std::uint32_t;
	struct location { unsigned index, frequency; };
	struct block
	{
		std::vector<location> locations;
		std::uint8_t attribute_stride = 32;
		word base_offset{};
		bool single_vertex{};
	};
	uwp_draw::array_layout cache;
	std::array<word, 16> formats{}, offsets{};
	block a, b;
	std::vector<block*> blocks;
	word inputs = 0xffff, refs = 0x8005, modulo = 0, registers = 0, divisor = 1;
	bool split = false;
	unsigned analyses = 0, encodes = 0;
	auto prepare = [&]
	{
		return cache.prepare(inputs, refs, modulo, formats.data(), offsets.data(), blocks, [&]
		{
			++analyses;
			blocks.clear();
			a.locations.clear();
			b.locations.clear();
			for (unsigned i = 0; i < 16; ++i)
				if (refs & inputs & ~registers & (1u << i))
					(split && i ? b : a).locations.push_back({i, divisor});
			if (!a.locations.empty()) blocks.push_back(&a);
			if (!b.locations.empty()) blocks.push_back(&b);
		});
	};

	// Match the RSX encoder's two fields, including the storage swap
	// flag. Leave inactive slots untouched, even for sparse high masks.
	auto write = [&](word window)
	{
		std::array<std::int32_t, 32> expected, actual;
		expected.fill(-3);
		actual.fill(-3);
		auto encode = [&](std::int32_t* data, word base)
		{
			for (unsigned i = 0; i < 16; ++i)
			{
				if (!(refs & (1u << i))) continue;
				data[i * 2] = static_cast<std::int32_t>(formats[i]);
				data[i * 2 + 1] = static_cast<std::int32_t>((1u << 29) | (base + (offsets[i] & 255u)));
			}
		};
		encode(expected.data(), window);
		const bool paired = cache.write(actual.data(), window, 4, [&](std::int32_t* data, word base)
		{
			++encodes;
			encode(data, base);
		});
		assert(expected == actual);
		return paired;
	};

	for (word i = 0; i < 16; ++i)
	{
		formats[i] = 0x12000200u + i;
		offsets[i] = 0x80004000u + i * 12u;
	}
	assert(!prepare());
	for (word n = 0; n < 12'000; ++n)
	{
		assert(prepare());
		write((n * 2048u) % (64u << 20));
	}
	assert(!write(UINT32_MAX - 7));
	assert(!write((1u << 29) - 20));
	constexpr word limit = (1u << 29) - 1 - 15 * 12;
	assert(write(limit) == (std::endian::native == std::endian::little));
	assert(!write(limit + 1));
	assert(write(0) == (std::endian::native == std::endian::little));
	assert(analyses == 1 && encodes == 1);

	// A single moving stream keeps its register-relative offsets in
	// both directions. Inactive entries do not relocate the stream.
	a.base_offset = 0x4000;
	for (const word delta : {4096u, 0u - 8192u, 4096u})
	{
		for (unsigned i = 0; i < 16; ++i)
			if (refs & (1u << i)) offsets[i] += delta;
		assert(prepare() && cache.relocated);
		assert(a.base_offset == (offsets[0] & 0x7fffffffu));
		assert(prepare() && !cache.relocated);
	}
	assert(a.base_offset == 0x4000);
	offsets[1] ^= 0x80000000u;
	assert(prepare() && !cache.relocated && a.base_offset == 0x4000);
	offsets[1] ^= 0x80000000u;
	assert(prepare() && !cache.relocated);

	for (unsigned i = 0; i < 16; ++i)
	for (unsigned bit = 0; bit < 32; ++bit)
	{
		const bool unused = !(refs & (1u << i));
		formats[i] ^= 1u << bit;
		assert(prepare() == unused && prepare());
		write(128);
		offsets[i] ^= 1u << bit;
		assert(prepare() == unused && prepare());
		write(256);
	}
	++modulo;
	assert(!prepare() && prepare());
	inputs &= ~4u;
	assert(!prepare() && !prepare());
	inputs |= 4u;
	assert(!prepare() && prepare());
	cache.invalidate(); // Immediate draw, another context or multi-pass draw.
	registers = 4;
	assert(!prepare() && !prepare());
	registers = 0;
	assert(!prepare() && prepare());
	cache.invalidate();
	refs = 0;
	assert(!prepare() && !prepare());

	// Ordinary multiple streams can reuse descriptor templates. A
	// nontrivial divisor still needs the live per-range calculation.
	refs = 0xffff;
	for (unsigned mode = 0; mode < 2; ++mode)
	{
		cache.invalidate();
		divisor = mode ? 1 : 5;
		split = mode != 0;
		assert(!prepare() && prepare());
		const auto before = encodes;
		assert(!write(0));
		assert(!write(1536));
		assert(encodes == before + (split ? 1 : 2));
	}

	cache.invalidate();
	split = false;
	for (refs = 1; refs <= 0xffff; ++refs)
	{
		assert(!prepare() && prepare());
		write(0);
		write(refs * 99u);

		// Exercise every active mask including sparse high-only streams.
		// Inactive slots can switch address space during an otherwise
		// uniform relocation. Switching all active slots must invalidate
		// even though their unsigned displacements still match.
		a.base_offset = 0x4000;
		const auto saved = offsets;
		for (unsigned i = 0; i < 16; ++i)
			offsets[i] += refs & (1u << i) ? 0x1000u : 0x80000000u;
		assert(prepare() && cache.relocated && a.base_offset == 0x5000);
		offsets = saved;
		assert(prepare() && cache.relocated && a.base_offset == 0x4000);
		for (auto& offset : offsets) offset ^= 0x80000000u;
		assert(!prepare() && !cache.relocated && a.base_offset == 0x4000);
		offsets = saved;
	}
}

static void test_moving_layout()
{
	using word = std::uint32_t;
	struct location { unsigned index, frequency; };
	struct block
	{
		std::vector<location> locations;
		std::uint8_t attribute_stride;
		word base_offset{};
		bool single_vertex{};
		std::pair<word, word> vertex_range{};
	};
	uwp_draw::array_layout cache;
	std::array<word, 16> format{}, offset{};
	constexpr word mask = 0x8025;
	offset[0] = 8192 + 12;
	offset[2] = 8192;
	offset[5] = 0x80000000u + 512;
	offset[15] = offset[5] + 8;
	block a{{{0, 1}, {2, 1}}, 24};
	block b{{{5, 0}, {15, 0}}, 16};
	const std::array<block*, 2> blocks{&a, &b};
	auto prepare = [&]
	{
		return cache.prepare(mask, mask, 0, format.data(), offset.data(), blocks, [&]
		{
			a.base_offset = offset[2] & 0x7fffffffu;
			b.base_offset = offset[5] & 0x7fffffffu;
		});
	};
	unsigned encoded = 0;
	word packed_streams = 0;
	auto draw = [&](word count, word base)
	{
		const auto size = cache.prepare_ranges(blocks, 17, count);
		assert(size == count * (a.attribute_stride + b.attribute_stride));
		assert(a.vertex_range.first == 17 && a.vertex_range.second == count && a.vertex_range == b.vertex_range);
		std::array<std::int32_t, 32> expected{}, observed{};
		auto fill = [&](std::int32_t* data, word at)
		{
			for (const auto* stream : blocks)
			{
				for (const auto& attr : stream->locations)
				{
					auto i = attr.index;
					data[2 * i] = stream->attribute_stride | (1u << 8);
					const word pos = (offset[i] & 0x7fffffffu) - stream->base_offset;
					data[2 * i + 1] = static_cast<std::int32_t>((1u << 29) | (at + pos));
				}
				at += count * stream->attribute_stride;
			}
		};
		fill(expected.data(), base);
		const auto previous = packed_streams;
		const bool single = cache.write(observed.data(), base, count, [&](auto* data, word dst)
		{
			++encoded;
			fill(data, dst);
		}, &packed_streams);
		assert(!single && packed_streams >= previous && packed_streams - previous <= 1);
		assert(expected == observed);
	};
	assert(!prepare());
	draw(128, 99);
	assert(!packed_streams);
	// Independent moves in opposite directions. Ignore unused register 3.
	offset[0] -= 4096;
	offset[2] -= 4096;
	offset[5] += 47;
	offset[15] += 47;
	format[3] = offset[3] = 88;
	assert(prepare() && cache.relocated);
	assert(a.base_offset == 4096 && b.base_offset == 559);
	draw(128, 65536);
	assert(prepare() && !cache.relocated);
	// The two offsets move in opposite directions when the count
	// decreases and the base grows. Exercise both signs at the limit.
	draw(1, 65552);
	draw(800, 32768);
	draw(128, (1u << 29) - 1 - 128 * 24 - 8);
	const word packed = std::endian::native == std::endian::little ? 4 : 0;
	assert(packed_streams == packed);
	draw(128, (1u << 29) - 128 * 24 - 8);
	draw(1u << 20, UINT32_MAX - 3);
	assert(packed_streams == packed);
	assert(encoded == 2);
	// No reuse across a local/main memory transition.
	offset[5] ^= 0x80000000u;
	offset[15] ^= 0x80000000u;
	assert(!prepare() && !cache.relocated);
	// A changed relative offset must fall back.
	++offset[0];
	assert(!prepare());
	// Distant equal-stride streams can move independently. If they
	// approach within the potential merge distance, discard the hit.
	b.attribute_stride = a.attribute_stride;
	cache.invalidate();
	assert(!prepare());
	++offset[5];
	++offset[15];
	assert(prepare() && cache.relocated);
	offset[5] = offset[2] - 24;
	offset[15] = offset[5] + 8;
	assert(!prepare());
	for (auto& item : offset) item += 128;
	assert(prepare() && cache.relocated);
	draw(38, 999);
	// Constant inputs and divided ranges need the actual RSX calculator.
	a.single_vertex = true;
	cache.invalidate();
	assert(!prepare() && !cache.prepare_ranges(blocks, 50, 100));
	a.single_vertex = false;
	b.locations[0].frequency = 2;
	cache.invalidate();
	assert(!prepare() && !cache.prepare_ranges(blocks, 50, 100));
	cache.invalidate();
	assert(!cache.prepare_ranges(blocks, 50, 100));
}

static void test_regular_upload()
{
	using word = std::uint32_t;
	struct location { unsigned index, frequency; };
	struct block
	{
		std::vector<location> locations;
		std::uint8_t attribute_stride;
		word real_offset_address, base_offset{};
		bool single_vertex{};
		std::pair<word, word> vertex_range{};
	};
	block a{{{0, 1}}, 23, 0x80001234};
	block b{{{9, 1}}, 8, 0x00000500};
	std::vector<block*> blocks{&a};
	std::array<word, 16> formats{}, offsets{};
	uwp_draw::array_layout layout;
	for (const word refs : {1u, 513u})
	{
		if (refs == 513) blocks.push_back(&b);
		assert(!layout.prepare(refs, refs, 0, formats.data(), offsets.data(), blocks, []{}));
		for (const word first : {0u, 77u, (1u << 20) - 1})
		for (const word count : {1u, 37u})
		{
			const auto size = layout.prepare_ranges(blocks, first, count);
			assert(size == count * (refs == 1 ? 23 : 31));
			std::vector<char> ring(size + 2, -1);
			unsigned calls = 0;
			uwp_draw::upload_regular(blocks, ring.data() + 1, [&](char* dst, word address, word offset, word bytes)
			{
				const word stride = calls ? 8 : 23;
				assert(address == (calls ? b : a).real_offset_address);
				assert(offset == first * stride && bytes == count * stride);
				assert(dst == ring.data() + 1 + calls * 23 * count);
				std::memset(dst, ++calls, bytes);
			});
			assert(calls == blocks.size());
			assert(ring.front() == char(-1) && ring.back() == char(-1));
			for (word i = 0; i < size; ++i)
				assert(ring[i + 1] == (i < count * 23 ? 1 : 2));
		}
	}
}

static void test_pass_hint()
{
	int pass{}, fbo{}, other{};
	uwp_draw::pass_hint<const int*, const int*> hint;
	auto matches = [&](unsigned id, const int* rp, const int* target)
	{
		return hint.matches(uwp_draw::pass_revision.load(std::memory_order_relaxed), id, rp, target);
	};
	assert(!matches(1, &pass, &fbo));
	hint = {uwp_draw::pass_revision.load(), 1, &pass, &fbo};
	assert(matches(1, &pass, &fbo));
	assert(!matches(0, &pass, &fbo) && !matches(2, &pass, &fbo));
	assert(!matches(1, &other, &fbo) && !matches(1, &pass, &other));
	uwp_draw::pass_revision.fetch_add(1, std::memory_order_relaxed);
	assert(!matches(1, &pass, &fbo)); // Same recording, interrupted pass.
	hint = {uwp_draw::pass_revision.load(), 2, nullptr, nullptr};
	assert(!matches(2, nullptr, nullptr));
}

static void test_index_binding()
{
	uwp_draw::index_binding<const int*> binding;
	int ring{}, other{};
	constexpr std::uint64_t capacity = 1ull << 20;
	for (unsigned width : {2u, 4u})
	{
		binding.invalidate();
		// Verify the first and last byte of every slice, including wraps.
		unsigned binds = 0;
		std::uint64_t base = UINT64_MAX;
		for (unsigned i = 0; i < 10'175; ++i)
		{
			const auto offset = (i * 256ull) % capacity;
			const unsigned count = 1 + (i % (256 / width));
			const auto cmd = binding.prepare(1, &ring, capacity, width, offset, count, true);
			if (cmd.bind)
			{
				++binds;
				base = cmd.offset;
			}
			assert(base + cmd.first * width == offset);
			assert(base + (cmd.first + count) * width - 1 == offset + count * width - 1);
		}
		assert(binds == 1);
		assert(binding.prepare(2, &ring, capacity, width, 64, 3, true).bind);
		assert(binding.prepare(2, &other, capacity, width, 64, 3, true).bind);
		assert(binding.prepare(2, &other, capacity, 6 - width, 64, 3, true).bind);
		binding.invalidate();
		assert(binding.prepare(2, &other, capacity, 6 - width, 64, 3, true).bind);
		const auto end = binding.prepare(2, &other, UINT32_MAX, width, (1ull << 32) - 2 * width, 1, true);
		assert(end.offset == 0 && end.first == (1ull << 32) / width - 2);
	}

	const auto raw = [&](unsigned id, unsigned width, std::uint64_t offset,
		unsigned count, bool direct = true, std::uint64_t size = 1ull << 20)
	{
		const auto cmd = binding.prepare(id, &ring, size, width, offset, count, direct);
		assert(cmd.bind && cmd.offset == offset && cmd.first == 0);
		assert(binding.prepare(1, &ring, capacity, 2, 64, 3, true).bind);
	};
	raw(1, 2, 64, 3, false); // Multi-range, fan or programmable blend
	raw(0, 2, 64, 3);
	raw(1, 0, 64, 3);
	raw(1, 1, 64, 3);
	raw(1, 2, 65, 3);
	raw(1, 4, 66, 3);
	raw(1, 4, 64, 0);
	raw(1, 4, 64, UINT32_MAX);
	raw(1, 4, capacity - 4, 2);
	raw(1, 2, capacity, 1);
	raw(1, 2, UINT64_MAX - 1, 1);
	raw(1, 4, (1ull << 34), 1, true, UINT64_MAX);
	raw(1, 4, 64, 1, true, 1ull << 32);
}

static void test_index_ranges()
{
	const auto triangles = [](unsigned n) { return n >= 3 ? (n - 2) * 3 : 0; };
	using uwp_draw::indexed_range_count;
	// Two four-index fans: the second starts at four in the raw upload,
	// or six when the uploader generated two independent triangle lists.
	static_assert(indexed_range_count(true, 4, 0, 8, triangles) == 4);
	static_assert(indexed_range_count(true, 4, 4, 8, triangles) == 4);
	static_assert(indexed_range_count(false, 4, 0, 12, triangles) == 6);
	static_assert(indexed_range_count(false, 4, 6, 12, triangles) == 6);
	for (unsigned n : {0u, 1u, 2u, 3u, 4u, 11u})
	{
		const auto first = indexed_range_count(true, n, 0, n + 5, triangles);
		assert(first == n && indexed_range_count(true, 5, first, n + 5, triangles) == 5);
		assert(indexed_range_count(false, n, 0, 64, triangles) == triangles(n));
	}
	// A shortened upload must not borrow indices from the next ring slice.
	static_assert(indexed_range_count(true, 4, 7, 8, triangles) == 1);
	static_assert(indexed_range_count(false, 4, 6, 9, triangles) == 3);
	static_assert(indexed_range_count(true, 4, 8, 8, triangles) == 0);
	static_assert(indexed_range_count(true, 4, 9, 8, triangles) == 0);
	static_assert(indexed_range_count(true, UINT32_MAX, UINT32_MAX - 1, UINT32_MAX, triangles) == 1);
}

struct attribute_block
{
	std::uint8_t attribute_stride = UINT8_MAX;
	bool from_zero{};
	unsigned calls{};
	auto calculate_required_range(unsigned first, unsigned count)
	{
		++calls;
		return from_zero ? std::pair{0u, first + count} : std::pair{first, count};
	}
};

static void test_indexed_span()
{
	using uwp_draw::indexed_span_valid;
	attribute_block data;
	std::array<attribute_block*, 16> blocks;
	blocks.fill(&data);
	constexpr unsigned domain = 1u << 20;
	assert(indexed_span_valid(0, 65536, blocks));
	assert(indexed_span_valid(0, domain, blocks));
	assert(indexed_span_valid(domain - 3, 3, blocks));
	assert(!indexed_span_valid(0, domain + 1, blocks));
	assert(!indexed_span_valid(0, 0, blocks));
	assert(!indexed_span_valid(2, UINT32_MAX - 1, blocks));
	assert(!data.calls);
	// The same crossing span fits for normal attributes. Extending all
	// blocks back to zero would wrap the layout's u32 byte sum.
	assert(indexed_span_valid(domain - 1, 65536, blocks));
	data.from_zero = true;
	assert(!indexed_span_valid(domain - 1, 65536, blocks));
}

static void test_stream_reuse()
{
	using namespace uwp_draw;
	struct stream
	{
		unsigned real_offset_address = 0x10000;
		unsigned attribute_stride = 32;
		bool single_vertex{};
		std::pair<unsigned, unsigned> vertex_range{};
	};
	stream data;
	for (unsigned first = 0; first < 1024; ++first)
	{
		data.vertex_range = {first, 8};
		assert(stream_address(data) == 0x10000 + 32 * first);
		data.vertex_range = {first / 4, 2};
		assert(stream_address(data) == 0x10000 + 32 * (first / 4));
		data.vertex_range = {0, 32};
		assert(stream_address(data) == 0x10000);
	}
	data.single_vertex = true;
	data.vertex_range = {12345, 0}; // Stale start from the previous array.
	assert(stream_address(data) == 0x10000);
	static_assert(refresh_lbp3_stream(4096, true, false, true));
	static_assert(!refresh_lbp3_stream(4097, true, false, true));
	static_assert(!refresh_lbp3_stream(128, false, false, false));
	static_assert(refresh_lbp3_stream(16384, false, true, false));
	static_assert(!refresh_lbp3_stream(16385, false, true, false));
	static_assert(!refresh_lbp3_stream(128, false, true, true));
}

static void test_fast_indices()
{
	using namespace uwp_draw;
	static_assert(native_list(false, 2, 3, 6) && native_list(false, 4, 3, 12));
	static_assert(!native_list(true, 2, 3, 6) && !native_list(false, 2, 3, 5));
	static_assert(!native_list(false, 4, UINT32_MAX, UINT32_MAX - 3u));
	static_assert(!native_list(false, 1, 3, 3) && !native_list(false, 4, 0, 0));

	// Stale input slots must not survive disabling an attribute that
	// remains declared by the program. Leave unrelated slots untouched.
	std::array<unsigned, 16> placement{};
	for (unsigned active = 0; active < 65536; ++active)
	{
		placement.fill(2);
		clear_disabled(placement, 0x9035, static_cast<std::uint16_t>(active));
		for (unsigned i = 0; i < 16; ++i)
			assert(placement[i] == ((0x9035 & ~active & (1u << i)) ? 0u : 2u));
	}

	// Compare against the scalar restart path. Include unaligned
	// sources and destinations, partial ranges, non-default markers,
	// high unsigned values, short output spans and the 32-bit sentinel.
	struct range { unsigned first, count; };
	using T = std::uint16_t;
	std::array<T, 260> input{};
	std::array<std::byte, 521> bytes{};
	std::array<T, 400> reference{}, accelerated{};
	unsigned hits = 0;
	for (unsigned trial = 0; trial < 4096; ++trial)
	{
		const auto n = 16 + trial % 245;
		const unsigned marker = trial % 3 == 0 ? UINT32_MAX : trial % 3 == 1 ? 65535 : 317;
		const auto offset = trial & 1u;
		for (unsigned i = 0; i < n; ++i)
		{
			input[i] = static_cast<T>((i + trial) % (6 + trial % 89) ? 14561u * i + trial : marker);
			bytes[offset + 2 * i] = static_cast<std::byte>(input[i] >> 8);
			bytes[offset + 2 * i + 1] = static_cast<std::byte>(input[i] & 255u);
		}
		const unsigned split = trial % n;
		std::array<range, 2> ranges{{{0, split}, {split, n - split}}};
		const unsigned limit = trial % 5 == 0 ? n / 2 : strip_capacity(n, 2);
		reference.fill(0x3a3a);
		accelerated = reference;
		unsigned cuts1{}, cuts2{};
		std::vector<unsigned> counts1, counts2;
		bool used = false;
		const auto read = [&](unsigned i) { assert(i < n); return input[i]; };
		const auto first = expand_restart_strips(std::span<T>(reference).subspan(1, limit),
			n, read, ranges, marker, cuts1, &counts1);
		const auto next = expand_restart_strips(std::span<T>(accelerated).subspan(1, limit),
			n, read, ranges, marker, cuts2, &counts2, std::span(bytes).subspan(offset, 2 * n), &used);
		assert(first.minimum == next.minimum && first.maximum == next.maximum && first.written == next.written);
		assert(cuts1 == cuts2 && counts1 == counts2 && reference == accelerated);
		hits += used;
	}
#if defined(__x86_64__) || defined(_M_X64)
	assert(hits > 2000);
#else
	assert(!hits);
#endif

	// Exercise every placement of cuts across two neighboring loads.
	// Incomplete runs, including extreme values beyond a cut, may not
	// affect the vertex span. Compare bridges and untouched guard words.
	constexpr unsigned n = 16;
	constexpr T marker = 0xabcd;
	std::array<range, 1> group{{{0, n}}};
	for (unsigned mask = 0; mask < (1u << n); ++mask)
	{
		for (unsigned i = 0; i < n; ++i)
		{
			input[i] = mask & (1u << i) ? marker : static_cast<T>(i * 4369u);
			bytes[2 * i + 1] = static_cast<std::byte>(input[i] >> 8);
			bytes[2 * i + 2] = static_cast<std::byte>(input[i] & 255u);
		}
		const auto read = [&](unsigned i) { assert(i < n); return input[i]; };
		reference.fill(0x3a3a);
		accelerated = reference;
		unsigned cuts1{}, cuts2{};
		bool used = false;
		const auto first = expand_restart_strips(std::span<T>(reference).subspan(1, strip_capacity(n, 2)),
			n, read, group, marker, cuts1);
		const auto next = expand_restart_strips(std::span<T>(accelerated).subspan(1, strip_capacity(n, 2)),
			n, read, group, marker, cuts2, nullptr, std::span(bytes).subspan(1, 2 * n), &used);
		assert(first.minimum == next.minimum && first.maximum == next.maximum && first.written == next.written);
		assert(cuts1 == cuts2 && cuts2 == static_cast<unsigned>(std::popcount(mask)) && reference == accelerated);
#if defined(__x86_64__) || defined(_M_X64)
		if (mask == 0x8888u) assert(used); // four independent triangles
#endif
	}

	// Force each packed run length and place both unsigned extremes in
	// every lane. An incomplete following run must affect neither bound.
	// Vary destination capacity across the fast-path threshold.
	for (unsigned length = 3; length <= 7; ++length)
	for (unsigned lane = 0; lane < length; ++lane)
	for (T extreme : {T{0}, T{65535}})
	{
		input.fill(marker);
		for (unsigned i = 0; i < length; ++i) input[i] = i == lane ? extreme : T{0x8000};
		input[length + 1] = static_cast<T>(~extreme);
		for (unsigned i = 0; i < n; ++i)
		{
			bytes[2 * i + 1] = static_cast<std::byte>(input[i] >> 8);
			bytes[2 * i + 2] = static_cast<std::byte>(input[i] & 255u);
		}
		for (unsigned limit : {length, 10u, 11u})
		{
			accelerated.fill(0x3a3a);
			unsigned cuts{};
			bool used = false;
			const auto result = expand_restart_strips(std::span<T>(accelerated).subspan(1, limit), n,
				[&](unsigned i) { assert(i < n); return input[i]; }, group, marker, cuts, nullptr,
				std::span(bytes).subspan(1, 2 * n), &used);
			assert(result.written == length && cuts == n - length - 1);
			assert(result.minimum == (extreme ? 0x8000u : 0u) && result.maximum == (extreme ? 65535u : 0x8000u));
			assert(accelerated[0] == 0x3a3a);
			for (unsigned i = 0; i <= limit; ++i)
				assert(accelerated[i + 1] == (i < length ? input[i] : 0x3a3a));
#if defined(__x86_64__) || defined(_M_X64)
			assert(used == (limit >= 11));
#endif
		}
	}
}

template <typename T>
static void test_restart_strips()
{
	using uwp_draw::strip_capacity;
	static_assert(!strip_capacity(2, sizeof(T)) && !strip_capacity(3, 3));
	static_assert(strip_capacity(3, sizeof(T)) == 3 && strip_capacity(7, sizeof(T)) == 9);
	static_assert(!strip_capacity(UINT32_MAX, sizeof(T)) && !strip_capacity(UINT32_MAX / sizeof(T), sizeof(T)));
	struct range { unsigned first, count; };
	constexpr T limit = static_cast<T>(-1);
	constexpr T guard = static_cast<T>(-17);
	const auto check = [&](const std::vector<T>& source, const std::vector<range>& ranges,
		unsigned marker, const std::vector<T>& expected, const std::vector<unsigned>& lengths, unsigned cuts)
	{
		assert(expected.size() <= strip_capacity(static_cast<unsigned>(source.size()), sizeof(T)));
		std::vector<T> output(expected.size() + 2, guard);
		std::vector<unsigned> counts;
		unsigned actual = UINT32_MAX;
		const auto expand = [&](unsigned capacity)
		{
			return uwp_draw::expand_restart_strips(std::span(output).subspan(1, capacity), source.size(),
				[&](unsigned i) { assert(i < source.size()); return source[i]; }, ranges, marker, actual, &counts);
		};
		const auto r = expand(static_cast<unsigned>(expected.size()));
		assert(r.written == expected.size() && actual == cuts && counts == lengths);
		assert(std::equal(expected.begin(), expected.end(), output.begin() + 1));
		assert(output.front() == guard && output.back() == guard);
		if (expected.empty()) assert(r.minimum > r.maximum);
		else
		{
			output[expected.size()] = guard;
			const auto bad = expand(static_cast<unsigned>(expected.size() - 1));
			assert(!bad.written && bad.minimum > bad.maximum && output[expected.size()] == guard);
		}
		return r;
	};
	// Leading, repeated and trailing markers, with a short discarded
	// run containing a value outside the actual attribute upload.
	const auto a = check({99, 99, 8, 9, 10, 99, 0, limit, 99, 12, 13, 14, 99}, {{0, 13}}, 99,
		{8, 9, 10, 10, 10, 12, 12, 13, 14}, {9}, 5);
	assert(a.minimum == 8 && a.maximum == 14);
	const auto b = check({2, 3, 4, 5, 99, limit, 7, 8}, {{0, 8}}, 99,
		{2, 3, 4, 5, 5, limit, limit, 7, 8}, {9}, 1);
	assert(b.minimum == 2 && b.maximum == limit);
	attribute_block block{16};
	assert(uwp_draw::indexed_span_valid(b.minimum, b.maximum - b.minimum + 1, std::array{&block}) == (sizeof(T) == 2));
	if constexpr (sizeof(T) == 2)
		check({2, limit, 4, 5}, {{0, 4}}, UINT32_MAX, {2, limit, 4, 5}, {4}, 0);
	// Every subdraw starts at even local parity, regardless of its
	// absolute offset in the generated upload. Keep zero-length ranges.
	check({3, 4, 5, 99, 6, 7, 8, 9, 10, 99, 11, 12, 13}, {{0, 3}, {3, 3}, {6, 7}}, 99,
		{3, 4, 5, 8, 9, 10, 10, 10, 11, 11, 12, 13}, {3, 0, 9}, 2);
	check({1, 2, limit, limit, 3, limit}, {{0, 6}}, limit, {}, {0}, 3);
	check({1, 2, 3}, {{1, UINT32_MAX}}, limit, {}, {}, 0);

	// Compare every marker placement against separately drawn strips.
	// Degenerate bridge triangles must never produce a visible primitive.
	using triangle = std::array<T, 3>;
	const auto triangles = [](const std::vector<T>& indices)
	{
		std::vector<triangle> out;
		unsigned run = 0;
		for (unsigned i = 0; i < indices.size(); ++i)
		{
			if (indices[i] == limit) { run = 0; continue; }
			if (++run < 3) continue;
			T a = indices[i - 2], b = indices[i - 1], c = indices[i];
			if (a == b || a == c || b == c) continue;
			out.push_back(run & 1u ? triangle{a, b, c} : triangle{b, a, c});
		}
		return out;
	};
	for (unsigned mask = 0; mask < (1u << 12); ++mask)
	{
		std::vector<T> source;
		for (unsigned i = 0; i < 12; ++i)
			source.push_back(mask & (1u << i) ? limit : static_cast<T>(20 + i));
		std::vector<T> output(strip_capacity(12, sizeof(T)));
		const std::array<range, 1> single{{{0, 12}}};
		unsigned cuts{};
		const auto r = uwp_draw::expand_restart_strips(std::span(output), source.size(),
			[&](unsigned i) { return source[i]; }, single, limit, cuts);
		assert(r.written <= output.size() && cuts == static_cast<unsigned>(std::popcount(mask)));
		output.resize(r.written);
		assert(triangles(source) == triangles(output));
	}
}

template <typename T>
static void test_expansion()
{
	using enum uwp_draw::expansion;
	struct range { unsigned first, count; };
	constexpr T guard = static_cast<T>(-19);
	constexpr T cut = static_cast<T>(-1);
	const auto check = [&](const std::vector<T>& source, const std::vector<range>& ranges,
		uwp_draw::expansion mode, bool restart, const std::vector<T>& expected, const std::vector<unsigned>& lengths)
	{
		std::vector<T> output(expected.size() + 2, guard);
		std::vector<unsigned> counts;
		const auto expand = [&](unsigned size)
		{
			return uwp_draw::expand_index_ranges(std::span(output).subspan(1, size), source.size(),
				[&](unsigned i) { assert(i < source.size()); return source[i]; }, ranges, mode, restart, 99, &counts);
		};
		const auto result = expand(expected.size());
		assert(result.written == expected.size() && counts == lengths);
		assert(std::equal(expected.begin(), expected.end(), output.begin() + 1));
		assert(output.front() == guard && output.back() == guard);
		if (!expected.empty())
		{
			output[expected.size()] = guard;
			const auto bad = expand(expected.size() - 1);
			assert(!bad.written && bad.minimum > bad.maximum);
			assert(output[expected.size()] == guard && output.back() == guard);
		}
		return result;
	};
	// A restart is not a vertex. The two quads need 12 slots even
	// with nine input elements, and only emitted vertices affect bounds.
	const auto split_quads = check({0, 1, 2, 3, 99, 4, 5, 6, 7}, {{0, 9}}, quads, true,
		{0, 1, 2, 2, 3, 0, 4, 5, 6, 6, 7, 4}, {12});
	assert(split_quads.minimum == 0 && split_quads.maximum == 7);
	const auto partial_quads = check({cut, 99, 1, 2, 3, 4, 8, cut, 9, 5, 6, 7, 8}, {{0, 8}, {8, 1}, {9, 4}}, quads, true,
		{1, 2, 3, 3, 4, 1, 5, 6, 7, 7, 8, 5}, {6, 0, 6});
	assert(partial_quads.minimum == 1 && partial_quads.maximum == 8);
	check({1, 2, 3, 4, 5, 6}, {{0, 3}, {3, 3}}, quads, false, {}, {0, 0});
	check({99, 4, 6, 7, 8, 9}, {{0, 6}}, quads, false, {99, 4, 6, 6, 7, 99}, {6});

	// Vulkan uses the first rim vertex for default fan provoking and
	// the second rim vertex for last-provoking flat shading.
	const std::vector<T> fan{99, 99, cut, 99, 4, 5, 6, 7, 99, 1, 2, 3};
	const auto rims = check(fan, {{0, 12}}, fan_first, true,
		{5, 6, 4, 6, 7, 4, 2, 3, 1}, {9});
	assert(rims.minimum == 1 && rims.maximum == 7);
	check(fan, {{0, 12}}, fan_last, true, {4, 5, 6, 4, 6, 7, 1, 2, 3}, {9});
	check(fan, {{0, 4}, {4, 4}, {8, 4}}, fan_first, true,
		{5, 6, 4, 6, 7, 4, 2, 3, 1}, {0, 6, 3});
	check({1, cut, 3, 4}, {{0, 4}}, fan_first, false, {cut, 3, 1, 3, 4, 1}, {6});

	// Generated array draws have no embedded markers or counts vector.
	const std::array<range, 2> parts{{{0, 5}, {5, 4}}};
	std::array<T, 15> output{};
	const auto generated = [&](uwp_draw::expansion mode)
	{
		return uwp_draw::expand_index_ranges(std::span<T>(output), 9, [](unsigned i) { return T(i); }, parts, mode, false, 0);
	};
	assert(generated(quads).written == 12);
	assert((output == std::array<T, 15>{0, 1, 2, 2, 3, 0, 5, 6, 7, 7, 8, 5}));
	assert(generated(fan_first).written == 15);
	assert((output == std::array<T, 15>{1, 2, 0, 2, 3, 0, 3, 4, 0, 6, 7, 5, 7, 8, 5}));
	const auto short_first = check({cut, 0, 1, 2}, {{0, 1}, {1, 3}}, fan_last, false, {0, 1, 2}, {0, 3});
	assert(short_first.minimum == 0 && short_first.maximum == 2);
	const auto empty = check({4, 6, 8}, {{0, 2}, {2, 1}}, fan_last, false, {}, {0, 0});
	assert(empty.minimum > empty.maximum);
	const auto pair = check({4, 6, 8, 2, 9, 3}, {{0, 3}, {3, 3}}, line_loop, false,
		{4, 6, 8, 4, 2, 9, 3, 2}, {4, 4});
	assert(pair.minimum == 2 && pair.maximum == 9);
	const auto restarted = check({99, 1, 2, 99, 3, 4, 5, 6}, {{0, 6}, {6, 2}}, line_loop, true,
		{1, 2, 1, cut, 3, 4, 3, 5, 6, 5}, {7, 3});
	assert(restarted.minimum == 1 && restarted.maximum == 6);
	check({0, 1, 2, 3, 4, 5, 6, 7}, {{0, 4}, {4, 4}}, fan_last, false,
		{0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7}, {6, 6});
	check({8, 7, 6, 1, 2, 3, 99, 4, 5, 6}, {{0, 1}, {1, 2}, {3, 7}}, fan_last, true,
		{1, 2, 3, 4, 5, 6}, {0, 0, 6});
	check({1, cut, 3, 99}, {{0, 4}}, fan_last, false, {1, cut, 3, 1, 3, 99}, {6});
	check({1, 2}, {{0, 0}, {0, 1}, {1, 1}}, fan_last, false, {}, {0, 0, 0});
	check({1, 2}, {{1, UINT32_MAX}}, line_loop, false, {}, {});
}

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

static void test_geometry()
{
	uwp_graphics::frame frame{};
	uwp_draw::geometry_batch batch;
	uwp_draw::geometry_work singles;
	singles.add(42);
	singles.add(3, 4);
	batch.record(frame, 1, false, singles);
	assert(frame.geometry_units == 54 && frame.geometry_peak == 42 && frame.geometry_draws == 2);
	assert(frame.geometry_passes == 1 && frame.geometry_run == 2);
	singles = {};
	singles.add(16, 6);
	batch.record(frame, 1, false, singles);
	assert(frame.geometry_units == 150 && frame.geometry_peak == 96 && frame.geometry_run == 3);
	batch.record(frame, 1, true, singles);
	assert(frame.geometry_passes == 2 && frame.geometry_run == 3 && batch.pass_draws == 1);
	batch.record(frame, 2, false, singles);
	assert(frame.geometry_passes == 3 && frame.geometry_run == 3 && batch.draws == 1);
	assert(batch.units == 96 && batch.same_recording(2) && !batch.same_recording(1));
	assert(!batch.ready(frame, 2, 1));
	assert(!batch.same_recording(0));

	// A single large instanced draw can cross the work budget. Count the
	// full range in 64 bits, even when one guest clause has no siblings.
	uwp_draw::geometry_work large;
	large.add(65'536, 65'536);
	frame = {};
	batch.record(frame, 3, true, large);
	assert(frame.geometry_units == (1ull << 32) && frame.geometry_peak == frame.geometry_units);
	assert(batch.ready(frame, 0, 0));
	batch.feedback = true;
	assert(!batch.ready(frame, 2, 1));
	batch.feedback = false;
	frame.dense_splits = 2;
	assert(!batch.ready(frame, 2, 1));

	// Same draw count as a busy scene. Only a persistently dense and late
	// workload can use early cuts at 2,048. A submit for any other reason
	// invalidates that request and starts a fresh per-recording budget.
	frame = {};
	singles = {};
	singles.add(8);
	unsigned recording = 10;
	for (unsigned i = 1; i <= 10'175; ++i)
	{
		batch.record(frame, recording, false, singles);
		if (i == 2048)
		{
			assert(!batch.ready(frame, 2, 0));
			assert(!batch.ready(frame, 1, 1));
			assert(batch.ready(frame, 2, 1));
			++recording; // Example normal upload submit.
			assert(!batch.same_recording(recording));
		}
		if (batch.ready(frame, 2, 1) && batch.same_recording(recording))
		{
			assert(i == 4096 || i == 6144);
			++frame.dense_splits;
			++recording;
		}
	}
	assert(frame.geometry_draws == 10'175 && frame.geometry_units == 10'175 * 8);
	assert(frame.geometry_run == 4'031 && frame.geometry_passes == 4);
	assert(frame.dense_splits == 2 && !frame.batches);
	{
		auto second = batch;
		auto prior = frame;
		prior.dense_splits = 1;
		second.units = 0;
		second.draws = 2048;
		assert(second.ready(prior, 2, 1, 4096));
		assert(!second.ready(prior, 2, 1, 19000));
		second.draws = 4096;
		assert(second.ready(prior, 2, 1, 19000));
		assert(!second.ready(frame, 2, 1, 19000));
		prior.dense_splits = 2;
		prior.geometry_draws = 8192;
		second.units = 524288;
		second.draws = 3072;
		assert(second.ready(prior, 2, 1, 11275));
		assert(!second.ready(prior, 1, 1, 11275));
		assert(!second.ready(prior, 2, 0, 11275));
		assert(!second.ready(prior, 2, 1, 10239));
		second.feedback = true;
		assert(!second.ready(prior, 2, 1, 11275));
		second.feedback = false;
		second.draws--;
		assert(!second.ready(prior, 2, 1, 11275));
		second.draws++;
		prior.dense_splits++;
		assert(!second.ready(prior, 2, 1, 11275));
	}

	frame = {};
	for (unsigned i = 1; i <= 8192; ++i)
	{
		batch.record(frame, recording, false, singles);
		assert(batch.ready(frame, 0, 0) == (i == 8192));
	}
	assert(frame.geometry_passes == 1 && frame.geometry_run == 8192);
}

static void test_mixed_clause()
{
	using scheduler = uwp_graphics::scheduler;
	using action = scheduler::clause_action;
	for (const auto bytes : {scheduler::stream_bytes, scheduler::large_upload / 2, scheduler::large_upload})
	{
		scheduler s;
		if (bytes == scheduler::stream_bytes)
		{
			s.previous_stream = true;
			s.stream_frames = 1;
		}
		s.uploaded(7, bytes, scheduler::upload_type::plain);
		uwp_draw::geometry_batch batch;
		uwp_draw::geometry_work work;
		for (unsigned i = 0; i < 32; ++i) work.add(8);
		const auto choose = [&](bool open)
		{
			return s.after_clause(batch, 7, [open] { return open; });
		};
		for (unsigned i = 0; i < 256; ++i)
		{
			s.drew([] { return 1; });
			batch.record(s.current, 7, false, work);
			if (i < 255) assert(choose(true) == action::none);
		}
		// Both hints qualify at 8192 ranges. Only the pass determines
		// which can be used, and selection spends neither budget.
		assert(s.upload_ready() && choose(true) == action::dense);
		assert(choose(false) == action::upload);
		assert(!s.current.batches && !s.current.dense_splits);
		batch.feedback = true;
		assert(choose(true) == action::none && choose(false) == action::none);
		batch.feedback = false;
		assert(s.after_clause(batch, 8, [] { return true; }) == action::none);
		assert(!s.at_closed_upload(7, scheduler::upload_point::after_clause, false, true));
		assert(s.at_closed_upload(7, scheduler::upload_point::after_clause, false, false));
		assert(choose(true) == action::none && choose(false) == action::none);
	}
}

static void test_streaming_geometry()
{
	using scheduler = uwp_graphics::scheduler;
	using action = scheduler::clause_action;
	using type = scheduler::upload_type;
	using uwp_draw::geometry_batch;
	scheduler s;
	s.observe_submission(1000, 0);
	const auto complete = [](scheduler& x, unsigned elapsed, unsigned idle, unsigned draws = 9600)
	{
		x.current.draws = x.current.geometry_draws = draws;
		x.observe_submission(x.previous_submit + elapsed, x.previous_idle + idle);
		x.next_frame(true, false);
	};
	const auto check = [](scheduler x, unsigned n, bool open = true, unsigned recording = 17)
	{
		geometry_batch batch;
		batch.recording = recording;
		batch.draws = n;
		batch.units = n * 128u;
		x.pending = x.current.draws = x.current.geometry_draws = n;
		return x.after_clause(batch, 17, [open] { return open; });
	};
	complete(s, 37'000, 900);
	assert(check(s, 2048) == action::none);
	complete(s, 34'000, 0);
	assert(!s.active() && !s.remaining && !s.busy_frames);
	assert(check(s, 2047) == action::none);
	assert(check(s, 2048) == action::pressure);
	assert(check(s, 2048, false) == action::none);
	assert(check(s, 2048, true, 16) == action::none);
	assert(check(s, 8192) == action::dense);
	auto second = s;
	second.current.dense_splits = 1;
	assert(check(second, 3199) == action::none);
	assert(check(second, 3200) == action::none);
	// Leave the second slot for a burst in the latter part of the pass.
	geometry_batch next{};
	next.recording = 17;
	next.draws = 4500;
	next.units = 700000;
	second.pending = next.draws;
	second.current.geometry_draws = second.current.draws = 6000;
	const auto select = [&] { return second.after_clause(next, 17, [] { return true; }); };
	assert(select() == action::none);
	second.uploaded(17, 636864, type::plain);
	assert(select() == action::lead);
	second.submitted();
	second.pending = next.draws;
	second.current.geometry_draws = second.current.draws = 8192;
	assert(select() == action::pressure);
	second.current.dense_splits = 2;
	assert(check(second, 8192) == action::none);
	for (auto elapsed : {33'999u, 125'001u})
	{
		auto other = s;
		complete(other, elapsed, 0);
		assert(!other.dense_pressure && check(other, 2048) == action::none);
	}
	auto other = s;
	complete(other, 36'000, 3'600);
	assert(!other.dense_pressure);
	other = s;
	complete(other, 36'000, 0, 8191);
	assert(!other.dense_pressure);
	other = s;
	other.observe_submission(s.previous_submit + 35'000, 0);
	assert(!other.dense_pressure);
	other = s;
	other.next_frame(false, true);
	assert(!other.dense_pressure && !other.dense_frames);

	// First upload after sustained geometry, before a stream history
	// exists. A reused recording ID alone cannot authorize a split.
	s.uploaded(17, (512u << 10) - 1, type::plain);
	assert(check(s, 256) == action::none);
	s.uploaded(17, 1, type::plain);
	assert(check(s, 255) == action::none);
	assert(check(s, 256) == action::lead && check(s, 256, false) == action::lead);
	assert(check(s, 256, true, 18) == action::none);
	s.uploaded(18, 3'618'760, type::swap);
	assert(check(s, 256) == action::none);
	s.uploaded(17, 3'618'760, type::swap);
	assert(check(s, 256) == action::lead && !s.upload_ready(true));
	assert(!s.current.batches && !s.current.dense_splits);
	s.current.stream_leads = 1;
	assert(check(s, 256) == action::none);
	s.next_frame(true, false);
	assert(!s.current.stream_leads && !s.upload_bytes);

	// Texture-heavy short passes never need 4096 geometry draws.
	s = {};
	s.current.texture_us = 22'000;
	s.current.host_upload_bytes = 11'059'200;
	complete(s, 54'000, 21'000, 330);
	s.uploaded(17, 3'686'400, type::swap);
	s.current.texture_bind_us = 7'999;
	assert(check(s, 96) == action::none);
	s.current.texture_bind_us++;
	assert(check(s, 95) == action::none && check(s, 96) == action::lead);
	s.current.dense_splits = 2;
	assert(check(s, 96) == action::none);
	s.current.dense_splits = 0;
	s.current.texture_bind_us = 0;
	s.costly_frames = 2;
	assert(check(s, 96) == action::lead && check(s, 96, false) == action::upload);
	s.submitted();
	assert(check(s, 256) == action::none);
}

static void test_compiled_transforms()
{
	struct fake_heap
	{
		std::array<unsigned char, 8192> memory{};
		std::size_t bytes{}, maps{}, unmaps{};
		std::size_t alloc_bytes(std::size_t requested)
		{
			bytes = requested;
			return 65536u + 16u;
		}
		void* map(std::size_t start, std::size_t length)
		{
			assert(start == 65552 && bytes == length && bytes <= memory.size());
			++maps;
			return memory.data();
		}
		void unmap() { ++unmaps; }
	} heap;
	using ids = std::span<const std::uint16_t>;
	std::uint64_t offset = 88;
	std::array<std::uint16_t, 468> source{};
	for (unsigned i = 0; i < source.size(); ++i)
		source[i] = static_cast<std::uint16_t>((i * 61) % source.size());
	for (int n = -1; n <= 468; ++n)
	{
		bool encoded = false;
		const auto before = heap.maps;
		const bool indexed = n == -1;
		const auto list = ids(source).first(indexed ? 3 : n);
		const auto size = uwp_draw::upload_transforms(heap, heap, offset, indexed, list,
			[&](void* destination, ids indices)
			{
				assert(destination == heap.memory.data() && !encoded);
				assert(indices.size() == (indexed ? 0u : list.size()));
				for (unsigned i = 0; i < indices.size(); ++i) assert(indices[i] == source[i]);
				encoded = true;
			});
		assert(size == (indexed ? 8192u : list.size() * 16u));
		assert(encoded == !!size && heap.maps == heap.unmaps && heap.maps == before + !!size);
		assert(offset == (size ? 65552u : 88u));
		offset = 88;
	}
}

static void test_scene_pressure()
{
	using scheduler = uwp_graphics::scheduler;
	using action = scheduler::clause_action;
	scheduler s{};
	s.observe_submission(1, 0);
	const auto complete = [](scheduler& state, unsigned draws, unsigned time = 38'000, unsigned idle = 200,
		unsigned uploaded = 0, unsigned setup = 10'000)
	{
		state.current.draws = state.current.geometry_draws = draws;
		state.current.geometry_units = draws * 252u;
		state.current.host_upload_bytes = uploaded;
		state.current.setup_us = setup;
		state.current.vertex_us = 6'000;
		state.observe_submission(state.previous_submit + time, state.previous_idle + idle);
		state.next_frame(true, false);
	};
	complete(s, 8722);
	assert(s.geometry_pressure == 1);
	complete(s, 7231);
	assert(!s.dense_pressure && !s.remaining && s.geometry_pressure == 2);
	uwp_draw::geometry_batch b{};
	b.draws = s.pending = s.current.draws = s.current.geometry_draws = 2048;
	b.recording = 9;
	b.units = 384u << 10;
	const auto select = [&](bool open = true) { return s.after_clause(b, 9, [open]{ return open; }); };
	assert(select() == action::paced && select(false) == action::none);
	b.recording = 8;
	assert(select() == action::none);
	b.recording = 9;
	b.feedback = true;
	assert(select() == action::none);
	b.feedback = false;
	--b.draws;
	assert(select() == action::none);
	++b.draws;
	--b.units;
	assert(select() == action::none);
	++b.units;
	++s.current.dense_splits;
	s.current.geometry_draws = 7231 - 7231 / 4 - 1;
	assert(select() == action::none);
	++s.current.geometry_draws;
	assert(select() == action::paced);
	s.current.batches = 1;
	assert(select() == action::none);
	s.current.batches = 0;
	s.uploaded(9, 636864, scheduler::upload_type::plain);
	s.current.draws = s.current.geometry_draws;
	assert(select() == action::lead);
	s.current.dense_splits = 2;
	assert(select() == action::none);
	for (unsigned reject = 0; reject < 6; ++reject)
	{
		auto p = s;
		complete(p, reject == 0 ? 6143u : 7300u, reject == 1 ? 33'999u : reject == 2 ? 125'001u : 38'000u,
			reject == 3 ? 3800u : 0u, reject == 4 ? scheduler::stream_bytes : 0u, reject == 5 ? 6999u : 9000u);
		assert(!p.geometry_pressure);
	}
	s.next_frame(false, true);
	assert(!s.geometry_pressure);
}

static void test_infamous_street()
{
	using scheduler = uwp_graphics::scheduler;
	scheduler s{};
	s.infamous = true;
	s.observe_submission(1, 0);
	// Busy, low-upload street samples. The generic ~10k draw hint
	// leaves two optional target changes alongside the dense kicks.
	for (unsigned i = 0; i < 2; ++i)
	{
		s.current.draws = s.current.geometry_draws = 10'359;
		s.current.geometry_units = 2'664'674;
		s.current.setup_us = 14'600;
		s.current.vertex_us = 7'560;
		s.observe_submission(s.previous_submit + 52'563, s.previous_idle + 250);
		s.next_frame(true, false);
	}
	assert(s.remaining == 3 && s.geometry_pressure == 2 && s.dense_pressure == 2);
	s.current.dense_splits = s.current.early_dense = 1;
	s.current.geometry_draws = 1024 + 1540;
	s.pending = 1540;
	s.first_draw = 10'000;
	for (unsigned prior : {0u, 1u})
	{
		auto x = s;
		x.current.batches = x.current.target_splits = prior;
		assert(!x.at_target_change(17'700));
		assert(x.current.dense_deferrals == 1 && x.pending == 1540 && x.current.batches == prior);
		assert(!x.at_target_change(21'999));
		assert(x.at_target_change(22'000));
		assert(!x.pending && x.current.batches == prior + 1);
	}
	const auto ordinary = [&](auto edit)
	{
		auto x = s;
		edit(x);
		assert(x.at_target_change(17'700));
		assert(!x.current.dense_deferrals && x.current.batches == 1);
	};
	ordinary([](auto& x) { x.infamous = false; });
	ordinary([](auto& x) { x.remaining = 8; });
	ordinary([](auto& x) { x.geometry_pressure = 1; });
	ordinary([](auto& x) { x.dense_pressure = 1; });
	ordinary([](auto& x) { x.current.early_dense = 0; });
	ordinary([](auto& x) { x.current.queries[0] = 1; });
	ordinary([](auto& x) { x.upload_bytes = 1; });
	ordinary([](auto& x) { x.current.host_upload_bytes = 512u << 10; });
	ordinary([](auto& x) { x.current.skipped_draws = 1; });
	ordinary([](auto& x) { x.pending = 2048; });
	ordinary([](auto& x) { x.current.geometry_draws = x.previous_draws * 2 / 3; });
	ordinary([](auto& x) { x.previous_draws = 12'288; });
}

static void test_infamous_spacing()
{
	using scheduler = uwp_graphics::scheduler;
	using action = scheduler::clause_action;
	const auto warm = [](scheduler& s, unsigned draws = 9216)
	{
		s.current.draws = s.current.geometry_draws = draws;
		s.current.geometry_units = draws * 320u;
		s.current.setup_us = 9900;
		s.current.vertex_us = 6200;
		s.observe_submission(s.previous_submit + 36'000, s.previous_idle + 300);
		s.next_frame(true, false);
	};
	scheduler s{};
	s.infamous = true;
	s.observe_submission(1, 0);
	warm(s);
	assert(!s.space_geometry(1000));
	warm(s);
	assert(s.space_geometry(1000));
	const auto replay = [](scheduler x, unsigned draws)
	{
		std::array<unsigned, 2> kicks{};
		uwp_draw::geometry_batch b{};
		unsigned recording = 1;
		for (unsigned i = 1; i <= draws; ++i)
		{
			++x.pending;
			++x.current.draws;
			uwp_draw::geometry_work work{};
			work.add(320);
			b.record(x.current, recording, false, work);
			assert(x.after_clause(b, recording + 1, []{ return true; }) == action::none);
			assert(x.after_clause(b, recording, []{ return false; }) == action::none);
			const auto a = x.after_clause(b, recording, []{ return true; });
			if (a == action::none) continue;
			assert(a == action::pressure || a == action::paced || a == action::dense);
			assert(x.current.dense_splits < kicks.size());
			kicks[x.current.dense_splits++] = i;
			x.submitted();
			++recording;
		}
		return kicks;
	};
	const auto plan = replay(s, 9216);
	assert(plan[0] == 3072 && plan[1] == 8064);
	auto ordinary = s;
	ordinary.infamous = false;
	const auto previous = replay(ordinary, 9216);
	assert(previous[0] == 1024 && previous[1] == 6912);
	assert(plan[1] - plan[0] < previous[1] - previous[0]);
	assert(9216 - plan[1] == (9216 - previous[1]) / 2);
	assert(!s.space_geometry(4u << 20));
	for (unsigned reject = 0; reject < 8; ++reject)
	{
		auto x = s;
		if (!reject) x.current.host_upload_bytes = 512u << 10;
		if (reject == 1) x.current.batches = 1;
		if (reject == 2) x.current.stream_leads = 1;
		if (reject == 3) x.remaining = 1;
		if (reject == 4) x.geometry_pressure = 1;
		if (reject == 5) x.dense_pressure = 1;
		if (reject == 6) warm(x, 10'240);
		if (reject == 7) warm(x, 8191);
		assert(!x.space_geometry(1024));
	}
	warm(s, 10'239);
	assert(replay(s, 10'239)[1] == 8192);
	warm(s, 8192);
	assert(replay(s, 8192)[1] == 7168);
	// 7,901 and 8,032 draws occurred in sections that could never
	// trigger the 8,192-draw rule. Require a repeated compact workload
	// and check both the remaining tail and the longest recording.
	for (const unsigned draws : {7168u, 7234u, 7842u, 7901u, 8032u, 8191u})
	{
		auto x = s;
		warm(x, draws);
		assert(!x.space_geometry(1024));
		warm(x, draws);
		assert(x.space_geometry(1024));
		const auto paced = replay(x, draws);
		assert(paced[0] == (std::max)(3072u, draws * 2 / 5) && paced[1] == draws - draws / 8);
		auto other = x;
		other.infamous = false;
		const auto normal = replay(other, draws);
		assert(normal[0] == 2048 && normal[1] == draws - draws / 4);
		assert(paced[1] - paced[0] <= normal[1] - normal[0]);
		assert(draws - paced[1] <= (draws - normal[1]) / 2);
		other = x;
		other.current.host_upload_bytes = 512u << 10;
		assert(!other.space_geometry(1024));
		warm(other, draws);
		assert(!other.compact_pressure);
		x.next_frame(false, false);
		assert(!x.compact_pressure && !x.space_geometry(1024));
	}
	warm(s, 7167);
	warm(s, 7167);
	assert(!s.space_geometry(1024));
	s.next_frame(false, true);
	assert(!s.space_geometry(1024));
}

static void test_sampler_resolution()
{
	using uwp_graphics::sampler_checks;
	const sampler_checks state{22, 45, 0x8005, 0x3};
	assert(state.unchanged(22, 45, 0x8005, 2, 1, 4));
	assert(!state.unchanged(0, 45, 1, 0, 0, 0));
	assert(!state.unchanged(23, 45, 1, 0, 0, 0));
	assert(!state.unchanged(22, 46, 1, 0, 0, 0));
	assert(!state.unchanged(22, 45, 1, 0x8000, 1, 0));
	assert(!state.unchanged(22, 45, 1, 0, 1, 2));
	assert(!state.unchanged(22, 45, 3, 0, 1, 0));
	assert(!state.unchanged(22, 45, 1, 0, 5, 0));

	// A bypass must match both output and state of the original resolver.
	// Dirty slots outside the active mask still invalidate a future hit.
	for (unsigned lanes = 0; lanes < 16; ++lanes)
	for (unsigned used = 0; used < 16; ++used)
	for (unsigned dirty = 0; dirty < 16; ++dirty)
	{
		const sampler_checks before{1, 2, lanes, lanes};
		for (bool vertex : {false, true})
		{
			auto reference = before;
			const auto fs = vertex ? 0 : used, vs = vertex ? used : 0;
			const auto fd = vertex ? 0 : dirty, vd = vertex ? dirty : 0;
			const bool clean = reference.reusable(1, 2, false, fs, fd, vs, vd);
			const bool unchanged = before.unchanged(1, 2, fs, fd, vs, vd);
			assert(unchanged == (clean && reference.fragment == lanes && reference.vertex == lanes));
		}
	}
}

static void test_mk_materials()
{
	using namespace uwp_mk_draw;
	uwp_rsx::reflection_sampling settings;
	for (auto title : {"BLUS30522", "BLES01132", "NPUB30668", "NPEB00847", "BLUS30902", "BLES01508"})
	{
		settings.begin(title, false, 150);
		assert(settings.mk9 && settings.materials_enabled() && !settings.sky_enabled && !settings.enabled);
	}
	settings.begin("BCUS98148", true, 100);
	assert(!settings.mk9 && !settings.materials_enabled() && !settings.sky_enabled && settings.enabled);
	settings.begin("BLUS30523", true, 100);
	assert(!settings.mk9 && !settings.materials_enabled() && !settings.sky_enabled && !settings.enabled);

	std::array<word, 8> regs{0x800000, 2, 3, 4, 5, 6, 7, 8};
	const auto capture = [&] { return sampler_recipe::capture(regs.data(), 9, 10, 11, 12, 13, -0.5f); };
	sampler_recipe slot{};
	const auto initial = capture();
	assert(!slot.matches(0, initial) && !slot.matches(1, initial));
	slot = {initial, 1};
	// A new image with the same sampler state still goes through live
	// image lookup. A missing or replaced sampler always forces setup.
	regs[0] += 0x4000;
	assert(slot.matches(1, capture()));
	assert(!slot.matches(0, capture()) && !slot.matches(2, capture()));
	for (unsigned i = 1; i < regs.size(); ++i)
	{
		++regs[i];
		assert(!slot.matches(1, capture()));
		--regs[i];
	}
	for (unsigned i = 7; i < initial.size(); ++i)
	{
		auto dirty = initial;
		dirty[i] ^= 1;
		assert(!slot.matches(1, dirty));
	}
	slot.sampler = 0;
	assert(!slot.matches(1, capture()));

	const auto direct = [&](word mips, word control3)
	{
		return sampler_recipe::capture(regs.data(), 9, control3, 11, 12, 13, -0.5f, mips);
	};
	regs[1] = (8u << 16) | 2u;
	regs[6] = (16u << 16) | 16u;
	slot = {direct(5, 8192), 1};
	regs[1] = (6u << 16) | 2u;
	regs[6] = (16u << 16) | 8u;
	assert(slot.matches(1, direct(5, 256)));
	assert(!slot.matches(1, direct(4, 256)));
	assert(!slot.matches(2, direct(5, 256)));
	assert(!slot.matches(1, capture()));
	++regs[5];
	assert(!slot.matches(1, direct(5, 256)));

	std::atomic<std::uint64_t> aggregate{};
	for (unsigned i = 0; i < 10000; ++i) probe(i < 9800);
	assert(aggregate.load() == 0);
	flush(aggregate);
	flush(aggregate);
	assert(aggregate.load() == ((std::uint64_t{9800} << 32) | 10000));
	activity counters{};
	counters.publish();
	counters.resolved(0x803f, 0x8030);
	counters.resolved(0x7, 0);
	assert(snapshot() == sample{});
	counters.uploads = 5;
	counters.invalid = 1;
	counters.direct = 3;
	counters.reused = 2;
	counters.deferred = 1;
	counters.missing = 1;
	counters.publish();
	assert((snapshot() == sample{10, 7, 5, 1, 3, 2, 1, 1}));
	activity{}.publish();
}

int main()
{
	test_mk_materials();
	test_sampler_resolution();
	{
		uwp_graphics::frame frame{};
		uwp_draw::geometry_batch batch{};
		batch.units = 363000;
		batch.draws = 1024;
		assert(!batch.ready(frame, 1, 1) && !batch.ready(frame, 2, 0));
		assert(batch.front_loaded(frame, 2, 1) && batch.ready(frame, 2, 1));
		batch.feedback = true;
		assert(!batch.ready(frame, 2, 1));
		batch.feedback = false;
		frame.dense_splits = 1;
		assert(!batch.ready(frame, 2, 1));
	}
	test_compiled_transforms();
	test_scene_pressure();
	test_infamous_street();
	test_infamous_spacing();
	test_pass_hint();
	test_array_layout();
	test_moving_layout();
	test_regular_upload();
	test_index_binding();
	test_index_ranges();
	test_indexed_span();
	test_stream_reuse();
	test_fast_indices();
	test_restart_strips<std::uint16_t>();
	test_restart_strips<std::uint32_t>();
	test_expansion<std::uint16_t>();
	test_expansion<std::uint32_t>();
	test_geometry();
	test_mixed_clause();
	test_streaming_geometry();
	test_boundaries();
	test_values();
	test_reloads();
	test_view_changes();
	workload(1);
	workload(8);
}
