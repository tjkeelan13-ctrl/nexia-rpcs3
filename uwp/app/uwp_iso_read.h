#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>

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

		template <class Read, class Clock>
		bool serve_stream(offset_t offset, void* out, unsigned count, Read& read, Clock& clock)
		{
			const bool consecutive = expected == offset && count == step;
			if (!consecutive) window = 2;
			expected = offset + count;
			step = count;
			if (count <= available && offset >= start && offset - start <= available - count)
			{
				std::memcpy(out, stream.get() + (offset - start), count);
				stats.hits.fetch_add(1, std::memory_order_relaxed);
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
			available = 0;
			const auto before = clock.now();
			if (!read(stream.get(), amount))
			{
				expected = 0;
				return false;
			}
			const auto elapsed = clock.now() - before;
			// An eight-block MK9 fill can cross the 8 ms threshold even
			// when the preceding four blocks were fast. Step down to that
			// proven size only for a full 1 MiB read under 16 ms. A seek
			// or partial consumption still cancels it on the next request.
			if (elapsed < std::chrono::milliseconds(8)) window = (std::min)(8u, blocks * 2);
			else if (elapsed < std::chrono::milliseconds(16) && blocks == 8 && amount == stream_limit &&
				count == stream_limit / 8) window = 4;
			else window = 2;
			if (elapsed >= std::chrono::milliseconds(50)) backoff = 2;
			start = offset;
			available = amount;
			std::memcpy(out, stream.get(), count);
			return true;
		}

	public:
		explicit read_ahead(offset_t size) : length(size) {}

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
