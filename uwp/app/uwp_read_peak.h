#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>
#include <shared_mutex>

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

	struct waits
	{
		wide start{}, mount_start{}, acquired{};
	};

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
		read_lock(Mutex& volume, Mutex& handle, access mode, Clock now)
		{
			delay.start = now();
			if (mode == access::cursor) cursor = std::unique_lock(handle);
			if (mode == access::independent_offset) offset = std::shared_lock(handle);
			delay.mount_start = cursor || offset ? now() : delay.start;
			if (mode == access::exclusive) writer = std::unique_lock(volume);
			else reader = std::shared_lock(volume);
			delay.acquired = now();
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
			if (elapsed <= peak[0]) return;
			peak = {elapsed, static_cast<word>((std::min)(setup, wide{UINT32_MAX})), detail};
			breakdown = queue ? ms(queue->mount_start - queue->start) | (ms(end - transfer) << 16) : 0;
		}

		sample read(bool consume, word* extra = nullptr)
		{
			std::lock_guard lock(gate);
			const auto result = peak;
			if (extra) *extra = breakdown;
			if (consume)
			{
				peak = {};
				breakdown = 0;
			}
			return result;
		}
	};

	inline observer stats;
}
