#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <vector>

namespace uwp_read_peak
{
	using word = std::uint32_t;
	using wide = std::uint64_t;
	using sample = std::array<word, 3>;

	enum class mount : word { other, bdvd, hdd0, hdd1, usb };
	enum class access { exclusive, positioned, cursor, independent_offset };

	// Only plain, read-only HDD handles own an independent cursor here.
	// Keep the original discipline away from the HDDs. HDD wrappers may
	// refer to another handle (e.g. a file view), so exclude those even
	// when reading by offset.
	constexpr access policy(mount drive, bool regular, bool read_only, bool positioned)
	{
		if (drive == mount::hdd0 || drive == mount::hdd1)
		{
			if (!regular) return access::exclusive;
			if (read_only) return positioned ? access::independent_offset : access::cursor;
		}
		return positioned ? access::positioned : access::exclusive;
	}

	// Compare completion counts on the two sides of the mount lock.
	// Only the fixed HDD mounts have a unique lock per reported class.
	struct alignas(64) completions
	{
		std::atomic<word> writes{}, flushes{};
	};
	inline std::array<completions, 2> disks{};
	inline completions* counters(mount drive)
	{
		return drive == mount::hdd0 ? &disks[0] : drive == mount::hdd1 ? &disks[1] : nullptr;
	}

	inline void completed(mount drive, bool flush)
	{
		if (auto* disk = counters(drive))
			(flush ? disk->flushes : disk->writes).fetch_add(1, std::memory_order_relaxed);
	}

	struct waits
	{
		wide start{}, mount_start{}, acquired{};
		bool readonly_hdd{}, write{}, flush{}, concurrent{}, staged{}, batched{};
		wide host_us{};
		word calls{};
		bool fight_disc{};
	};

	// Keep protected destinations behind the normal guest copy. Batch
	// only checked, regular read-only HDD or selected fight disc ranges.
	template<class Fetch, class Copy, class Clock>
	wide staged_read(wide bytes, waits* trace, bool checked, Fetch fetch, Copy copy, Clock now)
	{
		const bool batch = checked && trace && (trace->readonly_hdd || trace->fight_disc) && bytes >= (128u << 10);
		if (trace)
		{
			trace->staged = true;
			trace->batched = batch;
		}
		const auto capacity = (std::min)(bytes, wide{batch ? 262144u : 65536u});
		std::vector<unsigned char> buffer(static_cast<std::size_t>(capacity));
		wide result = 0;
		while (result < bytes)
		{
			const auto block = (std::min)(bytes - result, capacity);
			const auto start = trace ? now() : 0;
			const auto n = fetch(result, buffer.data(), block);
			if (trace)
			{
				const auto end = now();
				if (end > start) trace->host_us += end - start;
				++trace->calls;
			}
			copy(result, buffer.data(), n);
			result += n;
			if (n < block) break;
		}
		return result;
	}

	// Cursor first: never occupy a mount while queued behind the same
	// descriptor. Only these two read paths use the cursor gate. Seek,
	// write, close, AIO and other mutators still require the whole mount.
	template<class Mutex>
	class read_lock
	{
		std::unique_lock<Mutex> cursor, writer;
		std::shared_lock<Mutex> offset, reader;

	public:
		waits delay{};

		template<class Clock>
		read_lock(Mutex& volume, Mutex& handle, access mode, Clock now, mount drive = mount::other)
		{
			delay.start = now();
			if (mode == access::cursor) cursor = std::unique_lock(handle);
			if (mode == access::independent_offset) offset = std::shared_lock(handle);
			delay.readonly_hdd = mode == access::cursor || mode == access::independent_offset;
			delay.mount_start = cursor || offset ? now() : delay.start;
			const auto* disk = counters(drive);
			const auto writes = disk ? disk->writes.load(std::memory_order_relaxed) : 0u;
			const auto flushes = disk ? disk->flushes.load(std::memory_order_relaxed) : 0u;
			if (mode == access::exclusive) writer = std::unique_lock(volume);
			else reader = std::shared_lock(volume);
			delay.acquired = now();
			if (disk && delay.acquired >= delay.mount_start + 10'000)
			{
				delay.write = writes != disk->writes.load(std::memory_order_relaxed);
				delay.flush = flushes != disk->flushes.load(std::memory_order_relaxed);
			}
		}

		void unlock()
		{
			if (reader) reader.unlock();
			if (writer) writer.unlock();
			if (offset) offset.unlock();
			if (cursor) cursor.unlock();
		}
	};

	// All values describe the same completed read. Never hold the gate
	// during I/O. The transfer includes guest copies and scheduler delays.
	// Emulated drive sleeps are outside the measured interval.
	class observer
	{
		std::mutex gate;
		sample peak{};
		word breakdown{};
		std::array<word, 2> overlap{};

	public:
		void observe(wide start, wide transfer, wide end, wide requested, wide done,
			mount drive, word type, bool positioned, const waits* queue = nullptr)
		{
			if (!requested || transfer < start || end < transfer || end - start < 20'000) return;
			if (queue && (queue->start < start || queue->mount_start < queue->start ||
				queue->acquired < queue->mount_start || queue->acquired > transfer)) return;
			const auto elapsed = static_cast<word>((std::min)(end - start, wide{UINT32_MAX}));
			const auto setup = queue ? queue->acquired - queue->mount_start : transfer - start;
			const auto bytes = static_cast<word>((std::min)(requested, wide{0xffffff}));
			const auto detail = (bytes << 8) | (word{queue != nullptr} << 7) | (word{done < requested} << 6)
				| (word{positioned} << 5) | ((type & 3u) << 3) | static_cast<word>(drive);
			const auto ms = [](wide us){ return static_cast<word>((std::min)(us / 1000, wide{65535})); };
			std::lock_guard lock(gate);
			// Byte counts refer to all completed slow reads, not just
			// the longest one. Neither overlap flag establishes causality.
			const auto count = [&](unsigned shift)
			{
				if (((overlap[0] >> shift) & 255u) != 255) overlap[0] += 1u << shift;
			};
			if (queue)
			{
				if (setup >= (end - start) / 2) count(0);
				if (queue->write) count(8);
				if (queue->flush) count(16);
				if (queue->concurrent) count(24);
			}
			if (elapsed <= peak[0]) return;
			overlap[1] = queue ? ms(queue->staged ? queue->host_us : end - transfer) |
				((std::min)(255u, queue->staged ? queue->calls : 1u) << 16) |
				(word{queue->write} << 24) | (word{queue->flush} << 25) | (word{queue->concurrent} << 26) |
				(word{queue->staged} << 27) | (word{queue->batched} << 28) | (word{queue->readonly_hdd} << 29) : 0;
			peak = {elapsed, static_cast<word>((std::min)(setup, wide{UINT32_MAX})), detail};
			breakdown = queue ? ms(queue->mount_start - queue->start) | (ms(end - transfer) << 16) : 0;
		}

		sample read(bool consume, word* extra = nullptr, std::array<word, 2>* io = nullptr)
		{
			std::lock_guard lock(gate);
			const auto result = peak;
			if (extra) *extra = breakdown;
			if (io) *io = overlap;
			if (consume)
			{
				peak = {};
				breakdown = 0;
				overlap = {};
			}
			return result;
		}
	};

	inline observer stats;
}
