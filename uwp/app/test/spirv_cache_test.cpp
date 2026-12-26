#include "uwp_spirv_cache.h"
#include "uwp_shader_exit.h"
#include <cassert>
#include <thread>

namespace
{
	using cache = uwp_shader::spirv_cache;
	using code = cache::code;
	using digest = cache::digest;
	using word = cache::word;
	// Deterministic test digest. The renderer supplies SHA-256.
	bool hash(std::string_view bytes, digest& out)
	{
		std::uint64_t h = 14695981039346656037ull;
		for (unsigned char c : bytes) h = (h ^ c) * 1099511628211ull;
		std::memcpy(out.data(), &h, sizeof(h));
		return true;
	}

	// Minimal framing used by the cache, never passed to a real Vulkan device.
	code module(word model)
	{
		return {0x07230203, 0x00010500, 0, 2, 0, 0x0005000f, model, 1, 0x6e69616d, 0};
	}

	std::string seal(std::string bytes)
	{
		digest d{};
		assert(hash(bytes, d));
		bytes.append(reinterpret_cast<const char*>(d.data()), d.size());
		return bytes;
	}

	void round_trip()
	{
		cache cold("private", {}, hash);
		code words;
		unsigned compiled = 0, called = 0;
		const auto translate = [&] { ++compiled; words = module(0); return true; };
		const auto create = [&] { ++called; return words == module(0); };
		assert(cold.resolve(0, "same", words, translate, create));
		assert(compiled == 1 && called == 1);
		const auto saved = cold.snapshot();
		assert(!saved.empty());
		cache warm("private", {}, hash);
		assert(warm.restore(saved));
		words.clear();
		assert(warm.resolve(0, "same", words, translate, create));
		assert(compiled == 1 && called == 2 && warm.snapshot().empty());
		assert(warm.resolve(0, "different", words, translate, create));
		assert(compiled == 2);
		assert(warm.resolve(4, "same", words, [&] { ++compiled; words = module(4); return true; },
			[&] { return words == module(4); }));
		assert(compiled == 3);

		// A cached shader rejected by the driver retries with normal GLSL.
		assert(warm.resolve(0, "same", words, translate, [&] { return ++called == 5; }));
		assert(compiled == 4 && called == 5);
		assert(!warm.resolve(0, "failure", words, [] { return false; }, create));
		assert(!warm.resolve(0, "failure", words, translate, [] { return false; }));
		assert(warm.resolve(0, "failure", words, translate, create));
		assert(compiled == 6);
		cache updated("private", digest{1}, hash);
		assert(updated.restore(saved));
		assert(updated.resolve(0, "same", words, translate, create));
		assert(compiled == 7);
	}

	void malformed()
	{
		cache c("private", {}, hash);
		code words;
		assert(c.resolve(0, "A", words, [&] { words = module(0); return true; }, [] { return true; }));
		auto bytes = c.snapshot();
		cache target("private", {}, hash);
		assert(!target.restore(bytes.substr(0, bytes.size() - 1)));
		auto flipped = bytes;
		flipped[cache::overhead] ^= 1;
		assert(!target.restore(flipped));
		bytes.resize(bytes.size() - sizeof(digest));
		const auto record = bytes.substr(cache::magic.size() + sizeof(digest));
		assert(!target.restore(seal(bytes + record))); // Duplicate key
		assert(!target.restore(seal(bytes + "truncated")));
		const auto data = cache::magic.size() + sizeof(digest) + cache::prefix;
		for (auto index : {data - 1, data, data + 5 * sizeof(word), data + 6 * sizeof(word)})
		{
			auto bad = bytes;
			bad[index] ^= 1;
			assert(!target.restore(seal(bad)));
		}
		unsigned compiled = 0;
		assert(target.resolve(0, "A", words, [&] { ++compiled; words = module(0); return true; }, [] { return true; }));
		assert(compiled == 1);
	}

