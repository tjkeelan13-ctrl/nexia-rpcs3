#include "uwp_graphics.h"
#include "uwp_rsx_transfer.h"
#include "uwp_rsx_protection.h"
#include <array>
#include <cassert>
#include <cmath>
#include <algorithm>
#include <utility>
#include <vector>

static void test_texture_protection()
{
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
	assert(!apply(3) && !searches);
	p.begin("BCUS98372");
	assert(apply(3) && apply(0));
	assert(p.immediate == 2 && p.conflicts == 1 && searches == 2 && writes == 2);
	p.begin("BCUS98148");
	assert(!apply(0) && !p.immediate && !p.conflicts && searches == 2 && writes == 2);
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
		assert(hud.candidate && hud.draws == 1);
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
	r.begin("BCUS98245", true, 100);
	hud.draw(true, 8, true, false, true);
	assert(!hud.enabled && !hud.draws && !hud.refreshed && !hud.refreshed_bytes);
	assert(cache.find_vertex_range(0x1000, 128));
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

int main()
{
	test_hud_streams();
	test_texture_protection();
	test_pipeline_burst();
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
}
