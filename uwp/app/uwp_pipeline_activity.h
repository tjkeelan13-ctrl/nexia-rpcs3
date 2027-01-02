#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>

namespace uwp_work
{
	// The Series X automatic playback pool can reuse all eight preload
	// workers. The mailbox-only sentinel must stay outside the slot array.
	inline constexpr unsigned draw_lanes = 8;

	// Keep all four timings from a single completed automatic draw job.
	// A renderer worker must never wait for the report reader.
	class publication_peak
	{
		using wide = std::uint64_t;
		using sample = std::array<std::uint32_t, 4>;
		std::mutex gate;
		sample peak{};

	public:
		void observe(wide requested, wide claimed, wide queue_us, wide driver_us, wide published)
		{
			if (!claimed || claimed < requested || published < claimed || queue_us > claimed - requested) return;
			const auto total = published - requested;
			if (!total || total > UINT32_MAX || driver_us > UINT32_MAX) return;
			std::unique_lock lock(gate, std::try_to_lock);
			if (!lock || peak[0] >= total) return;
			peak = {static_cast<std::uint32_t>(total),
				static_cast<std::uint32_t>(claimed - requested - queue_us),
				static_cast<std::uint32_t>(queue_us), static_cast<std::uint32_t>(driver_us)};
		}

		sample read(bool consume)
		{
			std::lock_guard lock(gate);
			const auto value = peak;
			if (consume) peak = {};
			return value;
		}
	};
	inline publication_peak publication;

	// Only the graphics driver call is timed. GLSL compilation, time
	// waiting for a worker, compute pipelines and callbacks are separate.
	struct pipeline_sample
	{
		std::uint32_t active{}, peak{}, oldest_ms{}, longest_ms{}, completed{}, deferred{}, queued{}, peak_queued{};
	};

	class pipeline_activity
	{
		using count = std::atomic<std::uint32_t>;
		using stamp = std::atomic<std::uint64_t>;
		static_assert(stamp::is_always_lock_free);
		// The automatic pool tops out at twelve workers. Extra slots cover
		// inline calls. On overflow count the call without blocking it.
		std::array<stamp, 32> starts{};
		count active{}, peak{}, longest{}, completed{}, deferred{}, queued{}, peak_queued{};

		static void raise(count& value, std::uint32_t n)
		{
			auto seen = value.load(std::memory_order_relaxed);
			while (seen < n && !value.compare_exchange_weak(seen, n, std::memory_order_relaxed)) {}
		}

		static std::uint32_t elapsed(std::uint64_t then, std::uint64_t now)
		{
			if (now <= then) return 0;
			return now - then > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(now - then);
		}

	public:
		struct ticket
		{
			std::uint64_t start;
			unsigned slot;
		};

		// Before the new device's workers start. Never reset on a pool
		// resize or on shutdown: a final diagnostic can follow a clean quit.
		void reset()
		{
			peak.store(0, std::memory_order_relaxed);
			longest.store(0, std::memory_order_relaxed);
			completed.store(0, std::memory_order_relaxed);
			deferred.store(0, std::memory_order_relaxed);
			queued.store(0, std::memory_order_relaxed);
			peak_queued.store(0, std::memory_order_relaxed);
		}

		ticket enter(std::uint64_t now)
		{
			unsigned i = 0;
			for (; i < starts.size(); ++i)
			{
				if (starts[i].load(std::memory_order_relaxed)) continue;
				std::uint64_t empty = 0;
				if (starts[i].compare_exchange_strong(empty, now + 1, std::memory_order_relaxed)) break;
			}
			raise(peak, active.fetch_add(1, std::memory_order_relaxed) + 1);
			return {now, i};
		}

		void leave(ticket call, std::uint64_t now)
		{
			if (call.slot < starts.size()) starts[call.slot].store(0, std::memory_order_relaxed);
			active.fetch_sub(1, std::memory_order_relaxed);
			raise(longest, elapsed(call.start, now));
			completed.fetch_add(1, std::memory_order_relaxed);
		}

		std::uint32_t deferrals() const { return deferred.load(std::memory_order_relaxed); }
		std::uint32_t queued_calls() const { return queued.load(std::memory_order_relaxed); }

		void queue_size(std::uint32_t n)
		{
			queued.store(n, std::memory_order_relaxed);
			raise(peak_queued, n);
		}

		void defer() { deferred.fetch_add(1, std::memory_order_relaxed); }

