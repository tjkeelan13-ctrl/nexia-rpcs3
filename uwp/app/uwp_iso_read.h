#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>

namespace uwp_iso
{
	// Restrict large speculative transfers to the calling guest read.
	struct stream_scope
	{
		static inline thread_local bool enabled{};
		bool previous;
		explicit stream_scope(bool allow) : previous(enabled) { enabled = allow; }
		~stream_scope() { enabled = previous; }
		stream_scope(const stream_scope&) = delete;
		stream_scope& operator=(const stream_scope&) = delete;
	};

	struct stream_stats
	{
		using wide = std::uint64_t;
		using word = std::uint32_t;
		std::atomic<wide> requests{}, hits{}, batches{}, usec{};
		std::atomic<wide> queued{}, adopted{}, ready{}, discarded{}, failed{};
		std::atomic<wide> wait_us{}, peak_wait{}, peak_background{}, peak_foreground{};

		static void peak(std::atomic<wide>& dest, wide value)
		{
			wide old = dest.load(std::memory_order_relaxed);
			while (old < value && !dest.compare_exchange_weak(old, value, std::memory_order_relaxed)) {}
		}

		// Window counts saturate separately. Keep background wall time
		// separate from the portion still blocking a guest demand.
		std::array<word, 4> detail36(bool consume)
		{
			const auto take = [consume](std::atomic<wide>& v)
			{
				return consume ? v.exchange(0, std::memory_order_relaxed) : v.load(std::memory_order_relaxed);
			};
			const auto pair = [](wide lo, wide hi)
			{
				return word((std::min)(lo, wide{65535})) | (word((std::min)(hi, wide{65535})) << 16);
			};
			return {pair(take(queued), take(adopted)),
				pair(take(ready), (std::min)(take(discarded), wide{255}) | ((std::min)(take(failed), wide{255}) << 8)),
				pair(take(wait_us) / 1000, take(peak_wait) / 1000),
				pair(take(peak_background) / 1000, take(peak_foreground) / 1000)};
		}

		void record_read(wide elapsed, bool batched)
		{
			usec.fetch_add(elapsed, std::memory_order_relaxed);
			if (batched) batches.fetch_add(1, std::memory_order_relaxed);
		}
		std::array<word, 2> snapshot(bool consume)
		{
			const auto take = [consume](std::atomic<wide>& v)
			{
				return consume ? v.exchange(0, std::memory_order_relaxed) : v.load(std::memory_order_relaxed);
			};
			const auto pack = [](word marker, wide a, wide b) -> word
			{
				return a || b ? marker | word((std::min)(a, wide{16383})) |
					(word((std::min)(b, wide{16383})) << 14) : 0;
			};
			return {pack(0xd0000000u, take(requests), take(hits)),
				pack(0xe0000000u, take(batches), take(usec) / 10000)};
		}
	};
	inline stream_stats stats;

	using image_read = bool (*)(void*, std::uint64_t, void*, unsigned);

	// One slot, one owner, no detached work. The foreground alone posts
	// jobs and consumes results under read_ahead's try-lock. The worker
	// touches only the inactive bank and never acquires a guest lock.
	class image_prefetch
	{
		using clock = std::chrono::steady_clock;
		void* const handle;
		image_read read;
		std::thread worker;
		std::mutex mutex;
		std::condition_variable wake;
		bool stop{}, busy{}, success{};
		void* destination{};
		std::uint64_t position{};
		unsigned amount{};
		clock::duration elapsed{};

		void run()
		{
			std::unique_lock lock(mutex);
			for (;;)
			{
				wake.wait(lock, [&]{ return busy || stop; });
				if (stop) return;
				// Until busy clears the owner cannot overwrite the job,
				// publish partial data, or reuse the destination bank.
				lock.unlock();
				const auto begin = clock::now();
				const bool ok = read(handle, position, destination, amount);
				const auto duration = clock::now() - begin;
				stats.peak(stats.peak_background, std::chrono::duration_cast<std::chrono::microseconds>(duration).count());
				if (!ok) stats.failed.fetch_add(1, std::memory_order_relaxed);
				lock.lock();
				elapsed = duration;
				success = ok;
				busy = false;
				wake.notify_all();
			}
		}

	public:
		image_prefetch(void* handle, image_read read) : handle(handle), read(read) {}