	void spill()
	{
		using namespace uwp_shader;
		constexpr auto reserve = 1280ull << 20;
		static_assert(cache::pack_limit(0, reserve) == 0);
		static_assert(cache::pack_limit(reserve + cache::max_file * 2 - 1, reserve) == 0);
		static_assert(cache::pack_limit(reserve + cache::max_file * 2, reserve) == 1);
		static_assert(cache::pack_limit(reserve + cache::max_file * 3 - 1, reserve) == 1);
		static_assert(cache::pack_limit(reserve + cache::max_file * 3, reserve) == 2);
		static_assert(cache::pack_limit(reserve + cache::max_file * 4 - 1, reserve) == 2);
		static_assert(cache::pack_limit(reserve + cache::max_file * 4, reserve) == 3);
		static_assert(cache::pack_limit(reserve + cache::max_file * 5 - 1, reserve) == 3);
		static_assert(cache::pack_limit(reserve + cache::max_file * 5, reserve) == 4);
		static_assert(cache::pack_limit(reserve + (43u << 20) - 1, reserve) == 4);
		static_assert(cache::pack_limit(reserve + (43u << 20), reserve) == 5);
		static_assert(cache::pack_limit(reserve + (46u << 20) - 1, reserve) == 5);
		static_assert(cache::pack_limit(reserve + (46u << 20), reserve) == 6);
		static_assert(cache::pack_limit(reserve + (48u << 20) - 1, reserve) == 6);
		static_assert(cache::pack_limit(reserve + (48u << 20), reserve) == 7);
		static_assert(cache::pack_limit(~std::uint64_t{}, reserve) == 7);
		static_assert(cache::pack_limit(~std::uint64_t{}, reserve, "BCUS98148") == 7);
		static_assert(cache::pack_limit(reserve + (52u << 20) - 1, reserve, "BCUS98372") == 7);
		static_assert(cache::pack_limit(reserve + (52u << 20), reserve, "BCUS98372") == 8);
		static_assert(cache::pack_limit(reserve + (56u << 20) - 1, reserve, "BCUS98372") == 8);
		static_assert(cache::pack_limit(reserve + (56u << 20), reserve, "BCUS98372") == 9);
		static_assert(cache::max_total == (128u << 20) && cache::reserve == (256u << 20));
		static_assert(cache::fits(4u << 20, 96u << 20, 260u << 20));
		static_assert(!cache::fits(4u << 20, 96u << 20, (260u << 20) - 1));

		// Synthetic workload sized to fit 299 of 523 distinct modules in
		// the original pack. No driver is involved in this framing test.
		constexpr unsigned initial = 299, total = initial + 224;
		unsigned compiled = 0;
		std::shared_ptr<const code> owner;
		auto use = [&](cache& pack, unsigned i)
		{
			code words;
			const auto stage = (i % 2) * 4;
			assert(pack.resolve(stage, std::to_string(i), words, [&]
			{
				++compiled;
				words = module(stage);
				words.resize(7000, 0x00010000); // OpNop
				words[2] = i;
				return true;
			}, [&]
			{
				const auto& blob = owner ? *owner : words;
				return blob.size() == 7000 && blob[2] == i && blob[6] == stage;
			}, &owner));
		};
		std::string primary, extra;
		const unsigned prior = spirv_full.load();
		{
			cache one("private", {}, hash);
			for (unsigned i = 0; i < total; ++i) use(one, i);
			primary = one.snapshot();
			assert(spirv_full.load() - prior == total - initial);
			assert(compiled == total && !owner && one.snapshot(1).empty());
			assert(!one.restore(primary, 1));
		}
		{
			cache two("private", {}, hash, true);
			assert(two.packs() == 2 && two.filename(0) == "private" && two.filename(1) == "private.extra");
			assert(two.restore(primary));
			assert(!two.restore(primary, 2));
			compiled = 0;
			for (unsigned i = 0; i < total; ++i) use(two, i);
			assert(compiled == total - initial && owner && two.snapshot().empty());
			const auto keep = owner;
			use(two, total - 1);
			assert(owner == keep); // Identical immutable data used by both shaders.
			extra = two.snapshot(1);
			assert(!extra.empty() && extra.size() < cache::max_file);
			assert(spirv_bytes == primary.size() + extra.size());
		}
		assert(owner && owner->at(2) == total - 1); // Cache has shut down first.
		{
			cache reload("private", {}, hash, true);
			assert(reload.restore(primary));
			auto broken = extra;
			broken.back() ^= 1;
			assert(!reload.restore(broken, 1));
			compiled = 0;
			use(reload, 0); // A corrupt overflow never damages the base.
			assert(!compiled);
			assert(reload.restore(extra, 1));
			for (unsigned i = 0; i < total; ++i) use(reload, i);
			assert(!compiled && reload.snapshot().empty() && reload.snapshot(1).empty());
			for (unsigned i = total; i <= 2 * initial; ++i) use(reload, i);
			assert(!owner && spirv_full.load() - prior == total - initial + 1);
			assert(spirv_bytes <= cache::max_file * 2);
		}
	}

