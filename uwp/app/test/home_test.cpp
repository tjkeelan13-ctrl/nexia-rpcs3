#include "uwp_couch.h"
#include "uwp_frame_timing.h"
#include "uwp_xmb.h"
#include "uwp_spu_cache.h"
#include "uwp_shader_cache.h"
#include <cstring>
#include <unordered_map>

#include <cassert>
#include <memory>
#include <thread>
#include <vector>

static void test_pipeline_expiry()
{
	struct program
	{
		unsigned id;
		std::atomic<std::uint64_t> uwp_last_use;
		explicit program(unsigned i) : id(i), uwp_last_use(i) {}
	};
	uwp_shader::pipeline_expiry expiry;
	std::unordered_map<unsigned, std::unique_ptr<program>> map;
	for (unsigned i = 1; i <= 12; ++i) map.emplace(i, std::make_unique<program>(i));
	map[12].reset(); // a placeholder may still be compiling
	auto trim = [&](std::uint64_t now, unsigned limit = 8)
	{
		return expiry.collect(map, limit, 10'000'000, now, map.at(1).get(), map.at(2).get());
	};
	assert(trim(10'000'000, 0).empty() && trim(10'000'000, 12).empty());
	assert(trim(10'000'000).empty() && expiry.next_scan == 10'000'001);
	map.at(3)->uwp_last_use = 10'000'001; // renewed after the previous scan
	auto old = trim(10'000'020);
	// Eleven resident pipelines plus one pending compile. Aim for
	// seven resident entries and keep the placeholder separately.
	static_assert(uwp_shader::pipeline_expiry::retirement_count(11, 8) == 4);
	static_assert(uwp_shader::pipeline_expiry::retirement_count(8, 8) == 0);
	static_assert(uwp_shader::pipeline_expiry::retirement_count(11, 0) == 0);
	assert(old.size() == 4 && map.size() == 8);
	assert(map.contains(8) && map.contains(9) && map.contains(10) && map.contains(11));
	for (unsigned i = 0; i < old.size(); ++i) assert(old[i]->id == i + 4);
	assert(map.contains(1) && map.contains(2) && map.contains(3) && !map.at(12));
	assert(expiry.next_scan == 0); // still eligible entries if the cache grows

	// A full, young set needs one scan until the first possible expiry.
	map.clear();
	for (unsigned i = 1; i <= 768; ++i) map.emplace(i, std::make_unique<program>(i));
	unsigned scans = 0;
	for (unsigned frame = 0; frame < 600; ++frame)
	{
		const std::uint64_t now = frame * 1'000'000ull / 60 + 768;
		if (now >= expiry.next_scan) ++scans;
		assert(trim(now, 512).empty());
	}
	assert(scans == 1 && map.size() == 768);
	assert(trim(10'000'768, 512).size() == 320 && map.size() == 448);
}

static void test_shader_io()
{
	struct file
	{
		std::size_t length = 32;
		bool short_read = false;
		explicit operator bool() const { return length != 0; }
		std::size_t size() const { return length; }
		std::size_t read(void* data, std::size_t count) const
		{
			assert(count == length);
			std::memset(data, 7, count);
			return count - short_read;
		}
	};

	uwp_shader::preload reads;
	uwp_shader::recent_files writes;
	std::atomic<unsigned> opened{}, checked{};
	auto open = [&] { ++opened; return file{}; };
	auto verify = [&] { ++checked; return true; };
	std::vector<std::thread> workers;
	for (unsigned t = 0; t < 8; ++t)
	{
		workers.emplace_back([&]
		{
			for (unsigned i = 0; i < 512; ++i)
			{
				auto vp = reads.vertex.read(i % 64, open);
				auto fp = reads.fragment.read(i % 128, open);
				assert(vp.size() == 8 && vp.front() == 0x07070707);
				assert(fp.size() == 32 && fp.front() == 7);
				fp.front() = 0; // a consumer cannot corrupt the next hit
				assert(writes.check(i % 64, 32, verify));
			}
		});
	}
	for (auto& t : workers) t.join();
	assert(opened == 192 && checked == 64);
	assert(writes.check(0, 32, verify) && checked == 65); // periodic refresh
	assert(!writes.check(0, 16, [] { return false; }));
	assert(writes.check(0, 16, verify) && checked == 66);
	assert(writes.check(1024, 16, verify) && checked == 67); // index collision
	assert(writes.check(0, 16, verify) && checked == 68);

	for (file bad : {file{0}, file{15}, file{32, true}, file{32u << 20}})
		assert(reads.vertex.read(999, [bad] { return bad; }).empty());
	assert(reads.vertex.read(999, open).size() == 8 && opened == 193);
	auto big = [&] { ++opened; return file{uwp_shader::raw_cache<char>::bucket_bytes + 16}; };
	for (unsigned n = 0; n < 2; ++n)
		assert(!reads.fragment.read(999, big).empty());
	assert(opened == 195); // valid but over the retention budget
	uwp_shader::preload next_game;
	assert(next_game.fragment.read(0, open).size() == 32 && opened == 196);
}

