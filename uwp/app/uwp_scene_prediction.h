#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace uwp_shader
{
	// The progress dialog runs on the renderer. Refresh its two fields
	// together while workers link. Never throttle the skip control.
	struct progress_gate
	{
		unsigned last{};
		std::uint64_t previous_us{};
		unsigned cost_us{};

		// The UI can spend tens of milliseconds in each progress draw
		// while eight workers are linking. Aim for ~8% of that thread
		// where possible. Bound the interval to 100–300 ms, smooth
		// occasional stalls and keep the skip input on the original path.
		void presented(std::uint64_t elapsed)
		{
			const auto sample = static_cast<unsigned>((std::min)(elapsed, std::uint64_t{50'000}));
			cost_us = cost_us ? (3 * cost_us + sample) / 4 : sample;
		}

		bool due(unsigned done, unsigned count, std::uint64_t now, bool skipping)
		{
			if (done <= last) return false;
			const unsigned interval = (std::clamp)(cost_us * 12, 100'000u, 300'000u);
			if (last && done < count && !skipping && now >= previous_us && now - previous_us < interval) return false;
			last = done;
			previous_us = now;
			return true;
		}
	};

	inline thread_local bool in_disk_link = false;
	struct link_scope
	{
		bool prior = in_disk_link;
		link_scope() { in_disk_link = true; }
		~link_scope() { in_disk_link = prior; }
		link_scope(const link_scope&) = delete;
	};

	struct launch_cost
	{
		using word = std::uint32_t;
		using wide = std::uint64_t;
		std::atomic<word> calls{}, slow{}, cached{}, peak_lanes{}, longest_us{}, active{}, unsupported{};
		std::atomic<word> presented{}, combined{}, read_ms{}, link_ms{};
		std::atomic<word> descriptors{};
		std::atomic<wide> progress_us{}, driver_us{};

		void reset()
		{
			calls = slow = cached = peak_lanes = longest_us = active = unsupported = 0;
			presented = combined = read_ms = link_ms = descriptors = 0;
			progress_us = driver_us = 0;
		}

		static void peak(std::atomic<word>& dest, word value)
		{
			auto old = dest.load(std::memory_order_relaxed);
			while (old < value && !dest.compare_exchange_weak(old, value, std::memory_order_relaxed)) {}
		}

		void entering()
		{
			peak(peak_lanes, active.fetch_add(1, std::memory_order_relaxed) + 1);
		}

		void completed(wide us, bool used_cache)
		{
			active.fetch_sub(1, std::memory_order_relaxed);
			calls.fetch_add(1, std::memory_order_relaxed);
			if (used_cache) cached.fetch_add(1, std::memory_order_relaxed);
			if (us >= 50'000) slow.fetch_add(1, std::memory_order_relaxed);
			driver_us.fetch_add(us, std::memory_order_relaxed);
			peak(longest_us, static_cast<word>((std::min)(us, wide{UINT32_MAX})));
		}

		static word pair(wide low, wide high)
		{
			return static_cast<word>((std::min)(low, wide{65535}) | ((std::min)(high, wide{65535}) << 16));
		}

		std::array<word, 6> read() const
		{
			return {pair(calls, slow), static_cast<word>((std::min)(driver_us.load() / 1000, wide{UINT32_MAX})),
				pair(cached, peak_lanes), pair(presented, progress_us.load() / 1000),
				longest_us.load(), pair(combined, unsupported)};
		}
	};
	inline launch_cost launch19;

	// Launch counters only. Stage identities stay local to the read/link
	// passes and never enter the report, a cache key or persistent storage.
	struct preload_stats
	{
		using word = std::uint32_t;
		std::atomic<word> timing{}, counts{}, pairs{}, stages{};

		static word halves(std::uint64_t lo, std::uint64_t hi)
		{
			return static_cast<word>(std::min<std::uint64_t>(lo, 65535) | (std::min<std::uint64_t>(hi, 65535) << 16));
		}
		void reset()
		{
			timing = counts = pairs = stages = 0;
		}
		std::array<word, 4> read() const
		{
			return {timing.load(), counts.load(), pairs.load(), stages.load()};
		}
	};
	inline preload_stats lbp2_preload;

	// Disk workers join before link workers start. Spread related PSOs
	// over those workers so the first use of a stage can release its
	// compile_once lock and the driver can publish a linked pair. No
	// worker waits for another. A permutation never filters a state.
	class link_schedule
	{
	public:
		using key = std::pair<std::uintptr_t, std::uintptr_t>;
		static constexpr unsigned capacity = 8192;
		std::vector<key> keys;
		std::vector<std::uint64_t> hints;

	private:
		std::vector<unsigned> order;
		unsigned lanes{};
		struct proximity
		{
			unsigned pairs{}, stages{};
		};

		// Count jobs with the same pair (2) or either stage (1)
		// among the preceding worker slots. These are ordering proxies,
		// not measured driver cache misses or worker wait times.
		unsigned conflict(unsigned pos, unsigned candidate) const
		{
			const auto& current = keys[candidate];
			unsigned rank = 0;
			for (unsigned i = 1; i < lanes && i <= pos; ++i)
			{
				const auto& prior = keys[order[pos - i]];
				if (current == prior) return 2;
				if (current.first == prior.first || current.second == prior.second) rank = 1;
			}
			return rank;
		}

		proximity measure() const
		{
			proximity score{};
			for (unsigned i = 0; i < order.size(); ++i)
			{
				const auto rank = conflict(i, order[i]);
				score.pairs += rank == 2;
				score.stages += rank != 0;
			}
			return score;
		}

	public:
		void begin(unsigned count, unsigned workers, bool spread)
		{
			lbp2_preload.reset();
			keys.clear();
			hints.clear();
			order.clear();
			if (!spread || workers < 2 || workers > 32 || count < 128 || count > capacity) return;
			keys.resize(count);
			hints.resize(count);
			lanes = workers;
		}

		template<typename Cold>
		void prepare(unsigned count, std::uint64_t read_ms, Cold cold)
		{
			if (!count || count > keys.size()) return;
			keys.resize(count);
			order.resize(count);
			for (unsigned i = 0; i < count; ++i) order[i] = i;
			// A cold variant can otherwise claim first use of a shader
			// needed in the opening scene and force two synchronous links.
			// Keep every candidate. Postponement is still decided by the
			// actual stage IDs under the pipeline mutex, never by a hint.
			const unsigned opening = static_cast<unsigned>(std::stable_partition(order.begin(), order.end(),
				[&](unsigned i) { return !cold(hints[i]); }) - order.begin());
			const auto original = order;
			const auto before = measure();
			const auto spread_nearby = [&]
			{
				// Pull a nearby independent job forward and preserve the
				// relative order of the remaining jobs.
				for (unsigned pos = 1; pos < count; ++pos)
				{
					const unsigned end = std::min(pos < opening ? opening : count, pos + 4 * lanes);
					auto best = pos;
					auto cost = conflict(pos, order[pos]);
					for (auto i = pos + 1; cost && i < end; ++i)
					{
						const auto next = conflict(pos, order[i]);
						if (next < cost) { best = i; cost = next; }
					}
					if (best != pos) std::rotate(order.begin() + pos, order.begin() + best, order.begin() + best + 1);
				}
			};
			if (before.stages) spread_nearby();
			auto after = measure();
			if (after.pairs > before.pairs || after.stages > before.stages ||
				(after.pairs == before.pairs && after.stages == before.stages))
			{
				after = before;
				order = original;
			}
			// A long run of the same stage can exhaust all independent
			// work in the local scan. MK9 still had 711 nearby overlaps
			// in 1,381 links. Interleave distant runs within each partition,
			// then retain the result only if neither overlap score worsens.
			if (after.stages > count / 8 && count >= 8 * lanes)
			{
				auto first = order;
				const auto interleave = [&](unsigned begin, unsigned end)
				{
					const unsigned rows = (end - begin + 2 * lanes - 1) / (2 * lanes);
					unsigned out = begin;
					for (unsigned row = 0; row < rows; ++row)
					for (unsigned i = begin + row; i < end; i += rows)
						order[out++] = original[i];
				};
				interleave(0, opening);
				interleave(opening, count);
				spread_nearby();
				const auto spread = measure();
				if (spread.pairs <= after.pairs && spread.stages <= after.stages &&
					(spread.pairs < after.pairs || spread.stages < after.stages))
					after = spread;
				else order = std::move(first);
			}
			std::sort(keys.begin(), keys.end());
			const auto unique = std::unique(keys.begin(), keys.end()) - keys.begin();
			lbp2_preload.timing = preload_stats::halves(read_ms / 10, 0);
			lbp2_preload.counts = preload_stats::halves(count, unique);
			lbp2_preload.pairs = preload_stats::halves(before.pairs, after.pairs);
			lbp2_preload.stages = preload_stats::halves(before.stages, after.stages);
		}

		void prepare(unsigned count, std::uint64_t read_ms)
		{
			prepare(count, read_ms, [](std::uint64_t) { return false; });
		}

		unsigned index(unsigned pos) const
		{
			return order.empty() ? pos : order[pos];
		}

		void finish(std::uint64_t link_ms)
		{
			if (!keys.empty()) lbp2_preload.timing.fetch_or(preload_stats::halves(0, link_ms / 10));
			decltype(keys){}.swap(keys);
			decltype(hints){}.swap(hints);
			decltype(order){}.swap(order);
		}
	};

	// Renderer-local first-use order. Only non-executable scheduling hints
	// are written to disk. Never deserialize driver keys or shader handles.
	class scene_plan
	{
	public:
		using id = std::uint64_t;
		using stamp = std::pair<std::int64_t, id>;
		// Retain a larger upcoming scene than the window in which a worker
		// may actually start a speculative link. Neither changes the budget.
		static constexpr unsigned capacity = 4096, ahead = 64, retain = 256;
		static constexpr id signature = 0x314e414c50535852ull; // RXSPLAN1
		static constexpr unsigned max_bytes = (capacity + 2) * sizeof(id);
	private:
		// The route starts with persisted observations, followed by weaker
		// preload hints and finally first uses learned during this session.
		// Only real game lookups can enter the saved order.
		std::vector<id> route, used;
		std::unordered_map<id, unsigned> index;
		std::unordered_set<id> seen;
		// Scratch for the startup link pass only. Stage IDs are renderer
		// handles, so never persist them or reuse them in a later session.
		std::vector<bool> cold;
		std::unordered_set<unsigned> vertices, fragments;
		unsigned deferred_count{};
		// Fight variants must have an earlier link of this exact pair.
		// Keep only renderer-local IDs, never handles, across the link pass.
		std::unordered_set<id> opening_pairs;
		std::vector<id> refill;
		unsigned refill_cursor{}, defer_limit{};
		unsigned restored{}, seeded{};
		unsigned cursor{}, seek{}, alternate{}, gaps{};
		bool matched = false, locked = false, long_route = false;
		void append(id token)
		{
			if (route.size() < capacity && index.try_emplace(token, static_cast<unsigned>(route.size())).second)
				route.push_back(token);
		}
		unsigned proximity(id token) const
		{
			const auto it = index.find(token);
			if (it == index.end() || it->second < cursor || it->second - cursor >= retain) return 0;
			return retain - (it->second - cursor);
		}
		static id checksum(std::span<const id> data)
		{
			id value = 14695981039346656037ull;
			for (const auto word : data) value = (value ^ word) * 1099511628211ull;
			return value;
		}
	public:
		bool enabled{}, fight{}, levels{};
		bool level_queue() const { return levels && !fight && postponed >= 256; }
		unsigned scheduled{}, ready_hits{}, reclaims{}, adopted{};
		unsigned from_preload{}, new_states{}, new_stages{}, unseen_retired{};
		unsigned postponed{}, late_links{};
		bool restore(std::span<const id> data)
		{
			if (data.size() < 4 || data.size() > capacity + 2 || data.front() != signature ||
				checksum(data.first(data.size() - 1)) != data.back() || !route.empty()) return false;
			auto entries = data.subspan(1, data.size() - 2);
			decltype(index) fresh;
			for (unsigned i = 0; i < entries.size(); ++i)
				if (!entries[i] || !fresh.emplace(entries[i], i).second) return false;
			index.swap(fresh);
			route.assign(entries.begin(), entries.end());
			restored = static_cast<unsigned>(entries.size());
			return true;
		}

		// Compact the scheduling survey only. Every candidate still goes
		// through full pipeline equality and the normal driver path. Distinct
		// filenames can describe the same validated recipe after remapping.
		template<class Token>
		void seed_links(std::vector<stamp>& dates, std::span<id> tokens, std::size_t count, bool story, Token token)
		{
			if (!count || count > dates.size() || count > tokens.size() || count > link_schedule::capacity) return;
			dates.resize(count);
			bool complete = true;
			for (unsigned i = 0; i < count; ++i)
			{
				tokens[i] = dates[i].second = token(i);
				if (!tokens[i] || dates[i].first <= 0) complete = false;
			}
			std::sort(dates.begin(), dates.end(), [](const stamp& a, const stamp& b)
			{
				return a.second == b.second ? a.first < b.first : a.second < b.second;
			});
			dates.erase(std::unique(dates.begin(), dates.end(), [](const stamp& a, const stamp& b)
			{
				return a.second == b.second;
			}), dates.end());
			if (dates.size() > capacity) return;
			seed(dates, complete, story);
		}

		// Last writes of cached descriptors often follow the original level
		// order. A copied cache can have identical or missing dates. Use
		// distinct dates only, after loading finishes, never worker order.
		void seed(std::span<stamp> files, bool complete = true, bool story = false)
		{
			if (files.empty() || files.size() > capacity || !used.empty() || seeded ||
				(restored == capacity && !(story && complete))) return;
			std::sort(files.begin(), files.end());
			const auto valid = [](const stamp& file) { return file.first > 0 && file.second; };
			const auto first = std::find_if(files.begin(), files.end(), valid);
			if (first == files.end()) return;
			const bool ordered = std::any_of(first, files.end(), [&](const stamp& file)
				{ return valid(file) && file.first != first->first; });
			// A copied directory may have one timestamp. Only use actual
			// saved first-use order in that case, and only if the current
			// LBP listing validates the entire candidate set.
			if (!ordered && (!story || fight || !complete || restored <= 2048)) return;
			if (ordered)
				for (const auto& file : files)
					if (valid(file)) append(file.second);
			seeded = static_cast<unsigned>(route.size()) - restored;

			// Automatic speculative admission tops out at 1152 pipelines.
			// Extra LBP2 retention should never add startup work.
			// Count only distinct keys present on this launch. An old route
			// can contain stale keys, and a partial listing has no safe tail.
			// With no prior fight, load every state. A restored MK9
			// route protects the entire observed history, including old
			// stages and arenas appended by earlier sessions.
			if (fight && restored < 256) return;
			const unsigned ceiling = fight ? 768 : 1152;
			if (!enabled || !complete || files.size() <= ceiling || route.size() <= ceiling) return;
			std::vector<std::int64_t> dates(route.size());
			unsigned present = 0;
			for (const auto& file : files)
			{
				if (!valid(file)) continue;
				const auto it = index.find(file.second);
				if (it == index.end() || dates[it->second]) continue;
				dates[it->second] = file.first;
				++present;
			}
			if (present <= ceiling || (!ordered && present != files.size())) return;
			if (fight)
			{
				// Require a substantial matching history and complete
				// metadata. A copied or stale cache should load normally.
				if (present != files.size() ||
					std::count_if(dates.begin(), dates.begin() + restored, [](auto t) { return t != 0; }) < 256) return;
				// Preserve an opening margin of new materials and avoid
				// splitting a timestamp group. Limit the later work to a
				// fraction of startup even on a cache rich in variants.
				constexpr unsigned margin = 64;
				if (seeded <= margin) return;
				const auto cutoff = dates[restored + margin - 1];
				defer_limit = (std::min)(192u, present / 6);
				cold.resize(route.size());
				for (unsigned i = restored + margin; i < dates.size(); ++i)
					cold[i] = dates[i] > cutoff;
				return;
			}
			// A saved route appends old levels after the last session's
			// actual uses. Linking its entire history can evict the opening
			// scene before the first playable frame. Count only keys still
			// present and always compile the first use of each shader stage.
			long_route = story && present > 2048 && restored > 1792;

			// Keep the opening scene, leaving some room for additional
			// stage combinations and idle prediction. Prefer real draw order
			// to file dates, even when the cache was copied in reverse.
			// Never split a group with the same timestamp at the cutoff.
			unsigned keep = 1024, history = 1792;
			std::int64_t cutoff = 0;
			cold.resize(route.size());
			for (unsigned i = 0; i < dates.size(); ++i)
			{
				if (!dates[i]) continue;
				if (i < restored)
				{
					if (history) --history;
					else if (long_route) cold[i] = true;
				}
				if (keep)
				{
					--keep;
					if (i >= restored) cutoff = dates[i];
				}
				else if (i >= restored && dates[i] > cutoff) cold[i] = true;
			}
		}

		bool later_variant(id token) const
		{
			if ((!long_route && !fight) || cold.empty() || !token) return false;
			const auto it = index.find(token);
			return it != index.end() && it->second < cold.size() && cold[it->second];
		}

		// Serialized with recipe insertion. Keep a link for every distinct
		// vertex and fragment stage regardless of worker arrival order.
		// Only secondary states from the unobserved tail can be deferred.
		bool postpone_preload(id token, unsigned vertex, unsigned fragment)
		{
			if (cold.empty()) return false;
			const auto it = index.find(token);
			if (it == index.end() || it->second >= cold.size()) return false;
			if (fight)
			{
				const id pair = (id{vertex} << 32) | fragment;
				if (opening_pairs.insert(pair).second || !cold[it->second] || deferred_count >= defer_limit) return false;
				refill.push_back(token);
				++deferred_count;
				return true;
			}
			const bool new_vertex = vertices.insert(vertex).second;
			const bool new_fragment = fragments.insert(fragment).second;
			if (new_vertex || new_fragment || !cold[it->second]) return false;
			if (levels) refill.push_back(token);
			++deferred_count;
			return true;
		}

		void finish_preload()
		{
			// Publish on the renderer only after all preload workers joined.
			postponed = deferred_count;
			decltype(opening_pairs){}.swap(opening_pairs);
			// Claims can finish out of order. Refill the oldest missing
			// material first, after the regular near-scene scan.
			std::sort(refill.begin(), refill.end(), [this](id a, id b) { return index.at(a) < index.at(b); });
			// Only the first group of postponed story materials can
			// follow the near-scene scan. These are validated recipes in
			// recorded/inferred order, never worker completion order.
			if (levels && !fight) refill.resize(level_queue() ? (std::min)(refill.size(), std::size_t{192}) : 0);
			decltype(cold){}.swap(cold);
			decltype(vertices){}.swap(vertices);
			decltype(fragments){}.swap(fragments);
		}

		std::vector<id> save() const
		{
			// A menu-only launch should not displace a longer route.
			if (used.size() < 2) return {};
			std::vector<id> data{signature};
			data.insert(data.end(), used.begin(), used.end());
			for (unsigned i = 0; i < restored; ++i)
			{
				if (data.size() > capacity) break;
				if (!seen.contains(route[i])) data.push_back(route[i]);
			}
			if (data.size() == restored + 1 && std::equal(route.begin(), route.begin() + restored, data.begin() + 1)) return {};
			data.push_back(checksum(data));
			return data;
		}

		bool known(id token) const { return index.contains(token); }
		unsigned previous() const { return restored; }
		unsigned inferred() const { return seeded; }
		unsigned recorded() const { return static_cast<unsigned>(used.size()); }

		// Only a first use or a return after a long gap can move the cursor.
		// The recorded order stays unique, but a level restart in the same
		// process can still resynchronize after two nearby forward matches.
		void observe(id token, bool returning = false)
		{
			if (!token) return;
			if (used.size() < capacity && seen.insert(token).second)
			{
				used.push_back(token);
				returning = false;
			}
			else if (!returning) return;
			auto it = index.find(token);
			if (it == index.end())
			{
				append(token);
				if (++gaps >= 8) { locked = matched = false; alternate = 0; }
				return;
			}
			gaps = 0;
			const unsigned pos = it->second;
			const auto nearby = [pos](unsigned start) { return pos >= start && pos - start < ahead; };
			const bool confirmed = alternate && nearby(alternate);
			if (!confirmed && !nearby(cursor))
			{
				if (!returning && !alternate && locked && pos < cursor && cursor - pos <= 8) return;
				// A reused material can be hundreds of positions behind the
				// current shot. Pause speculative links and retain the current
				// neighborhood until another distinct key confirms the jump.
				// Store the NEXT expected position so 0 is always unambiguous.
				alternate = pos + 1;
				return;
			}
			locked = matched || confirmed;
			matched = true;
			alternate = 0;
			cursor = pos + 1;
			seek = cursor;
		}

		// Soft victim ordering only, including during a pressure trim. The
		// progress dialog can flip while preloading is still in progress.
		// Protect the beginning of a route even before the first game draw.
		unsigned rank(id token) const
		{
			return matched || used.empty() ? proximity(token) : 0u;
		}

		unsigned retention(id token, bool observed, bool returned) const
		{
			const auto weight = proximity(token);
			if (weight && (matched || used.empty())) return retain + 2 + weight;
			if (returned) return retain + 2;
			// A burst of unfamiliar states stops speculative work. Still
			// use the last position to order never-visited preloads, above
			// expired one-shot draws and below recurring materials.
			if (observed) return 0;
			if (long_route && !weight)
			{
				// Prefer the next part of the last played route over its
				// remote tail. Keep the 256-key immediate range stronger.
				const auto it = index.find(token);
				if (it != index.end() && it->second >= cursor && it->second - cursor < 1792)
					return 2 + (1791 - (it->second - cursor)) / 8;
			}
			return 1u + weight;
		}

		void retired(id token, bool unseen)
		{
			unseen_retired += unseen;
			// The bounded scan may have skipped this recipe when it was
			// resident. Reconsider it next time idle admission succeeds.
			if (!locked || seek <= cursor) return;
			if (auto it = index.find(token); it != index.end() && it->second >= cursor && it->second < seek)
				seek = it->second;
		}

		bool nearby_pending() const { return seek < route.size() && seek < cursor + ahead; }
		bool pending() const { return locked && !alternate && (nearby_pending() || refill_cursor < refill.size()); }
		template<typename Missing>
		id next(Missing missing)
		{
			// Even a table full of resident entries costs at most eight probes
			// per eligible flip. The caller serializes with the live cache.
			for (unsigned i = 0; i < 8 && pending(); ++i)
			{
				const auto token = nearby_pending() ? route[seek++] : refill[refill_cursor++];
				if (missing(token)) return token;
			}
			return 0;
		}
	};

	// Idle LBP2 prediction used a 1,152-object ceiling even with over
	// 2,000 resident links. Spend only a portion of *already granted*
	// retention, leaving room for real draws. Pressure still wins.
	inline constexpr unsigned prediction_limit(bool story, unsigned normal, unsigned retained,
		unsigned free_mib, unsigned reserve, unsigned video_free, bool fight = false, unsigned level_links = 0)
	{
		// Keep space for demand and never start new background work
		// at the lower retention threshold.
		if (fight && normal > 512 && retained >= 1536 && video_free >= 640 &&
			free_mib >= 2048 && free_mib - 768 >= reserve)
			return (std::max)(normal, retained - 128);
		if (!story || normal <= 512 || retained < 2048 || video_free < 512 ||
			free_mib < 1664 || free_mib - 384 < reserve) return normal;
		// The 2,680-link opening in .42 could never use a 2,560-slot
		// idle allowance. Admit up to 192 deferred links on roomy
		// devices only. Keep at least 128 free slots for real draws.
		if (!fight && level_links >= 2048 && level_links <= 2816 && retained >= level_links + 128 &&
			video_free >= 1024 && free_mib >= 2304 && free_mib - 1024 >= reserve)
			return (std::min)(level_links + 192, retained - 128);
		// The extra LBP2 capacity above the previous large-cache
		// cutoff is for existing programs and real draws only.
		return (std::max)(normal, (retained > 2688 ? 2560u : retained) - 128);
	}

	inline bool predict_when_idle(unsigned free_mib, unsigned reserve, unsigned queued,
		bool pressure, bool audio, bool late, unsigned active, unsigned limit)
	{
		return limit && active < limit && !queued && !pressure && !audio && !late &&
			free_mib >= 1344 && free_mib - 64 >= reserve;
	}
}