	void third_pack()
	{
		using namespace uwp_shader;
		// Model 188 retained and 33 skipped translations with synthetic
		// equal-sized modules. No actual game code or driver timings.
		constexpr unsigned count = 22298;
		constexpr auto per_bank = (cache::max_file - cache::overhead) / (cache::prefix + count * sizeof(word));
		static_assert(per_bank == 94);
		constexpr unsigned saved = 2 * per_bank, total = saved + 33;
		unsigned compiled = 0;
		auto use = [&](cache& pack, unsigned i)
		{
			code words;
			std::shared_ptr<const code> owner;
			assert(pack.resolve(4, std::to_string(i), words, [&]
			{
				++compiled;
				words = module(4);
				words.resize(count, 0x00010000);
				words[2] = i;
				return true;
			}, [&]
			{
				const auto& blob = owner ? *owner : words;
				return blob.size() == count && blob[2] == i;
			}, &owner));
			return !!owner;
		};
		const unsigned before = spirv_full.load();
		std::string primary, extra, last;
		{
			cache old("private", {}, hash, 1);
			for (unsigned i = 0; i < total; ++i) assert(use(old, i) == (i < saved));
			assert(compiled == total && spirv_full == before + 33);
			primary = old.snapshot();
			extra = old.snapshot(1);
			assert(old.snapshot(2).empty());
		}
		{
			cache next("private", {}, hash, 2);
			assert(next.packs() == 3 && next.filename(2) == "private.extra2");
			assert(next.restore(primary) && next.restore(extra, 1));
			assert(next.snapshot(2).empty());
			compiled = 0;
			for (unsigned i = 0; i < total; ++i) assert(use(next, i));
			assert(compiled == 33 && spirv_full == before + 33);
			assert(next.snapshot().empty() && next.snapshot(1).empty());
			last = next.snapshot(2);
			assert(!last.empty() && last.size() <= cache::max_file);
			assert(spirv_bytes == primary.size() + extra.size() + last.size());
		}
		{
			cache low("private", {}, hash, 1);
			assert(low.restore(primary) && low.restore(extra, 1) && !low.restore(last, 2));
			compiled = 0;
			for (unsigned i = 0; i < total; ++i) assert(use(low, i) == (i < saved));
			assert(compiled == 33 && spirv_full == before + 66);
		}
		{
			cache warm("private", {}, hash, 2);
			assert(warm.packs() == 3 && !warm.restore(last, 3));
			assert(warm.restore(primary) && warm.restore(extra, 1));
			last.back() ^= 1;
			assert(!warm.restore(last, 2));
			assert(spirv_bytes == primary.size() + extra.size());
			last.back() ^= 1;
			assert(warm.restore(last, 2));
			compiled = 0;
			for (unsigned i = 0; i < total; ++i) assert(use(warm, i));
			assert(!compiled && warm.snapshot(2).empty());
			for (unsigned i = total; i < 3 * per_bank; ++i) assert(use(warm, i));
			assert(!use(warm, 3 * per_bank) && spirv_full == before + 67);
			assert(spirv_bytes <= cache::max_file * 3);
			last = warm.snapshot(2);
		}
		// Restore the old three full packs unchanged. Only the overflow
		// bank needs to be written when the reserve admits a fourth pack.
		{
			cache next("private", {}, hash, 3);
			assert(next.packs() == 4 && next.filename(3) == "private.extra3");
			assert(next.restore(primary) && next.restore(extra, 1) && next.restore(last, 2));
			compiled = 0;
			for (unsigned i = 0; i < 4 * per_bank; ++i) assert(use(next, i));
			assert(compiled == per_bank && !use(next, 4 * per_bank));
			assert(next.snapshot().empty() && next.snapshot(1).empty() && next.snapshot(2).empty());
			const auto extra3 = next.snapshot(3);
			assert(!extra3.empty() && extra3.size() <= cache::max_file);
			cache warm("private", {}, hash, 3);
			assert(warm.restore(extra3, 3) && !warm.restore(extra3, 4));
			compiled = 0;
			for (unsigned i = 3 * per_bank; i < 4 * per_bank; ++i) assert(use(warm, i));
			assert(!compiled && warm.snapshot(3).empty());
		}
		// Three full packs and a partly occupied fourth. With the original
		// budget a late scene fills that pack and skips six translations.
		// A larger budget retains all thirty new modules in a small file.
		{
			constexpr unsigned start = 3 * per_bank + 70;
			cache partial("private", {}, hash);
			for (unsigned i = 3 * per_bank; i < start; ++i) assert(use(partial, i));
			const auto fourth = partial.snapshot();
			const auto load = [&](cache& c)
			{
				assert(c.restore(primary) && c.restore(extra, 1) && c.restore(last, 2) && c.restore(fourth, 3));
			};
			cache legacy("private", {}, hash, 3);
			load(legacy);
			for (unsigned i = start; i < start + 30; ++i) assert(use(legacy, i) == (i < 4 * per_bank));
			const auto old_write = legacy.snapshot(3).size();
			cache updated("private", {}, hash, 6);
			load(updated);
			assert(updated.packs() == 7 && updated.filename(4) == "private.extra4");
			assert(!updated.restore(primary, 4));
			for (unsigned i = start; i < start + 30; ++i) assert(use(updated, i));
			const auto before_write = updated.snapshot(3).size() + updated.snapshot(4).size();
			const auto avoided = updated.consolidate_additions();
			assert(avoided == fourth.size() && !updated.pending(3) && updated.pending(4));
			const auto delta = updated.snapshot(4);
			assert(delta.size() + avoided == before_write && delta.size() < old_write / 3);
			assert(delta.size() > cache::capacity[6] && delta.size() <= cache::capacity[4]);
			cache warm("private", {}, hash, 6);
			load(warm);
			assert(!warm.restore(delta, 6) && !warm.restore(delta, 7));
			assert(warm.restore(delta, 4));
			compiled = 0;
			for (unsigned i = 0; i < start + 30; ++i) assert(use(warm, i));
			assert(!compiled && !warm.consolidate_additions());
			for (unsigned bank = 0; bank < warm.packs(); ++bank) assert(!warm.pending(bank));
			// Check the individual ceilings and unchanged first four files.
			for (unsigned i = start + 30; i < 4 * per_bank + 93; ++i) assert(use(warm, i));
			assert(!use(warm, 4 * per_bank + 93));
			for (unsigned i = 4; i < 7; ++i)
			{
				const auto bytes = warm.snapshot(i).size();
				assert(bytes && bytes <= cache::capacity[i]);
			}
			assert(spirv_bytes <= (40u << 20));
			cache story("private", {}, hash, ~0u);
			assert(story.packs() == 9 && story.filename(8) == "private.extra8");
			assert(story.restore(primary) && story.restore(extra, 1) && story.restore(last, 2));
			for (unsigned bank = 3; bank < 7; ++bank) assert(story.restore(warm.snapshot(bank), bank));
			constexpr unsigned overflow = 4 * per_bank + 93;
			for (unsigned i = overflow; i < overflow + 60; ++i) assert(use(story, i));
			assert(spirv_bytes > (40u << 20) && spirv_bytes <= (48u << 20));
			for (unsigned bank = 0; bank < 7; ++bank) assert(!story.pending(bank));
			cache replay("private", {}, hash, 8);
			assert(replay.restore(story.snapshot(7), 7) && replay.restore(story.snapshot(8), 8));
			compiled = 0;
			for (unsigned i = overflow; i < overflow + 60; ++i) assert(use(replay, i));
			assert(!compiled);
		}
	}