static void test_spu_order_and_sections()
{
	struct program
	{
		unsigned address;
		std::vector<unsigned> data;
		bool operator<(const program& rhs) const { return data < rhs.data; }
		bool operator==(const program& rhs) const { return data == rhs.data; }
	};
	std::vector<program> old_order;
	for (unsigned i = 0; i < 2048; ++i)
	{
		std::vector<unsigned> data(1 + (i * 17) % 31, (i * 37) % 13);
		data.back() = i % 7;
		old_order.push_back({i * 4, std::move(data)});
	}
	auto new_order = old_order;
	std::sort(old_order.begin(), old_order.end());
	old_order.erase(std::unique(old_order.begin(), old_order.end()), old_order.end());
	std::stable_sort(old_order.begin(), old_order.end(),
		[](const auto& a, const auto& b) { return a.data.size() > b.data.size(); });
	uwp_spu::order_cached_programs(new_order);
	assert(new_order == old_order); // equal code is relocatable, not equal addresses
	std::vector<program> empty;
	uwp_spu::order_cached_programs(empty);
	assert(empty.empty());

	struct section { std::vector<unsigned> funcs; };
	std::vector<section> sections(1024);
	std::size_t total = 0;
	for (std::size_t i = 0; i < sections.size(); ++i)
	{
		sections[i].funcs.resize(i % 11);
		total += sections[i].funcs.size();
	}
	const uwp_spu::section_index<section> index(sections);
	std::size_t offset = 0;
	for (const auto& sec : sections)
		for (std::size_t j = 0; j < sec.funcs.size(); ++j)
		{
			const auto hit = index.find(offset++);
			assert(hit.section == &sec && hit.index == j);
		}
	assert(offset == total && !index.find(total).section && !index.find(total + 1).section);
	const uwp_spu::section_index<section> no_sections(std::vector<section>{});
	assert(!no_sections.find(0).section);
}