		~image_prefetch()
		{
			if (!worker.joinable()) return;
			{
				std::lock_guard lock(mutex);
				stop = true;
			}
			wake.notify_all();
			worker.join();
			if (amount) stats.discarded.fetch_add(1, std::memory_order_relaxed);
		}

		bool enabled() const { return read != nullptr; }

		void submit(std::uint64_t offset, void* dst, unsigned size)
		{
			if (!read || amount) return;
			if (!worker.joinable())
			{
#ifdef __cpp_exceptions
				try
				{
#endif
					worker = std::thread(&image_prefetch::run, this);
#ifdef __cpp_exceptions
				}
				catch (...)
				{
					read = nullptr;
					stats.failed.fetch_add(1, std::memory_order_relaxed);
					return;
				}
#endif
			}
			std::lock_guard lock(mutex);
			destination = dst;
			position = offset;
			amount = size;
			busy = true;
			stats.queued.fetch_add(1, std::memory_order_relaxed);
			wake.notify_one();
		}

		enum class result { miss, bypass, hit, failed };

		result claim(std::uint64_t offset, bool consecutive, unsigned& size, clock::duration& duration)
		{
			if (!amount) return result::miss;
			const bool match = consecutive && offset == position;
			std::unique_lock lock(mutex);
			if (!match)
			{
				// A seek never waits here. Until the other bank retires,
				// allow the original exact read but no new speculation.
				if (busy) return result::bypass;
				stats.discarded.fetch_add(1, std::memory_order_relaxed);
				amount = 0;
				return result::miss;
			}
			const bool waited = busy;
			if (busy)
			{
				const auto begin = clock::now();
				wake.wait(lock, [&]{ return !busy; });
				const auto us = std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - begin).count();
				stats.wait_us.fetch_add(us, std::memory_order_relaxed);
				stats.peak(stats.peak_wait, us);
			}
			size = amount;
			amount = 0;
			duration = elapsed;
			if (!success) return result::failed;
			stats.adopted.fetch_add(1, std::memory_order_relaxed);
			if (!waited)
			{
				stats.ready.fetch_add(1, std::memory_order_relaxed);
				stats.hits.fetch_add(1, std::memory_order_relaxed);
			}
			return result::hit;
		}
	};

	// Owned by a single read-only image handle that excludes writers.
	// Directory parsing and game streaming both issue reads by byte offset.
	class read_ahead
	{
		using offset_t = std::uint64_t;
		static constexpr unsigned capacity = 64 * 1024;
		std::array<unsigned char, capacity> bytes;
		std::mutex mutex;
		const offset_t length;
		offset_t first{}, next{};
		unsigned valid{}, stride{};
		static constexpr unsigned stream_limit = 1024 * 1024;
		std::unique_ptr<unsigned char[]> stream;
		offset_t start{}, expected{};
		unsigned available{}, step{}, window = 2, backoff{};
		static constexpr unsigned bank = stream_limit / 2;
		static constexpr unsigned fight_block = 128 * 1024;
		unsigned active{};
		bool overlap{};
		image_prefetch prefetch; // Destroyed before the banks.

		void advance(bool consecutive, unsigned count)
		{
			// After three consecutive MK9 reads we have evidence of
			// consumption. Keep the combined banks inside the existing
			// 1 MiB allocation. Do not prefetch a partial guest block.
			if (!overlap || !consecutive || count != fight_block || backoff || available > bank) return;
			const offset_t at = start + available;
			const offset_t limit = (std::min)(window, 4u);
			const unsigned blocks = static_cast<unsigned>((std::min)(limit, (length - at) / count));
			if (blocks) prefetch.submit(at, stream.get() + (active ^ bank), blocks * count);
		}

		template <class Read, class Clock>
		bool serve_stream(offset_t offset, void* out, unsigned count, Read& read, Clock& clock)
		{
			const bool consecutive = expected == offset && count == step;
			if (!consecutive) window = 2;
			expected = offset + count;
			step = count;
			if (count <= available && offset >= start && offset - start <= available - count)
			{
				std::memcpy(out, stream.get() + active + (offset - start), count);
				advance(consecutive, count);
				stats.hits.fetch_add(1, std::memory_order_relaxed);
				return true;
			}
			unsigned size = 0;
			std::chrono::steady_clock::duration duration{};
			const auto claim = prefetch.claim(offset, consecutive && count == fight_block, size, duration);
			if (claim == image_prefetch::result::bypass) return false;
			if (claim == image_prefetch::result::failed)
			{
				expected = 0;
				backoff = 2;
				return false;
			}
			if (claim == image_prefetch::result::hit)
			{
				active ^= bank;
				start = offset;
				available = size;
				window = duration < std::chrono::milliseconds(8) ? 4 : 2;
				if (duration >= std::chrono::milliseconds(50)) backoff = 2;
				std::memcpy(out, stream.get() + active, count);
				// The previous bank was consumed in order. Refill it while
				// the guest processes the first block of this bank.
				advance(consecutive, count);
				return true;
			}
			if (backoff)
			{
				--backoff;
				return false;
			}
			if (!consecutive) return false;
			const bool consumed = available && offset >= start && offset - start == available;
			// Grow only after the guest consumed a contiguous window and
			// its fill took less than half a frame at 60 Hz. A slow USB
			// transfer or a seek returns to two blocks. After a 50 ms
			// stall use exact reads for the next two misses as well.
			const unsigned blocks = consumed ? window : 2u;
			const unsigned target = (std::min)(stream_limit, count * blocks);
			const unsigned amount = static_cast<unsigned>((std::min)(length - offset, offset_t{target}));
			if (amount <= count) return false;
			if (!stream) stream.reset(new (std::nothrow) unsigned char[stream_limit]);
			if (!stream) return false;
			active = available = 0;
			const auto before = clock.now();
			const bool success = read(stream.get(), amount);
			const auto elapsed = clock.now() - before;
			stats.peak(stats.peak_foreground, std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
			if (!success)
			{
				expected = 0;
				return false;
			}
			// An eight-block MK9 fill can cross the 8 ms threshold even
			// when the preceding four blocks were fast. Step down to that
			// proven size only for a full 1 MiB read under 16 ms. A seek
			// or partial consumption still cancels it on the next request.
			if (elapsed < std::chrono::milliseconds(8)) window = (std::min)(8u, blocks * 2);
			else if (elapsed < std::chrono::milliseconds(16) && blocks == 8 && amount == stream_limit &&
				count == stream_limit / 8) window = 4;
			else window = 2;
			if (elapsed >= std::chrono::milliseconds(50)) backoff = 2;
			// Hot filesystem cache hits can be cheaper than waking a
			// worker. Keep the original 1 MiB path for those streams.
			overlap = prefetch.enabled() && count == fight_block && elapsed >= std::chrono::microseconds(200);
			if (overlap) window = (std::min)(window, 4u);
			start = offset;
			available = amount;
			std::memcpy(out, stream.get(), count);
			return true;
		}

	public:
		explicit read_ahead(offset_t size, void* handle = nullptr, image_read reader = nullptr)
			: length(size), prefetch(handle, reader) {}

		// On any miss, contention or failed speculation, leave the output
		// untouched and let the caller run its original exact-size read.
		template <class Read, class Clock = std::chrono::steady_clock>
		bool serve(offset_t offset, void* out, unsigned count, Read read, Clock clock = {})
		{
			if (!count || offset >= length || count > length - offset)
				return false;
			const bool large = count > capacity / 4;
			if (large)
			{
				if (!stream_scope::enabled || count > 256 * 1024) return false;
				stats.requests.fetch_add(1, std::memory_order_relaxed);
			}
			std::unique_lock lock(mutex, std::try_to_lock);
			if (!lock) return false;
			if (large) return serve_stream(offset, out, count, read, clock);

			const bool adjacent = next && offset == next;
			next = offset + count;
			if (!adjacent || stride != count) stride = 0;
			if (count <= valid && offset >= first && offset - first <= valid - count)
			{
				std::memcpy(out, bytes.data() + (offset - first), count);
				return true;
			}
			if (!adjacent) return false;

			// Grow only after a complete window of adjacent same-sized
			// requests. Short bursts and directory probes keep their original
			// budget. Reuse the same buffer and issue just one host request.
			unsigned target = std::clamp(count * 8, 4096u, capacity);
			if (stride >= 2048 && offset >= first && offset - first == valid)
				target = (std::min)(capacity, valid * 2);
			const auto amount = static_cast<unsigned>((std::min)(length - offset, offset_t{target}));
			if (amount == count) return false;
			valid = 0;
			if (!read(bytes.data(), amount))
			{
				next = 0;
				return false;
			}
			first = offset;
			valid = amount;
			stride = count;
			std::memcpy(out, bytes.data(), count);
			return true;
		}
	};
}
