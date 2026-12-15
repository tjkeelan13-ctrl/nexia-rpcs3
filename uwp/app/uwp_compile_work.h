#pragma once

#include <atomic>
#include <list>
#include <memory>
#include <mutex>
#include <utility>
#include <cstdint>

namespace uwp_work
{
	// Bucket selector for the live Xbox map only. The serialized shader
	// cache keeps its existing hash. Full state equality is still required.
	inline constexpr std::uint64_t draw_hash(std::uint32_t vp, std::uint32_t fp, std::uint64_t pass,
		std::uint32_t topology, std::uint32_t depth, std::uint32_t writes, std::uint32_t colors)
	{
		const std::uint64_t stages = (std::uint64_t{vp} << 32) | fp;
		const std::uint64_t state = topology | (depth << 8) | (writes << 16) | (colors << 24);
		std::uint64_t key = (stages * 0x9e3779b97f4a7c15ull) ^ (pass + state * 0x94d049bb133111ebull);
		key = (key ^ (key >> 30)) * 0xbf58476d1ce4e5b9ull;
		return key ^ (key >> 31);
	}

	// The map and its queued job share only this counter. No renderer or
	// guest pointers have to survive a cache lookup to update priority.
	using demand = std::shared_ptr<std::atomic<std::uint32_t>>;

	// Every asynchronous draw puts one token on an eligible compiler.
	// Whichever token runs next can service the most frequently requested
	// missing pipeline, even if another worker has a long private batch.
	// The oldest always wins ties and every fourth turn. No job is dropped.
	template<typename Job>
	class draw_queue
	{
		struct entry
		{
			demand misses;
			std::unique_ptr<Job> job;
		};
		std::mutex lock;
		std::list<entry> waiting;
		unsigned turn{};

	public:
		template<typename... Args>
		void push(demand misses, Args&&... args)
		{
			auto next = std::make_unique<Job>(std::forward<Args>(args)...);
			std::lock_guard guard(lock);
			waiting.push_back({std::move(misses), std::move(next)});
		}

		std::unique_ptr<Job> take()
		{
			std::lock_guard guard(lock);
			if (waiting.empty()) return {};
			auto best = waiting.begin();
			if (++turn % 4 && waiting.size() > 1)
			{
				std::uint32_t top = 0;
				unsigned inspected = 0;
				for (auto it = best; it != waiting.end() && inspected < 64; ++it, ++inspected)
				{
					const auto hits = it->misses->load(std::memory_order_relaxed);
					if (hits > top)
					{
						top = hits;
						best = it;
					}
				}
			}
			auto job = std::move(best->job);
			waiting.erase(best);
			return job;
		}

		void clear()
		{
			std::lock_guard guard(lock);
			waiting.clear();
			turn = 0;
		}
	};

	// A worker can be busy with a private batch even when its public queue is empty.
	template <typename Load>
	std::uint32_t least_loaded(std::uint32_t start, std::uint32_t count, Load load)
	{
		if (!count) return 0;
		std::uint32_t best = start % count;
		auto min_work = load(best);
		for (std::uint32_t i = 1; i < count && min_work; ++i)
		{
			const auto candidate = (start + i) % count;
			const auto work = load(candidate);
			if (work < min_work)
			{
				best = candidate;
				min_work = work;
			}
		}
		return best;
	}

	inline std::atomic<std::uint32_t> pipeline_builds{}, busy{};
	// Background LLVM workers publish pressure only while blocked by the
	// existing memory gate. Never reset a live gauge on a game change.
	inline std::atomic<std::uint32_t> memory_waiters{}, memory_stalls{};
	inline bool custom_pipeline_limit = false; // Read once before Vulkan startup.
	struct optimizer_wait
	{
		bool waiting = false;
		void begin()
		{
			if (waiting) return;
			waiting = true;
			++memory_waiters;
			++memory_stalls;
		}
		~optimizer_wait() { if (waiting) --memory_waiters; }
		optimizer_wait() = default;
		optimizer_wait(const optimizer_wait&) = delete;
		optimizer_wait& operator=(const optimizer_wait&) = delete;
	};

	// The reservation covers waiting in the mailbox, the worker's private
	// batch, compilation and its callback. Inline work is never queued.
	struct pipeline_load
	{
		std::atomic<std::uint32_t> count{};
		void reserve() { ++count; }
		struct running
		{
			pipeline_load& owner;
			explicit running(pipeline_load& load) : owner(load) { ++busy; }
			~running() { --owner.count; --busy; }
			running(const running&) = delete;
			running& operator=(const running&) = delete;
		};
	};

	// Avoid asking the driver to serialize the entire cache during a burst.
	// Bound the delay for games that keep generating pipelines indefinitely.
	inline constexpr bool save_due(bool changed, bool quiet, bool compiling, std::uint64_t since_save_us)
	{
		return changed && ((!compiling && (quiet || since_save_us >= 60'000'000)) || since_save_us >= 120'000'000);
	}
}