static void test_spu_startup()
{
	using batch = uwp_spu::startup_batch;
	using uwp_spu::mode;
	static_assert(uwp_spu::saved_mode("", false) == mode::gameplay);
	static_assert(uwp_spu::saved_mode("", true) == mode::standard);
	static_assert(uwp_spu::saved_mode("Quick", true) == mode::quick);
	static_assert(uwp_spu::saved_mode("Gameplay", true) == mode::gameplay);
	static_assert(uwp_spu::saved_mode("Standard", false) == mode::standard);
	batch group(mode::quick), disabled(mode::standard), gameplay(mode::gameplay);
	{
		batch::binding full(gameplay);
		assert(batch::batched() && !batch::quick() && batch::defer(0x12345abc));
		{
			batch::binding quick(group);
			assert(batch::batched() && batch::quick());
		}
		assert(batch::batched() && !batch::quick() && batch::defer(0x12345111));
	}
	unsigned built = 0;
	assert(gameplay.flush([&](unsigned key) { ++built; return key == 0x12345000; }));
	assert(built == 1 && !batch::batched());
	assert(!batch::quick() && !batch::defer(0));
	std::vector<std::thread> threads;
	for (unsigned w = 0; w < 6; ++w)
	{
		threads.emplace_back([&, w]
		{
			batch::binding worker(group);
			assert(batch::quick());
			{
				batch::binding off(disabled);
				assert(!batch::quick() && !batch::defer(123u << 12));
			}
			for (unsigned i = 0; i < 4096; ++i)
				assert(batch::defer(((i % 73) << 12) | w));
			assert(batch::defer(0xffffffffu));
		});
	}
	assert(!batch::quick() && !batch::defer(0x80000000));
	for (auto& t : threads) t.join();
	const auto keys = group.keys();
	assert(keys.size() == 74 && keys.front() == 0 && keys.back() == 0xfffff000u);
	assert(std::is_sorted(keys.begin(), keys.end()));
	assert(std::adjacent_find(keys.begin(), keys.end()) == keys.end());
	assert(disabled.keys().empty());
	unsigned count = 0;
	assert(group.flush([&](unsigned id)
	{
		assert(id == (count == 73 ? 0xfffff000u : count << 12));
		++count;
		return true;
	}));
	assert(count == 74);
	assert(!group.flush([](unsigned) { return false; }));
	assert(disabled.flush([](unsigned) { return false; }));

	// Compare against the original byte-at-a-time checksum at every length.
	std::uint16_t crc = 0xffff;
	std::vector<std::uint8_t> bytes;
	assert(uwp_spu::crc16(nullptr, 0) == crc);
	for (unsigned i = 0; i < 2048; ++i)
	{
		bytes.push_back(static_cast<std::uint8_t>(i * 137u));
		std::uint8_t x = (crc >> 8) ^ bytes.back();
		x ^= x >> 4;
		crc = static_cast<std::uint16_t>((crc << 8) ^ (x << 12) ^ (x << 5) ^ x);
		assert(uwp_spu::crc16(bytes.data(), bytes.size()) == crc);
	}

	uwp_spu::hot_queue<unsigned, std::atomic<unsigned>> queue;
	std::unordered_map<unsigned, std::atomic<unsigned>> samples;
	unsigned a = 0, b = 1, c = 2;
	queue.push(&a, samples[0]);
	queue.push(&b, samples[1]);
	queue.push(&c, samples[0]);
	samples.rehash(4096);
	samples[1] = 7;
	assert(queue.take() == &b);
	samples[0] = 9;
	const auto next = queue.take();
	const auto last = queue.take();
	assert((next == &a && last == &c) || (next == &c && last == &a));
	assert(queue.empty() && !queue.take());
	{
		uwp_spu::compile_job one, two;
		assert(uwp_spu::active == 2);
	}
	assert(uwp_spu::peak == 2 && uwp_spu::active == 0);
}

static void test_sticks()
{
	using namespace uwp_couch;
	static_assert(stock_curve(32767, 7849, 4259) && stock_curve(32767, 8689, 4259));
	static_assert(!stock_curve(32767, 5000, 4259) && !stock_curve(32767, 7849, 0));
	static_assert(!stock_curve(255, 7849, 4259));
	for (bool right : {false, true})
	{
		const float center = right ? 0.08f : 0.07f;
		const float knee = right ? 0.16f : 0.14f;
		assert(responsive_radius(0.f, right) == 0.f && responsive_radius(center, right) == 0.f);
		assert(responsive_radius(knee, right) == 0.13f);
		assert(responsive_radius(0.20f, right) > 0.13f);
		assert(responsive_radius(1.f, right) == 1.f);
		float previous = 0.f;
		for (unsigned i = 0; i <= 32767; ++i)
		{
			const float value = responsive_radius(i / 32767.f, right);
			assert(value >= previous && value <= 1.f && value - previous < 0.0001f);
			previous = value;
		}
	}
}