	void small_additions()
	{
		// A small level transition used to rewrite both the almost-full
		// primary and the next bank. Keep the exact same keys and modules.
		const auto use = [](cache& pack, unsigned first, unsigned count, bool warm)
		{
			for (unsigned i = first; i < first + count; ++i)
			{
				code words;
				assert(pack.resolve(4, std::to_string(i), words, [&]
				{
					assert(!warm);
					words = module(4);
					words.resize(16000, 0x00010000);
					words[2] = i;
					return true;
				}, [&] { return words.size() == 16000 && words[2] == i; }));
			}
		};
		cache primary("private", {}, hash), secondary("private", {}, hash);
		use(primary, 0, 129, false);
		use(secondary, 129, 32, false);
		const auto a = primary.snapshot(), b = secondary.snapshot();
		cache updated("private", {}, hash, 3);
		assert(updated.restore(a) && updated.restore(b, 1));
		assert(!updated.consolidate_additions());
		use(updated, 161, 3, false);
		assert(updated.pending(0) && updated.pending(1) && !updated.pending(2));
		const auto before = updated.snapshot().size() + updated.snapshot(1).size();
		const auto avoided = updated.consolidate_additions();
		assert(avoided > (9u << 20));
		assert(!updated.pending(0) && !updated.pending(1) && updated.pending(2) && !updated.pending(4));
		assert(updated.snapshot().empty() && updated.snapshot(1).empty());
		const auto delta = updated.snapshot(2);
		assert(delta.size() + avoided == before && delta.size() == cache::overhead + 3 * (64000 + cache::prefix));
		assert(!updated.consolidate_additions());
		cache warm("private", {}, hash, 2);
		assert(warm.restore(a) && warm.restore(b, 1) && warm.restore(delta, 2));
		use(warm, 0, 164, true);
		assert(!warm.pending(0) && !warm.pending(1) && !warm.pending(2));
		// No unused bank this time. Only rewrite the smallest one.
		use(warm, 164, 2, false);
		assert(warm.consolidate_additions() && warm.pending(2) && !warm.pending(0) && !warm.pending(1));
		cache next("private", {}, hash, 2);
		assert(next.restore(a) && next.restore(b, 1) && next.restore(warm.snapshot(2), 2));
		use(next, 0, 166, true);
		// More than one file's worth of additions keeps the original layout.
		cache burst("private", {}, hash, 2);
		assert(burst.restore(a));
		use(burst, 129, 136, false);
		assert(!burst.consolidate_additions() && burst.pending(0) && burst.pending(1) && burst.pending(2));
		// A repair must invalidate the previous payload on disk too.
		cache repair("private", {}, hash, 1);
		assert(repair.restore(a));
		code words;
		unsigned calls = 0;
		assert(repair.resolve(4, "0", words, [&] { words = module(4); return true; },
			[&] { return ++calls == 2; }));
		assert(!repair.consolidate_additions() && repair.pending(0) && !repair.pending(1));
	}

