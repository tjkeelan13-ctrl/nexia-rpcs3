#include "uwp_retirement.h"
#include "uwp_output.h"
#include "uwp_graphics.h"
#include "uwp_shader_cache.h"
#include "uwp_scene_prediction.h"
#include <memory>
#include "uwp_compile_work.h"
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>

int main()
{
	using cache = uwp_shader::driver_cache;
	const auto hash = [](std::string_view path, auto& digest)
	{
		assert(path == "D:/cache/ABCD12345/ppu-x/shaders_cache/dzn_pipeline_cache.bin");
		digest.fill(0x9a);
		return true;
	};
	const std::string original = "D:/cache/ABCD12345/ppu-x/shaders_cache/dzn_pipeline_cache.bin";
	const auto local = cache::path("Q:/rpcs3/", original, hash);
	assert(local == "Q:/rpcs3/driver-cache/9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a.bin");
	assert(cache::path("", original, hash).empty() && cache::path("Q:/", "", hash).empty());
	assert(cache::path("Q:/", original, [](auto, auto&) { return false; }).empty());
	static_assert(cache::fits(cache::max_file, cache::max_total - cache::max_file, cache::reserve + cache::max_file));
	static_assert(!cache::fits(1, cache::max_total - 4095, UINT64_MAX));
	static_assert(!cache::fits(1, 0, cache::reserve + 4095));
	static_assert(!cache::fits(1, UINT64_MAX, UINT64_MAX));
	static_assert(!cache::fits(0, 0, UINT64_MAX) && !cache::fits(cache::max_file + 1, 0, UINT64_MAX));
	for (unsigned test = 0; test < 8; ++test)
	{
		unsigned attempts = 0;
		const bool newer = test & 4;
		const auto restore = [&](const std::string& path, std::uint64_t limit)
		{
			const bool legacy = path == original;
			assert(path == local || legacy);
			assert(limit == (legacy ? cache::legacy_limit : cache::max_file));
			assert(legacy == (attempts == 0 ? newer : !newer));
			++attempts;
			return test & (legacy ? 2 : 1);
		};
		assert(cache::restore(local, original, newer, restore) == bool(test & 3));
		assert(attempts == ((test & (newer ? 2 : 1)) ? 1u : 2u));
	}

	// Sustained pressure only, per-renderer budget, and balanced waiters
	// through success, early stop and nested compiler lifetimes.
	uwp_graphics::optimizer_relief relief{};
	{
		uwp_work::optimizer_wait a;
		a.begin();
		a.begin();
		assert(uwp_work::memory_waiters == 1 && uwp_work::memory_stalls == 1);
		{
			uwp_work::optimizer_wait b;
			b.begin();
			assert(uwp_work::memory_waiters == 2);
		}
		assert(uwp_work::memory_waiters == 1);
	}
	assert(uwp_work::memory_waiters == 0 && uwp_work::memory_stalls == 2);
	// Background work can make steady progress while three other workers
	// wait. Only a sustained complete stop can trigger bounded reclamation.
	assert(!relief.target(false, 512, 4, 10));
	assert(!relief.target(true, 512, 4, 400'000));
	assert(!relief.target(false, 512, 4, 800'000));
	assert(!relief.target(true, 512, 4, 900'000));
	assert(!relief.target(true, 512, 5, 2'400'000));
	assert(!relief.target(true, 512, 5, 3'899'999));
	assert(relief.target(true, 512, 5, 3'900'000) == 256);
	assert(!relief.target(true, 512, 5, 8'899'999));
	assert(!relief.target(true, 512, 5, 8'900'000));
	assert(relief.target(true, 512, 5, 10'400'000) == 192);
	assert(!relief.target(true, 512, 5, 20'000'000));
	assert(!relief.target(true, 512, 5, 22'000'000));
	uwp_graphics::optimizer_relief fresh{};
	assert(!fresh.target(true, 0, 1, 1));
	assert(!fresh.target(true, 256, 1, 900'000));
	assert(!fresh.target(true, 512, 1, 1'000'000));
	assert(fresh.target(true, 512, 1, 2'500'000) == 256);
	uwp_graphics::pipeline_budget budget{};
	unsigned probes = 0;
	std::uint64_t used = 3107, cap = 5120;
	const auto sample = [&](auto& value)
	{
		++probes;
		value = cap << 20;
		return used << 20;
	};
	assert(budget.normal(false, 512, 0, 1280, sample) == 512);
	assert(budget.normal(true, 256, 0, 1280, sample) == 256);
	assert(budget.normal(true, 0, 0, 1280, sample) == 0 && !probes);
	assert(budget.normal(true, 512, 1, 1280, sample) == 1024);
	used = 3500;
	assert(budget.normal(true, 512, 500'000, 1280, sample) == 1024 && probes == 1);
	assert(budget.normal(true, 512, 500'001, 1280, sample) == 1024 && probes == 2);
	used = 3727;
	assert(budget.normal(true, 512, 1'000'001, 1280, sample) == 1024);
	used = 3745;
	assert(budget.normal(true, 512, 1'500'001, 1280, sample) == 768);
	used = 3780;
	assert(budget.normal(true, 512, 2'000'001, 1280, sample) == 512);
	used = 3500;
	assert(budget.normal(true, 512, 2'500'001, 1280, sample) == 768);
	used = 2656;
	assert(budget.normal(true, 512, 3'000'001, 1280, sample) == 1152);
	assert(budget.normal(true, 512, 3'000'002, 1280, sample, true) == 512);
	assert(budget.normal(true, 512, 3'000'003, 1280, sample) == 512);
	used = 3107;
	assert(budget.normal(true, 512, 3'500'001, 2048, sample) == 512);
	used = 0;
	assert(budget.normal(true, 512, 4'000'001, 1280, sample) == 512);
	cap = 4096;
	used = 100;
	assert(budget.normal(true, 512, 4'500'001, 1280, sample) == 512);

	static_assert(cache::keep_baseline(32u << 20, 1408, 1280));
	static_assert(!cache::keep_baseline(33u << 20, 2048, 1280));
	static_assert(!cache::keep_baseline(1, 1407, 1280));
	static_assert(!cache::keep_baseline(1, 2048, 2048));
	std::size_t written = 0, pieces = 0;
	const auto pass = [&](std::size_t offset, std::size_t length)
	{
		assert(offset == written && length && length <= cache::chunk);
		written += length;
		++pieces;
		return length;
	};
	const auto never = [] { return false; };
	assert(cache::write_snapshot(2 * cache::chunk + 1, pass, never));
	assert(pieces == 3 && written == 2 * cache::chunk + 1);
	assert(!cache::write_snapshot(0, pass, never));
	assert(!cache::write_snapshot(cache::legacy_limit + 1, pass, never));
	assert(!cache::write_snapshot(6, [](auto, auto n) { return n - 1; }, never));
	pieces = written = 0;
	assert(!cache::write_snapshot(2 * cache::chunk, pass, [&] { return pieces == 1; }));
	assert(written == cache::chunk);
	pieces = written = 0;
	assert(!cache::write_snapshot(1, pass, [&] { return pieces == 1; }));

	struct program { std::atomic<std::uint64_t> uwp_last_use{}; };
	std::unordered_map<unsigned, std::unique_ptr<program>> pipelines;
	for (unsigned i = 0; i < 723; ++i) pipelines[i] = std::make_unique<program>();
	auto* current = pipelines.at(0).get();
	auto* previous = pipelines.at(1).get();
	pipelines[2].reset();
	pipelines[3]->uwp_last_use = 55'000'000;
	uwp_shader::pipeline_expiry expiry;
	assert(expiry.collect(pipelines, 768, 10'000'000, 60'000'000, current, previous).empty());
	assert(expiry.collect(pipelines, 256, 30'000'000, 60'000'000, current, previous, 48).size() == 48);
	assert(pipelines.at(0).get() == current && pipelines.at(1).get() == previous && !pipelines.at(2) && pipelines.at(3));
	assert(expiry.collect(pipelines, 512, 10'000'000, 60'000'000, current, previous).size() == 674 - 448);
	// A pressure trim still releases the full batch even if all eligible
	// victims are predicted. Ignore pending, recently used and bound PSOs.
	{
		uwp_shader::scene_plan plan;
		std::vector<uwp_shader::scene_plan::stamp> files;
		struct entry { std::atomic<std::uint64_t> uwp_last_use{}; unsigned id{}; };
		std::unordered_map<unsigned, std::unique_ptr<entry>> live;
		for (unsigned i = 1; i <= 300; ++i)
		{
			files.emplace_back(i, i);
			auto& p = live[i] = std::make_unique<entry>();
			p->uwp_last_use = i > 256 ? 45'000'000 : i;
			p->id = i;
		}
		live[301].reset();
		plan.seed(files);
		uwp_shader::pipeline_expiry policy;
		auto evicted = policy.collect(live, 256, 30'000'000, 60'000'000,
			live.at(255).get(), live.at(256).get(), 48,
			[&](const entry& p) { return plan.retention(p.id, false, false); });
		assert(evicted.size() == 48 && live.size() == 253);
		assert(!live.at(301) && live.at(255) && live.at(256) && live.at(257));
		for (const auto& p : evicted) assert(p->id >= 207 && p->id <= 254 && plan.rank(p->id));
	}
	// 500 resident programs plus the observed 192-job burst fit in a
	// 512-entry resident budget until the compilers actually publish.
	{
		decltype(pipelines) burst;
		for (unsigned i = 0; i < 692; ++i)
		{
			if (i < 500) burst[i] = std::make_unique<program>();
			else burst[i].reset();
		}
		uwp_shader::pipeline_expiry policy;
		assert(policy.collect(burst, 512, 10'000'000, 60'000'000, current, previous).empty());
		for (unsigned i = 500; i < 520; ++i)
		{
			burst[i] = std::make_unique<program>();
			burst[i]->uwp_last_use = 60'001'000;
		}
		assert(policy.collect(burst, 512, 10'000'000, 60'100'000, current, previous).empty());
		assert(policy.collect(burst, 512, 10'000'000, 60'250'000, current, previous).size() == 520 - 448);
		assert(!burst.at(600) && burst.at(500));
		assert(policy.collect(burst, 256, 10'000'000, 60'260'000, current, previous, 48).size() == 48);
	}
	using uwp_output::choose;
	using uwp_output::paired_glass;
	static_assert(paired_glass("BCUS98148"));
	static_assert(!paired_glass("BCUS98372"));
	static_assert(!paired_glass("BCUS98362"));
	static_assert(!paired_glass(""));
	static_assert(choose(false,false).height == 1080 && !choose(false,false).direct);
	static_assert(choose(true,true).width == 1920 && !choose(true,true).direct);
	static_assert(choose(true,false).width == 1280 && choose(true,false).direct);
	static_assert(choose(true,false).height == 720);

	// Differential test of the Xbox primary chain against .30's 511-buffer
	// pass. Keep out-of-order completions, hard sync and wrapping pending work.
	constexpr unsigned count = 512;
	uwp_vk::retirement<count> work;
	std::array<unsigned, count> reference{}, actual{};
	unsigned old_checks = 0, new_checks = 0;
	for (unsigned step = 1; step <= 24'000; ++step)
	{
		const unsigned prev = (step - 1) % count, current = step % count;
		actual[prev] = reference[prev] = step + (step % 1009 == 0 ? 525 : (step % 7));
		actual[current] = reference[current] = 0;
		work.advance(prev, current);
		// A hard sync may complete the current recording before moving on.
		if (step % 13 == 0) reference[prev] = actual[prev] = 0;
		for (unsigned i = 0; i < count; ++i)
		{
			if (i == current) continue;
			++old_checks;
			if (reference[i] <= step) reference[i] = 0;
		}
		work.visit([&](std::size_t i)
		{
			++new_checks;
			assert(i != current);
			if (actual[i] > step) return false;
			actual[i] = 0;
			return true;
		});
		assert(reference == actual);
	}
	std::printf("24,000 switches: %u vs %u buffer checks, identical outstanding work\n", old_checks, new_checks);
	assert(new_checks < old_checks / 50);
}