int main()
{
	// Resolver priority remains intact; heavier independent fragments start sooner.
	struct ppu_job { unsigned id; bool resolver; unsigned cost; };
	const std::vector<ppu_job> input{{0,false,1},{1,true,2},{2,false,9},{3,true,8},{4,false,9}};
	auto jobs = input;
	uwp_xmb::order_ppu_jobs(jobs, [](const auto& j) { return j.resolver; }, [](const auto& j) { return j.cost; });
	assert(jobs[0].id == 3 && jobs[1].id == 1 && jobs[2].id == 2 && jobs[3].id == 4 && jobs[4].id == 0);
	assert(input[0].id == 0 && input[1].id == 1);
	jobs.clear();
	uwp_xmb::order_ppu_jobs(jobs, [](const auto& j) { return j.resolver; }, [](const auto& j) { return j.cost; });
	assert(jobs.empty());
	// In-flight and private batches are counted until the callback returns.
	uwp_work::pipeline_load worker;
	worker.reserve();
	worker.reserve();
	{
		uwp_work::pipeline_load::running active(worker);
		assert(worker.count == 2 && uwp_work::busy == 1);
	}
	assert(worker.count == 1 && !uwp_work::busy);
	{ uwp_work::pipeline_load::running active(worker); }
	assert(!worker.count && !uwp_work::busy);
	static_assert(!uwp_work::save_due(false, true, false, 140'000'000));
	static_assert(!uwp_work::save_due(true, true, true, 60'000'000));
	static_assert(uwp_work::save_due(true, false, true, 120'000'000));
	static_assert(uwp_work::save_due(true, true, false, 10'000'000));

	uwp_timing::meter generation;
	generation.frame(1, 10, 20);
	generation.frame(2'000'001, 13, 30);
	generation.gap();
	generation.frame(32'000'001, 600, 700);
	generation.frame(33'000'001, 1, 1);
	generation.frame(35'000'001, 6, 4);
	assert(generation.recent.spu_jobs == 8 && generation.recent.pipelines == 13);

	test_pipeline_expiry();
	test_shader_io();
	test_spu_order_and_sections();
	test_spu_startup();
	test_sticks();
	using namespace uwp_xmb;
	static_assert(workers(52, 6, false) == 6);
	static_assert(workers(52, 6, true) == 2);
	static_assert(workers(52, 2, true) == 1);
	static_assert(workers(1, 6, false) == 1);
	static_assert(workers(0, 6, true) == 0);
	static_assert(workers(8, 1, false) == 1);
	assert(!background_enabled(false, false, false));
	assert(background_enabled(true, false, false));
	assert(!background_enabled(true, true, false));
	assert(!background_enabled(true, false, true));
	for (unsigned bits = 0; bits < 16; ++bits)
		assert(quick_mode(bits & 1, bits & 2, bits & 4, bits & 8) == (bits == 3));

	// Reuse old objects on upgrade. Never hand quick code to a normal game.
	for (unsigned mode = 0; mode < 8; ++mode)
	{
		const bool quick = mode & 1, old = mode & 2, fast = mode & 4;
		std::string name = "v9-example.obj";
		auto result = load_object(name, quick, [&](const std::string& key) -> std::unique_ptr<int>
		{
			if (key == "v9-example.obj" && old) return std::make_unique<int>(1);
			if (key == "xmb1-v9-example.obj" && fast) return std::make_unique<int>(2);
			return {};
		});
		assert((result ? *result : 0) == (quick && fast ? 2 : old ? 1 : 0));
		assert(name.starts_with(prefix) == (quick && (fast || !old)));
	}

	{
		startup session(true);
		assert(phase == stage::analyzing && !measured);
		constexpr std::uint64_t mib = 1ull << 20;
		assert(!budget.reserve(mib, 4100 * mib, 5120 * mib, 1280 * mib));
		assert(!budget.reserve(mib, 1800 * mib, 0, 1280 * mib));
		assert(!budget.reserve(33 * mib, 1800 * mib, 5120 * mib, 1280 * mib));
		std::vector<std::thread> pool;
		std::atomic<unsigned> copies{};
		for (unsigned i = 1; i <= 6; ++i)
			pool.emplace_back([&, i]
			{
				record_workers(i);
				while (budget.reserve(mib, 1800 * mib, 5120 * mib, 1280 * mib))
					++copies;
			});
		for (auto& t : pool) t.join();
		assert(copies == 32 && budget.used == readback_budget::cap && peak_workers == 6);
		session.finish(23);
	}
	assert(phase == stage::idle && measured && seconds == 23);
	{ startup disabled(false); assert(!game_startup && budget.used == readback_budget::cap); }
	{
		startup game(false, true);
		assert(game_startup && !budget.used && phase == stage::idle);
		assert(budget.reserve(1024, 1, 100ull << 20, 1024));
		std::thread background([] { assert(!game_startup); });
		background.join();
	}
	assert(!game_startup && measured && seconds == 23 && peak_workers == 6);
	{ startup aborted(true); }
	assert(!measured && phase == stage::idle && !budget.used && !peak_workers);

	uwp_couch::pads pads{};
	uwp_couch::pause_hold hold;
	pads[0] = {true, false, true};
	assert(!hold.poll(pads, false, 0));
	pads[0].combo = false;
	pads[1] = {true, false, true};
	assert(!hold.poll(pads, false, 900));
	assert(!hold.poll(pads, false, 1001));
	assert(hold.poll(pads, false, 1900));
	assert(!hold.poll(pads, false, 2900));
	assert(!hold.poll(pads, true, 3000));
	assert(!hold.poll(pads, true, 4500));
	static_assert(uwp_couch::ports == 6);
	pads[1].combo = false;
	pads[5] = {true, false, true};
	assert(!hold.poll(pads, true, 5000));
	assert(!hold.poll(pads, false, 5100));
	assert(!hold.poll(pads, false, 6099));
	assert(hold.poll(pads, false, 6100));
	{
		uwp_couch::input_gate gate;
		constexpr unsigned start = 1, select = 2, cross = 4, combo = start | select;
		assert(gate.filter(0, start, combo, true, true).buttons == start);
		assert(!gate.filter(0, combo, combo, true, true).buttons);
		assert(!gate.filter(0, select, combo, true, true).buttons);
		assert(gate.filter(1, start, combo, true, true).buttons == start);
		gate.filter(0, 0, combo, true, true);
		assert(gate.filter(0, select, combo, true, true).buttons == select);
		// An unlocked guest's game shortcut is untouched when only P1 owns pause.
		assert(gate.filter(2, combo, combo, true, false).buttons == combo);
		gate.set_menu(true);
		for (unsigned i = 0; i < uwp_couch::ports; ++i)
			assert(gate.filter(i, cross, combo, false, true).neutral);
		gate.set_menu(false);
		assert(gate.filter(0, cross, combo, true, true).neutral);
		assert(gate.filter(0, 0, combo, false, true).neutral);
		assert(gate.filter(0, 0, combo, true, true).neutral);
		assert(gate.filter(0, cross, combo, true, true).buttons == cross);
		assert(gate.filter(1, cross, combo, true, true).neutral);
		assert(gate.filter(1, 0, combo, true, true).neutral);
		assert(gate.filter(1, start, combo, true, true).buttons == start);
		gate.require_release(0);
		assert(gate.filter(0, cross, combo, true, true).neutral);
		assert(gate.filter(5, start, combo, true, true).neutral);
		assert(gate.filter(5, 0, combo, true, true).neutral);
		assert(gate.filter(5, start, combo, true, true).buttons == start);
		assert(gate.filter(4, cross, combo, true, true).neutral);
		assert(gate.filter(4, 0, combo, true, true).neutral);
		assert(gate.filter(4, cross, combo, true, true).buttons == cross);
		assert(gate.filter(6, 0, combo, true, true).neutral);
	}
	std::array<unsigned, uwp_couch::ports> slots{10, 20, 0, 40, 50, 60}, packets{1,2,3,4,5,6}, times{5,6,7,8,9,10};
	assert(!uwp_couch::swap_slots(slots, packets, times, 0, 2));
	assert(!uwp_couch::swap_slots(slots, packets, times, 0, 6));
	assert(uwp_couch::swap_slots(slots, packets, times, 0, 1));
	assert(slots[0] == 20 && slots[1] == 10 && slots[3] == 40);
	assert(times[0] == 0 && times[1] == 0 && packets[0] == 2 && packets[1] == 3);
	assert(!uwp_couch::swap_slots(slots, packets, times, 2, 3));
	assert(!uwp_couch::swap_slots(slots, packets, times, 3, 3));
	assert(!uwp_couch::swap_slots(slots, packets, times, 6, 0));
	assert(uwp_couch::swap_slots(slots, packets, times, 4, 5));
	assert(slots[4] == 60 && slots[5] == 50 && !times[4] && !times[5] && packets[4] == 6 && packets[5] == 7);
	assert(uwp_couch::swap_slots(slots, packets, times, 1, 3));
	assert(slots[0] == 20 && slots[1] == 40 && slots[3] == 10);
	assert(times[3] == 0 && times[2] == 7 && packets[0] == 2 && packets[1] == 4 && packets[3] == 5);
	slots[0] = 0;
	assert(uwp_couch::swap_slots(slots, packets, times, 0, 3) && slots[0] == 10 && !slots[3]);

	uwp_timing::meter timing;
	for (unsigned i = 0; i <= 900; ++i)
		timing.frame(1 + i * 1'000'000ull / 30);
	assert(timing.first.fps() == 30.0 && timing.first.count == 900);
	assert(timing.recent.fps() == 30.0 && timing.recent.slow == 0);
	timing.gap();
	timing.frame(100'000'000);
	timing.frame(100'080'000);
	assert(timing.current.longest == 80'000 && timing.current.slow == 1);
	assert(timing.first.count == 900);
}
