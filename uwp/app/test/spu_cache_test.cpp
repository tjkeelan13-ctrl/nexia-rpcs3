#include "uwp_spu_cache.h"
#include <cassert>
#include <random>
#include <thread>
#include <utility>

int main()
{
	using namespace uwp_spu;
	// Check worker selection for both measured cache sizes, tight or
	// invalid memory samples, custom reservations and manual settings.
	constexpr std::uint64_t mb = 1ull << 20;
	constexpr auto workers = [](std::size_t count, unsigned baseline = 6, unsigned cpu = 8,
		std::uint64_t used = 1640ull << 20, std::uint64_t limit = 5120ull << 20, unsigned reserve = 1280,
		unsigned job = 128, mode policy = mode::gameplay, bool limited = false)
	{
		return startup_workers(policy, limited, count, baseline, cpu, used, limit, reserve, job);
	};
	static_assert(workers(3733) == 8 && workers(3908) == 8);
	static_assert(workers(0) == 6 && workers(255) == 6 && workers(256) == 8);
	static_assert(workers(3733, 6, 7) == 6);
	static_assert(workers(3733, 6, 8, 0) == 6 && workers(3733, 6, 8, 1, 0) == 6);
	static_assert(workers(3733, 6, 8, 5120 * mb) == 6 && workers(3733, 6, 8, 5121 * mb) == 6);
	static_assert(workers(3733, 6, 8, 2304 * mb) == 8 && workers(3733, 6, 8, 2304 * mb + 1) == 6);
	static_assert(workers(3733, 6, 8, 2305 * mb, 5120 * mb, 0, 0) == 6);
	static_assert(workers(3733, 6, 8, 1640 * mb, 5120 * mb, 2048) == 6);
	static_assert(workers(3733, 6, 8, 1640 * mb, 5120 * mb, 1280, 256) == 6);
	for (const auto policy : {mode::gameplay, mode::quick, mode::standard})
	{
		for (unsigned n = 1; n <= 8; ++n)
		{
			assert(workers(3733, n, 8, 1640 * mb, 5120 * mb, 1280, 128, policy, true) == n);
			assert(workers(3733, n, 8, 1640 * mb, 5120 * mb, 1280, 128, policy) ==
				(n == 6 && policy != mode::standard ? 8 : n));
		}
	}
	for (const auto id : {"BCUS98148", "BCUS98372"})
	{
		assert(startup_workers(mode::gameplay, false, 3733, 6, 8, 1500 * mb, 5120 * mb, 1280, 128, id) == 6);
		assert(startup_workers(mode::quick, false, 3908, 6, 8, 1500 * mb, 5120 * mb, 1280, 128, id) == 8);
		assert(startup_workers(mode::gameplay, true, 3908, 4, 8, 1500 * mb, 5120 * mb, 1280, 128, id) == 4);
	}
	static_assert(startup_workers(mode::gameplay, false, 3908, 6, 8, 1500 * mb, 5120 * mb, 1280, 128, "OTHER") == 8);
	static_assert(runtime_workers(4, 3811 * mb, 5120 * mb, 1280, 128) == 1);
	static_assert(runtime_workers(4, 3712 * mb, 5120 * mb, 1280, 128) == 1);
	static_assert(runtime_workers(4, 3712 * mb - 1, 5120 * mb, 1280, 128) == 2);
	static_assert(runtime_workers(4, 3107 * mb, 5120 * mb, 1280, 128) == 4);
	static_assert(runtime_workers(4, 4100 * mb, 5120 * mb, 1280, 128) == 1);
	static_assert(runtime_workers(4, 0, 5120 * mb, 1280, 128) == 4);
	static_assert(runtime_workers(4, 3811 * mb, 5120 * mb, 1280, 0) == 4);
	static_assert(runtime_workers(1, 1200 * mb, 5120 * mb, 1280, 128) == 1);
	static_assert(runtime_workers(4, 5120 * mb, 5120 * mb, 1280, 128) == 1);
	static_assert(runtime_workers(4, 3200 * mb, 5120 * mb, 1536, 256) == 2);

	// Two primary graphics compilers alone do not affect runtime LLVM.
	// Extra graphics workers share CPU time without bypassing the memory gate.
	using uwp_work::optimizer_budget;
	static_assert(optimizer_budget(4, 3, false, false) == 4);
	static_assert(optimizer_budget(4, 3, true, false) == 3);
	static_assert(optimizer_budget(4, 4, false, false) == 3);
	static_assert(optimizer_budget(4, 4, true, false) == 2);
	static_assert(optimizer_budget(4, 6, false, false) == 2);
	static_assert(optimizer_budget(4, 7, true, true) == 1);
	static_assert(optimizer_budget(1, 7, true, true) == 1);
	using uwp_work::level_budget;
	static_assert(level_budget(4, true, 127, 100, 200, 200, 300) == 4);
	static_assert(level_budget(4, true, 128, 100, 200, 210, 215) == 2);
	static_assert(level_budget(4, true, 512, 100, 200, 201, 300) == 2);
	static_assert(level_budget(2, true, 512, 100, 200, 200, 300) == 1);
	static_assert(level_budget(2, true, 512, 100, 200, 0, 300) == 2);
	static_assert(level_budget(4, true, 512, 100, 100, 200, 300) == 4);
	static_assert(level_budget(4, true, 512, 100, 201, 200, 200) == 4);
	static_assert(level_budget(4, false, 512, 100, 200, 200, 300) == 4);
	static_assert(level_budget(1, true, 512, 100, 200, 220, 230) == 1);
	// A stale previous game's heartbeat, a new frame or a short pause
	// between submissions must leave normal CPU-only dispatch unchanged.
	using uwp_work::stalled_burst;
	static_assert(!stalled_burst(296, 0, 0, 20'000, false));
	static_assert(!stalled_burst(296, 100, 100, 20'000, false));
	static_assert(!stalled_burst(296, 100, 201, 200, false));
	static_assert(!stalled_burst(296, 100, 200, 299, false));
	static_assert(stalled_burst(64, 100, 200, 300, false));
	static_assert(!stalled_burst(63, 100, 200, 300, true));
	static_assert(stalled_burst(64, 100, 200, 200, true));
	static_assert(optimizer_budget(4, 0, false, false, true) == 2);
	static_assert(optimizer_budget(1, 0, false, false, true) == 1);
	static_assert(optimizer_budget(4, 6, false, true, true) == 1);
	{
		// Replay a CPU-only surge, draining jobs even when an optimization
		// fails. No lifetime completion counter is needed to restore width.
		hot_queue<unsigned, std::atomic<unsigned>> pending;
		std::atomic<unsigned> weight{1};
		unsigned items[296]{};
		for (auto& item : items) pending.push(&item, weight);
		const auto budget = [&](std::uint64_t stamp, bool retry)
		{
			return optimizer_budget(4, 0, false, false, stalled_burst(pending.size(), 100, stamp, 13'200, retry));
		};
		assert(budget(200, false) == 2);
		assert(budget(13'199, false) == 4);
		assert(budget(13'199, true) == 2);
		while (pending.size() >= 64)
		{
			assert(budget(200, false) == 2);
			assert(pending.take());
		}
		assert(budget(200, false) == 4 && budget(200, true) == 4);
	}
	for (unsigned width = 1; width <= 8; ++width)
	{
		for (unsigned pipelines = 0; pipelines <= 8; ++pipelines)
		{
			for (bool writer : {false, true})
			{
				for (bool audio : {false, true})
				{
					const auto budget = optimizer_budget(width, pipelines, writer, audio);
					assert(budget >= 1 && budget <= width);
					if (pipelines < 3) assert(budget == width);
					if (!audio && width >= 2) assert(budget >= 2);
					if (pipelines) assert(budget <= optimizer_budget(width, pipelines - 1, writer, audio));
				}
			}
		}
	}
	{
		// An in-flight job outside the current dispatch prefix still counts.
		// A retiring job, the end of a burst or the end of an audio handoff
		// immediately makes room without another memory probe.
		unsigned running[] = {0, 1, 0, 1};
		const auto full = [&](unsigned limit)
		{
			return uwp_work::optimizer_full(limit, 4, [&](unsigned i) { return running[i]; });
		};
		assert(full(optimizer_budget(3, 6, true, false)));
		assert(!full(optimizer_budget(3, 2, true, false)));
		running[1] = 0;
		assert(full(optimizer_budget(3, 6, false, true)));
		assert(!full(optimizer_budget(3, 6, false, false)));
		running[3] = 0;
		assert(!full(optimizer_budget(3, 6, true, true)));
	}
	{
		// Reproduce a 2 -> 1 memory-width change during an LBP2 scene.
		// Slot 0 is free while slot 1 finishes its previous assignment.
		unsigned running[] = {0, 1, 0, 0};
		const auto load = [&](unsigned i) { return running[i]; };
		const auto slots = runtime_workers(4, 3801 * mb, 5120 * mb, 1280, 128);
		const auto limit = optimizer_budget(slots, 5, false, false);
		assert(slots == 1 && limit == slots && next_worker(0, slots, load) == 0);
		assert(defer_idle_worker(0, slots, limit, 4, load));
		running[1] = 0;
		assert(!defer_idle_worker(0, slots, limit, 4, load));

		// Check every combination of busy workers and narrowed CPU and
		// memory budgets. No idle worker means the ordinary wait path.
		for (unsigned mask = 0; mask < 16; ++mask)
		{
			unsigned busy = 0;
			for (unsigned i = 0; i < 4; ++i)
			{
				running[i] = (mask >> i) & 1u;
				busy += running[i];
			}
			for (unsigned width = 1; width <= 4; ++width)
				for (unsigned budget = 1; budget <= width; ++budget)
				{
					const auto available = next_worker(0, width, load);
					assert(defer_idle_worker(available, width, budget, 4, load) ==
						(available < width && busy >= budget));
				}
		}
	}
	// Audio-only holds use a short recheck in both LBP games.
	static_assert(uwp_work::assist_delay(4, 1280, false, true, true) == 16'000);
	static_assert(uwp_work::assist_delay(5, 1408, false, true, true) == 16'000);
	static_assert(uwp_work::assist_delay(5, 1408, false, false, true) == 0);
	static_assert(uwp_work::assist_delay(5, 1408, true, true, true) == 500'000);
	static_assert(uwp_work::assist_delay(5, 1407, false, true, true) == 500'000);
	static_assert(uwp_work::assist_delay(5, 1408, false, true, false) == 500'000);

	assert(!startup_batch::batched());
	for (const auto policy : {mode::gameplay, mode::quick, mode::standard})
	{
		startup_batch batch(policy);
		startup_batch::binding bind(batch);
		assert(startup_batch::batched() == (policy != mode::standard));
		assert(startup_batch::quick() == (policy == mode::quick));
	}
	assert(!startup_batch::batched());
	assert(object_path("/private/", "BCUS98148") == "/private/spu-BCUS98148.objects");
	assert(object_path("/private/", "BCUS98372") == "/private/spu-BCUS98372.objects");
	assert(object_path("/private/", "BCUS98372", true) == "/private/spu-BCUS98372.extra.objects");
	assert(object_path("/private/", "../game", true).empty());
	assert(object_path("/private/", "../game").empty() && object_path("", "BCUS98372").empty());
	assert(object_path("/private/", "NPUA12345") == "/private/spu-NPUA12345.objects");
	for (auto id : {"BCUS1234", "NPUA123456", "ABC123456", "BCU/98148", "BCUS98:48", "BCUS1234.", "bcus98148"})
		assert(object_path("/private/", id).empty());
	object_pack pack;
	{
		startup_batch primary(mode::gameplay, &pack);
		startup_batch::binding bind(primary);
		assert(startup_batch::archive() == &pack);
		for (const auto choice : {mode::quick, mode::standard})
		{
			startup_batch other(choice, &pack);
			startup_batch::binding inner(other);
			assert(!startup_batch::archive());
		}
		assert(startup_batch::archive() == &pack);
	}
	assert(!startup_batch::archive());
	// Deterministic stand-in for production SHA-256. Exercise binary NULs,
	// repeat hits and invalid archives without linking the emulator.
	const auto hash = [](std::string_view s)
	{
		object_pack::key out{};
		unsigned pos = 0;
		for (unsigned char c : s)
		{
			auto& x = out[pos++ % out.size()];
			x = static_cast<unsigned char>(31 * x + c);
		}
		return out;
	};
	const auto a = hash("module-a"), b = hash("module-b");
	const std::string bytes("test\0bytes", 10);
	assert(pack.lookup(a).empty());
	pack.insert(a, bytes);
	pack.insert(b, "");
	assert(pack.misses == 1 && pack.added == 1 && pack.skipped == 1);
	auto saved = pack.save(hash);
	assert(saved.size() < object_pack::max_file);
	object_pack replay;
	for (std::size_t i = 0; i < saved.size(); ++i)
		assert(!replay.load(std::string_view(saved).substr(0, i), hash));
	for (auto& c : saved)
	{
		c ^= 1;
		assert(!replay.load(saved, hash));
		c ^= 1;
	}
	assert(replay.load(saved, hash));
	for (unsigned i = 0; i < 5000; ++i) assert(replay.lookup(a) == bytes);
	assert(replay.lookup(b).empty() && replay.save(hash).empty());
	replay.insert(b, "other");
	object_pack updated;
	assert(updated.load(replay.save(hash), hash));
	assert(updated.lookup(a) == bytes && updated.lookup(b) == "other");

	// Stand-in codec to exercise packed, raw and failed records.
	const auto encode = +[](std::string_view data)
	{
		return data.find_first_not_of(data.front()) == data.npos ? std::string(1, data.front()) : std::string{};
	};
	const auto decode = +[](std::string_view packed, std::span<char> output)
	{
		if (packed.size() != 1) return false;
		std::fill(output.begin(), output.end(), packed.front());
		return true;
	};
	object_pack compressed(encode, decode), warm(encode, decode);
	const std::string runs(32768, 'x');
	compressed.insert(a, runs);
	compressed.insert(b, bytes);
	const auto image = compressed.save(hash);
	assert(image.size() < 200 && warm.load(image, hash));
	assert(warm.lookup(a) == runs && warm.lookup(b) == bytes);
	// While preserving a prior pack, a miss must not even invoke the encoder.
	object_pack speculative([](std::string_view) -> std::string { assert(false); return {}; }, decode);
	assert(speculative.load(image, hash, true) && speculative.lookup(a) == runs);
	const auto extra = hash("new");
	assert(speculative.lookup(extra).empty());
	speculative.insert(extra, runs);
	assert(speculative.skipped == 1 && !speculative.added && speculative.save(hash).empty());
	object_pack damaged(encode, decode);
	assert(!damaged.load("truncated", hash, true));
	damaged.insert(extra, runs);
	assert(damaged.added == 1 && !damaged.save(hash).empty());
	// The direct path writes both raw and compressed objects into the
	// caller's buffer. No output allocation on a miss and no short writes.
	std::vector<char> target;
	unsigned allocations = 0;
	const auto allocate = [&](std::size_t size) -> std::span<char>
	{
		++allocations;
		target.assign(size + 2, '!');
		return {target.data() + 1, size};
	};
	assert(!warm.lookup_into(hash("absent"), allocate) && !allocations);
	for (const auto& key : {a, b})
	{
		assert(warm.lookup_into(key, allocate));
		assert(target.front() == '!' && target.back() == '!');
		assert(std::string_view(target.data() + 1, target.size() - 2) == (key == a ? runs : bytes));
	}
	assert(allocations == 2);
	assert(!warm.lookup_into(a, [](std::size_t) { return std::span<char>{}; }));
	assert(!warm.lookup_into(b, [&](std::size_t n) { return std::span<char>{target.data(), n - 1}; }));
	assert(warm.hits == 4 && warm.misses == 3 && !warm.invalid);

	// Distinct workers can read the same stored object into separate buffers.
	std::array<std::thread, 6> readers;
	for (auto& reader : readers)
		reader = std::thread([&]
		{
			std::vector<char> dest(runs.size());
			for (unsigned i = 0; i < 50; ++i)
			{
				assert(warm.lookup_into(a, [&](std::size_t) { return std::span<char>(dest); }));
				assert(std::string_view(dest.data(), dest.size()) == runs);
				dest.front() = '?';
			}
		});
	for (auto& reader : readers) reader.join();
	assert(warm.hits == 304 && warm.misses == 3 && !warm.invalid);

	object_pack unusable(encode, [](std::string_view, std::span<char> output)
	{
		output.front() = '?'; // Simulate a partial decode.
		return false;
	});
	assert(unusable.load(image, hash));
	assert(unusable.lookup(a).empty() && unusable.invalid == 1 && unusable.misses == 1);
	assert(unusable.lookup(b) == bytes);
	object_pack plain;
	assert(!plain.load(image, hash));

	// Fill all slots before a verified warm hit arrives. Replaying it
	// must keep that hit even after the archive has been rewritten.
	object_pack crowded, again;
	assert(crowded.load(saved, hash));
	for (unsigned i = 0; i < object_pack::max_records; ++i)
	{
		object_pack::key k{};
		std::memcpy(k.data(), &i, sizeof(i));
		crowded.insert(k, "new");
	}
	assert(crowded.lookup(a) == bytes);
	const auto replacement = crowded.save(hash);
	assert(crowded.skipped == 1 && crowded.added == object_pack::max_records - 1);
	assert(!crowded.byte_skips && !crowded.oversize);
	assert(again.load(replacement, hash) && again.lookup(a) == bytes);

	// Short jobs finishing first cannot reserve the last slot ahead of
	// either kind of priority entry. The archive must survive a second boot.
	const auto numbered = [](unsigned i)
	{
		object_pack::key k{};
		std::memcpy(k.data(), &i, sizeof(i));
		return k;
	};
	{
		// A warm launch with 5,923 hits and three new objects should
		// write only those three, without losing any hits on the next boot.
		constexpr unsigned old_count = 5923;
		const std::string data(4096, 'w');
		std::string base, delta;
		{
			object_pack first;
			for (unsigned i = 0; i < old_count; ++i) first.insert(numbered(i), data);
			assert(first.save_extra(hash).empty());
			base = first.save(hash);
		}
		{
			object_pack warm;
			assert(warm.load(base, hash));
			for (unsigned i = 0; i < old_count; ++i) assert(warm.lookup(numbered(i)) == data);
			for (unsigned i = old_count; i < old_count + 3; ++i)
				warm.insert(numbered(i), data, i == old_count ? 1 : 128);
			delta = warm.save_extra(hash);
			assert(warm.hits == old_count && warm.added == 3 && warm.skipped == 0);
			assert(delta.size() == 12480 && delta.size() * 1000 < base.size());
			assert(warm.save_extra(hash, base.size() + delta.size() - 1).empty());
			assert(warm.save_extra(hash, base.size() + delta.size()) == delta);
		}
		{
			object_pack legacy, other;
			assert(legacy.load(base, hash, true));
			assert(!legacy.load_extra(std::string_view(delta).substr(1), hash));
			assert(legacy.lookup(numbered(old_count)).empty());
			assert(legacy.load_extra(delta, hash) && legacy.lookup(numbered(old_count)) == data);
			legacy.insert(extra, "speculative");
			assert(!legacy.added && legacy.save_extra(hash).empty());
			assert(!other.load_extra(delta, hash));
			assert(other.load(saved, hash) && !other.load_extra(delta, hash));
			assert(other.lookup(a) == bytes);
		}
		std::string second;
		{
			object_pack replay;
			assert(replay.load(base, hash));
			auto bad = delta;
			bad.back() ^= 1;
			assert(!replay.load_extra(bad, hash) && replay.lookup(numbered(0)) == data);
			assert(replay.load_extra(delta, hash) && !replay.load_extra(delta, hash));
			for (unsigned i = 0; i < old_count + 3; ++i) assert(replay.lookup(numbered(i)) == data);
			assert(replay.save_extra(hash).empty());
			replay.insert(extra, "one more");
			second = replay.save_extra(hash);
			assert(second.size() > delta.size());
		}
		{
			object_pack next, compact;
			assert(next.load(base, hash) && next.load_extra(second, hash));
			for (unsigned i = 0; i < old_count + 3; ++i) assert(next.lookup(numbered(i)) == data);
			assert(next.lookup(extra) == "one more");
			next.insert(b, std::string(object_pack::max_extra, 'b'));
			assert(next.save_extra(hash).empty()); // full compaction
			assert(compact.load(next.save(hash), hash) && !compact.load_extra(second, hash));
			assert(compact.lookup(extra) == "one more" && compact.lookup(b).size() == object_pack::max_extra);
			for (unsigned i = 0; i < old_count + 3; ++i) assert(compact.lookup(numbered(i)) == data);
		}
	}
	{
		object_pack initial, bounded;
		const std::string data(192, 'r');
		for (unsigned i = 0; i < object_pack::max_records; ++i) initial.insert(numbered(i), data);
		assert(bounded.load(initial.save(hash), hash));
		for (unsigned i = 0; i < object_pack::max_records; ++i) assert(bounded.lookup(numbered(i)) == data);
		bounded.insert(extra, "overflow");
		assert(bounded.save_extra(hash).empty() && bounded.save(hash).empty());
	}
	{
		// Synthetic 5,302-program pass. The first 5,045 objects fit
		// in a 24 MiB pack, but the complete set is larger.
		static_assert(object_pack::max_total == (256u << 20));
		static_assert(object_pack::max_object == (2u << 20));
		object_pack legacy, next, repeat;
		const std::string data(4820, 'q');
		for (unsigned i = 0; i < 5045; ++i) legacy.insert(numbered(i), data);
		const auto old = legacy.save(hash);
		assert(old.size() <= (24u << 20) && next.load(old, hash));
		for (unsigned i = 0; i < 5045; ++i) assert(next.lookup(numbered(i)) == data);
		for (unsigned i = 5045; i < 5302; ++i) next.insert(numbered(i), data, 31);
		const auto larger = next.save(hash);
		assert(larger.size() > (24u << 20) && larger.size() <= object_pack::max_file);
		assert(!next.skipped && next.added == 257 && repeat.load(larger, hash));
		for (unsigned i = 0; i < 5302; ++i) assert(repeat.lookup(numbered(i)) == data);
		repeat.insert(extra, std::string(object_pack::max_object + 1, 'x'));
		assert(repeat.oversize == 1 && !repeat.byte_skips && repeat.skipped == 1);
	}
	{
		// Upgrade a 4,088-entry archive in place. The newly eligible
		// short programs should become hits on the next launch.
		object_pack legacy, first, repeat;
		for (unsigned i = 0; i < 4088; ++i)
			legacy.insert(numbered(i), "existing", 32);
		assert(first.load(legacy.save(hash), hash));
		for (unsigned i = 0; i < 4088; ++i)
			assert(first.lookup(numbered(i), 32) == "existing");
		for (unsigned i = 4088; i < 4870; ++i)
			first.insert(numbered(i), "small", 1);
		assert(first.added == 782 && !first.skipped);
		const auto upgraded = first.save(hash);
		assert(upgraded.size() <= object_pack::max_file && repeat.load(upgraded, hash));
		for (unsigned i = 0; i < 4870; ++i)
			assert(repeat.lookup(numbered(i), i < 4088 ? 32 : 1) == (i < 4088 ? "existing" : "small"));
		assert(repeat.hits == 4870 && !repeat.misses && repeat.save(hash).empty());
	}
	{
		object_pack staged, loaded;
		assert(staged.load(saved, hash));
		for (unsigned i = 0; i < object_pack::max_records; ++i)
			staged.insert(numbered(i), "short", 1);
		staged.insert(b, "priority boundary", 32);
		assert(staged.skipped == 1 && staged.added == object_pack::max_records);
		assert(staged.lookup(a, 128) == bytes);
		assert(loaded.load(staged.save(hash), hash));
		assert(staged.skipped == 2 && staged.added == object_pack::max_records - 1);
		assert(loaded.lookup(a, 128) == bytes && loaded.lookup(b, 32) == "priority boundary");
		assert(loaded.lookup(numbered(0), 1) == "short");
		assert(loaded.lookup(numbered(object_pack::max_records - 1), 1).empty());
	}
	// A reusable short hit also yields to a late, larger module. Cover
	// byte pressure independently from the number of records.
	{
		object_pack previous, staged, loaded;
		const std::string small(800u << 10, 's');
		previous.insert(a, bytes, 128);
		previous.insert(b, small, 31);
		assert(staged.load(previous.save(hash), hash));
		assert(staged.lookup(b, 31) == small);
		constexpr auto count = object_pack::max_file / object_pack::max_object - 1;
		for (unsigned i = 0; i < count; ++i)
			staged.insert(numbered(i), std::string(object_pack::max_object, 'x'), 128);
		staged.insert(extra, small, 1);
		const std::string late(1792u << 10, 'L');
		staged.insert(numbered(count), late, 32);
		assert(staged.skipped == 1 && staged.added == count + 1);
		assert(staged.byte_skips == 1 && !staged.oversize);
		assert(staged.lookup(a) == bytes);
		const auto full = staged.save(hash);
		assert(full.size() <= object_pack::max_file && loaded.load(full, hash));
		assert(loaded.lookup(a) == bytes && loaded.lookup(numbered(count), 32) == late);
		assert(loaded.lookup(b, 31).empty() && loaded.lookup(extra, 1).empty());
	}

	// Exhaust the possible writer sets for three blocks and four
	// registers. A lone writer can still sink from a branching block.
	{
		struct flow { std::vector<unsigned> targets; };
		struct stores { std::array<bool, 4> store{}; const flow* bb{}; };
		const flow linear{{1}}, branch{{1, 2}};
		std::array<std::pair<unsigned, stores>, 3> blocks{};
		for (unsigned mask = 0; mask < 4096; ++mask)
		{
			for (unsigned branches = 0; branches < 8; ++branches)
			{
				bool candidate = false;
				for (unsigned b = 0; b < 3; ++b)
				{
					auto& node = blocks[b].second;
					node.bb = branches & (1u << b) ? &branch : &linear;
					for (unsigned reg = 0; reg < 4; ++reg)
					{
						node.store[reg] = (mask & (1u << (4 * b + reg))) != 0;
						if (!node.store[reg]) continue;
						candidate |= node.bb == &branch;
						for (unsigned prior = 0; prior < b; ++prior)
							candidate |= blocks[prior].second.store[reg];
					}
				}
				assert(may_move_stores<4>(blocks) == candidate);
			}
		}
	}
	// An earlier register pass can erase a store and restart the scan.
	// Check order, duplicate visits and empty registers against a full scan.
	struct block { std::array<bool, 128> store{}; };
	std::mt19937 rng(0x67);
	for (const unsigned count : {1u, 15u, 16u, 77u, 504u})
	{
		std::vector<block> blocks(count);
		std::vector<std::pair<unsigned, block*>> queue;
		for (unsigned n = 0; n < count; ++n)
		{
			queue.emplace_back(n * 4, &blocks[n]);
			for (auto& value : blocks[n].store) value = rng() % 13 == 0;
			blocks[n].store[0] = true;
			blocks[n].store[1] = false;
		}
		std::shuffle(queue.begin(), queue.end(), rng);
		store_writers<block, 128> index;
		for (unsigned pass = 0; pass < 6; ++pass)
		{
			for (unsigned reg = 0; reg < 128; ++reg)
			{
				std::vector<block*> expected, actual;
				for (const auto& entry : queue)
					if (entry.second->store[reg]) expected.push_back(entry.second);
				for (auto* b : index.get(reg, queue))
					if (b->store[reg]) actual.push_back(b);
				assert(actual == expected);
				for (auto* b : actual)
					if (rng() % 3 == 0) b->store[reg] = false;
			}
		}
	}
}