	void exit_summary()
	{
		using namespace uwp_shader_exit;
		stats.reset();
		assert(!stats.read()[0] && !stats.read()[1]);
		stats.publish({}, 0);
		assert(!stats.read()[0] && stats.read()[1] == complete);
		stats.publish({9u << 20, 152884, 1, blocked | write_failed}, 1657);
		const auto saved = stats.read();
		assert((saved[0] & 65535) == 9216 && (saved[0] >> 16) == 150);
		assert(saved[1] == (complete | blocked | write_failed | 1u << 24 | 1657));
		stats.publish({1, 32u << 20, 4, memory_stop | snapshot_failed}, 0x1000000);
		assert(stats.read()[0] == 0x80000001u);
		assert(stats.read()[1] == (complete | memory_stop | snapshot_failed | 4u << 24 | 0xffffffu));
		stats.publish({~wide{}, ~wide{}, 99, 0}, ~wide{});
		assert(stats.read()[0] == 0xffffffffu && stats.read()[1] == 0x87ffffffu);
		stats.publish({0, 1024, 1, 0, 61, 9, 22685}, 22755);
		assert(stats.phases() == (61u | (9u << 10) | (2836u << 20)));
		stats.publish({0, 0, 0, 0, ~wide{}, ~wide{}, ~wide{}}, ~wide{});
		assert(stats.phases() == ~word{});
		stats.reset();
		assert(!stats.read()[0] && !stats.read()[1] && !stats.phases());
	}

	void changed_vertex_source()
	{
		cache pack("private", {}, hash);
		const auto before = "a" + std::string(uwp_depth_clip::old_expression);
		const auto after = "a" + std::string(uwp_depth_clip::new_expression);
		std::shared_ptr<const code> active;
		code words;
		const auto ok = []{ return true; };
		const auto translate = [&]{ words = module(0); return true; };
		const auto miss = []{ return false; };
		assert(pack.resolve(0, before, words, translate, ok, &active));
		assert(pack.resolve(4, before, words, [&]{ words = module(4); return true; }, ok));
		assert(pack.resolve(0, "unrelated", words, translate, ok));
		const auto original = pack.snapshot();
		assert(!pack.resolve(0, after, words, miss, ok));
		assert(!pack.resolve(0, after, words, translate, miss));
		assert(pack.snapshot() == original);
		assert(pack.resolve(0, after, words, [&]{ words = module(0); words[2] = 42; return true; }, ok));
		assert(active && (*active)[2] == 0);
		const auto updated = pack.snapshot();
		assert(updated.size() == original.size() && updated != original);
		cache next("private", {}, hash);
		assert(next.restore(updated));
		assert(next.resolve(0, after, words, miss, [&]{ return words[2] == 42; }));
		assert(!next.resolve(0, before, words, miss, ok));
		assert(next.resolve(4, before, words, miss, ok) && next.resolve(0, "unrelated", words, miss, ok));
		cache migrated("private", {}, hash, 1);
		assert(migrated.restore(original));
		assert(migrated.resolve(0, after, words, translate, ok));
		assert(!migrated.consolidate_additions() && migrated.pending(0) && !migrated.pending(1));
	}