		// A lock-free sample, so a driver call can finish as we read it.
		// Never expose a timestamp or a thread identifier to diagnostics.
		pipeline_sample snapshot(std::uint64_t now) const
		{
			pipeline_sample result{};
			result.active = active.load(std::memory_order_relaxed);
			result.peak = peak.load(std::memory_order_relaxed);
			result.longest_ms = longest.load(std::memory_order_relaxed);
			result.completed = completed.load(std::memory_order_relaxed);
			result.deferred = deferred.load(std::memory_order_relaxed);
			result.queued = queued.load(std::memory_order_relaxed);
			result.peak_queued = peak_queued.load(std::memory_order_relaxed);
			if (result.active)
			{
				for (const auto& marker : starts)
				{
					const auto start = marker.load(std::memory_order_relaxed);
					const auto age = start ? elapsed(start - 1, now) : 0;
					if (age > result.oldest_ms) result.oldest_ms = age;
				}
			}
			return result;
		}
	};

	inline pipeline_activity graphics;
	// Count claims rather than candidate comparisons. A duplicate is an
	// actual overlapping start, not necessarily a driver cache miss.
	inline std::atomic<std::uint32_t> pair_conflicts{}, pair_duplicates{};

	// Dozen can cache the shader translation independently of blend,
	// depth and stencil state. Two variants of a new pair started together
	// can both miss before the first one adds its translation. Use a pair
	// only to order similar live work, never to skip a build,
	// share a Vulkan object or decide whether a driver cache entry is valid.
	class shader_pairs
	{
		using marker = std::atomic<std::uint64_t>;
		std::array<marker, draw_lanes> live{};
		// Bounded hints for pairs that already had one successful build.
		// A collision here can only change scheduling order.
		std::array<marker, 256> done{};
		bool saw_conflict = false; // only touched under the automatic queue lock

		void finish(unsigned lane, bool success)
		{
			if (lane >= live.size()) return;
			const auto key = live[lane].load(std::memory_order_relaxed);
			if (key && success)
				done[key % done.size()].store(key, std::memory_order_relaxed);
			live[lane].store(0, std::memory_order_relaxed);
		}

	public:
		// These host-side scheduling hints never leave the compiler.
		static std::uint64_t signature(const void* vs, const void* fs)
		{
			if (!vs || !fs) return 0;
			const auto v = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(vs));
			const auto f = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(fs));
			const auto bits = (v * 0x9e3779b97f4a7c15ull) ^ (f * 0x94d049bb133111ebull);
			return bits ^ (bits >> 31);
		}

		// Queue lock serializes claims. Each automatic worker owns a lane
		// until its job completes and can release it without taking that lock.
		void claim(unsigned lane, std::uint64_t key)
		{
			if (lane >= live.size()) return;
			const bool duplicate = pending(key);
			if (saw_conflict || duplicate) pair_conflicts.fetch_add(1, std::memory_order_relaxed);
			if (duplicate) pair_duplicates.fetch_add(1, std::memory_order_relaxed);
			saw_conflict = false;
			live[lane].store(key, std::memory_order_relaxed);
		}

		bool candidate_busy(std::uint64_t key)
		{
			if (!pending(key)) return false;
			saw_conflict = true;
			return true;
		}

		bool pending(std::uint64_t key) const
		{
			if (!key || done[key % done.size()].load(std::memory_order_relaxed) == key) return false;
			for (const auto& pair : live)
				if (pair.load(std::memory_order_relaxed) == key) return true;
			return false;
		}

		class lease
		{
			shader_pairs& pairs;
			const unsigned lane;
			bool success = false;

		public:
			lease(shader_pairs& owner, unsigned index) : pairs(owner), lane(index) {}
			lease(const lease&) = delete;
			lease& operator=(const lease&) = delete;
			void complete() { success = true; }
			~lease() { pairs.finish(lane, success); }
		};

		// Called before any worker uses a new Vulkan device.
		void reset()
		{
			for (auto& slot : live) slot.store(0, std::memory_order_relaxed);
			for (auto& hint : done) hint.store(0, std::memory_order_relaxed);
			saw_conflict = false;
			pair_conflicts.store(0, std::memory_order_relaxed);
			pair_duplicates.store(0, std::memory_order_relaxed);
		}
	};
	inline shader_pairs draw_pairs;

	// A predicted rebuild uses the same Vulkan path. Count its CPU load
	// and keep the saver away, without charging it to a visible miss.
	inline thread_local bool predicting_draw = false;
	class prediction_scope
	{
		const bool previous = predicting_draw;
	public:
		prediction_scope() { predicting_draw = true; }
		prediction_scope(const prediction_scope&) = delete;
		prediction_scope& operator=(const prediction_scope&) = delete;
		~prediction_scope() { predicting_draw = previous; }
	};

	class graphics_call
	{
		static std::uint64_t millis()
		{
			using namespace std::chrono;
			return static_cast<std::uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
		}
		const bool record = !predicting_draw;
		const pipeline_activity::ticket token = record ? graphics.enter(millis()) : pipeline_activity::ticket{};

	public:
		graphics_call() = default;
		graphics_call(const graphics_call&) = delete;
		~graphics_call() { if (record) graphics.leave(token, millis()); }
	};
}