	void shared_rejection_and_duplicate()
	{
		using namespace uwp_shader;
		cache pack("private", {}, hash, true);
		code words;
		std::shared_ptr<const code> first, second;
		const auto old_rejected = spirv_rejected.load(), old_duplicate = spirv_duplicate.load();
		const auto translate = [&] { words = module(0); return true; };
		const auto ok = [] { return true; };
		assert(pack.resolve(0, "odd", words, [&] { words = module(4); return true; }, ok, &first));
		assert(!first && spirv_rejected == old_rejected + 1);
		assert(pack.resolve(0, "valid", words, translate, ok, &first));
		assert(first && *first == module(0));

		// Device loss and memory pressure must preserve the warm entry.
		const auto invalid = spirv_invalid.load(), misses = spirv_misses.load();
		unsigned failed = 0;
		assert(!pack.resolve(0, "valid", words, [] { assert(false); return false; },
			[&] { ++failed; return false; }, &second, [] { return false; }));
		assert(failed == 1 && !second && spirv_invalid == invalid && spirv_misses == misses);
		assert(pack.resolve(0, "valid", words, [] { return false; }, ok, &second));
		assert(first == second);

		// Rejection drops the cache reference only. Existing shader and
		// replacement keep independent immutable modules.
		unsigned tries = 0;
		assert(pack.resolve(0, "valid", words, translate, [&]
		{
			if (!tries++) { assert(first == second); return false; }
			return !second && words == module(0);
		}, &second));
		assert(tries == 2 && second && first != second && *first == *second);

		// Simulate two workers overlapping while the first is translating.
		assert(pack.resolve(0, "race", words, [&]
		{
			assert(pack.resolve(0, "race", words, translate, ok, &second));
			return translate();
		}, ok, &first));
		assert(!first && second && words == module(0) && spirv_duplicate == old_duplicate + 1);

		// Downgrade and upgrade may leave one key in both files.
		auto same = pack.snapshot();
		cache reload("private", {}, hash, true);
		assert(reload.restore(same) && reload.restore(same, 1));
		assert(spirv_bytes == same.size());
		assert(reload.resolve(0, "race", words, [] { return false; }, ok, &first));
		assert(first && *first == module(0));
	}

	void concurrent()
	{
		cache c("private", {}, hash);
		std::array<std::thread, 8> workers;
		std::atomic<unsigned> builds{};
		const auto use = [&](cache& pack)
		{
			for (unsigned i = 0; i < 64; ++i)
			{
				code words;
				assert(pack.resolve(0, std::to_string(i), words, [&] { ++builds; words = module(0); return true; },
					[&] { return words == module(0); }));
			}
		};
		for (auto& t : workers) t = std::thread([&] { use(c); });
		for (auto& t : workers) t.join();
		assert(builds >= 64 && builds <= 512);
		cache next("private", {}, hash);
		assert(next.restore(c.snapshot()));
		builds = 0;
		use(next);
		assert(!builds && next.snapshot().empty());
	}
}

int main()
{
	assert(uwp_shader::spirv_path("", "BCUS98372").empty());
	assert(uwp_shader::spirv_path("private/", "../S98372").empty());
	assert(uwp_shader::spirv_path("private/", "BCUS98372") == "private/spirv-cache/BCUS98372.bin");
	assert(!cache::fits(cache::max_file + 1, 0, cache::reserve + cache::max_file));
	assert(!cache::fits(cache::max_file, cache::max_total - cache::max_file + 1, ~std::uint64_t{}));
	assert(!cache::fits(4096, 0, cache::reserve + 4095));
	assert(cache::fits(4096, 0, cache::reserve + 4096));
	round_trip();
	malformed();
	spill();
	third_pack();
	small_additions();
	exit_summary();
	changed_vertex_source();
	shared_rejection_and_duplicate();
	concurrent();
}
