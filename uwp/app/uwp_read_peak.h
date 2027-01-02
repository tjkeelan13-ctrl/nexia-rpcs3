#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

namespace uwp_read_peak
{
	using word = std::uint32_t;
	using wide = std::uint64_t;
	using sample = std::array<word, 3>;

	enum class mount : word { other, bdvd, hdd0, hdd1, usb };
	enum class access { exclusive, positioned, cursor, independent_offset, sync_offset };

	// Only plain, read-only HDD handles own an independent cursor here.
	// Keep the original discipline away from the HDDs. HDD wrappers may
	// refer to another handle (e.g. a file view), so exclude those even
	// when reading by offset.
	constexpr access policy(mount drive, bool regular, bool read_only, bool positioned, bool shared_flush = false)
	{
		if (drive == mount::hdd0 || drive == mount::hdd1)
		{
			if (!regular) return access::exclusive;
			if (read_only) return positioned ? access::independent_offset : access::cursor;
			// A writable descriptor can now sync under a shared mount lock.
			// Serialize offset reads on that handle without tagging it read-only.
			if (positioned && shared_flush && drive == mount::hdd1) return access::sync_offset;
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

	// Only LBP2 and LBP3 scratch volumes. Keep savedata, installed content,
	// wrappers, read-only closes and every other title on the old path.
	constexpr bool stream_flush(unsigned game, mount drive, bool regular, bool writable)
	{
		return (game == 2 || game == 3) && drive == mount::hdd1 && regular && writable;
	}

	struct flush_activity
	{
		std::atomic<word> active{}, shared{}, overlap{}, reacquired{}, drained{};
		word snapshot(bool consume)
		{
			const auto read = [consume](std::atomic<word>& field)
			{
				const word value = consume ? field.exchange(0, std::memory_order_relaxed) : field.load(std::memory_order_relaxed);
				return (std::min)(255u, value);
			};
			const auto bits = read(shared) | (read(overlap) << 8) | (read(reacquired) << 16);
			return bits ? 0xbe000000u | bits : 0;
		}
	};
	inline flush_activity flushes;

	// On a rejected MIX send, snapshot concurrent guest reads and cache
	// syncs. One atomic update keeps both counts in the same window.
	// The original queue-full count includes sends with neither active.
	struct mix_activity
	{
		std::atomic<wide> overlapping{};
		void rejected(bool reading, bool syncing)
		{
			if (reading || syncing)
				overlapping.fetch_add(wide{reading} | (wide{syncing} << 32), std::memory_order_relaxed);
		}
		word snapshot(bool consume)
		{
			const auto pair = consume ? overlapping.exchange(0, std::memory_order_relaxed) :
				overlapping.load(std::memory_order_relaxed);
			if (!pair) return 0;
			return 0xf0000000u | (std::min)(16383u, static_cast<word>(pair)) |
				((std::min)(16383u, static_cast<word>(pair >> 32)) << 14);
		}
	};
	inline mix_activity mix_io;

	enum class operation : word { write = 1, offset, fsync, datasync, close, close_sync };

	// A sleeping guest file thread need not be reading. Keep the longest
	// completed mutation/close and its initial lock wait in a single word
	// pair. No path, descriptor or guest data is collected.
	class mutation_peak
	{
		std::atomic<wide> peak{};
	public:
		void observe(wide start, wide acquired, wide end, mount drive, operation op,
			bool shared = false, bool reacquired = false)
		{
			if (acquired < start || end < acquired || end - start < 20'000) return;
			const auto us = (std::min)(wide{UINT32_MAX}, end - start);
			const auto wait_ms = (std::min)(wide{65535}, (acquired - start) / 1000);
			const auto data = (us << 32) | 0xbf000000u | (wait_ms << 8) |
				(word{reacquired} << 7) | (word{shared} << 6) | (static_cast<word>(op) << 3) |
				static_cast<word>(drive);
			auto previous = peak.load(std::memory_order_relaxed);
			while ((previous >> 32) < us && !peak.compare_exchange_weak(previous, data, std::memory_order_relaxed)) {}
		}

		std::array<word, 2> snapshot(bool consume)
		{
			const auto v = consume ? peak.exchange(0, std::memory_order_relaxed) : peak.load(std::memory_order_relaxed);
			return {static_cast<word>(v), static_cast<word>(v >> 32)};
		}
	};
	inline mutation_peak mutations;

	// A synchronous host flush doesn't advance the cursor. During it we
	// exclude all writers but let independent reads on HDD1 proceed. Take
	// the per-descriptor lock first, as in read_lock. Never release a file
	// handle, remove an FD or free its container under a shared lock.
	template<class Mutex>
	class flush_lock
	{
		std::unique_lock<Mutex> serial, writer;
		std::shared_lock<Mutex> reader;
		bool tracking{};

		void finish()
		{
			if (tracking) flushes.active.fetch_sub(1, std::memory_order_relaxed);
			tracking = false;
		}
	public:
		flush_lock(Mutex& volume, Mutex& handle, bool allow)
		{
			if (allow)
			{
				serial = std::unique_lock(handle);
				reader = std::shared_lock(volume);
				flushes.shared.fetch_add(1, std::memory_order_relaxed);
				flushes.active.fetch_add(1, std::memory_order_relaxed);
				tracking = true;
			}
			else writer = std::unique_lock(volume);
		}
		~flush_lock() { finish(); }

		// A failed atomic conversion can admit a writer. The caller
		// must revalidate the open file and flush again in that case.
		[[nodiscard]] bool before_close(bool slow_sync = false)
		{
			if (writer) return true;
			auto& volume = *reader.mutex();
			bool upgraded = volume.try_lock_upgrade();
			// Only on a slow shared HDD1 close. Give overlapping reads a
			// single chance to finish without opening a gap to a writer.
			// Never wait for a second flusher, or assume the file is clean
			// after dropping the shared lock.
			if (!upgraded && slow_sync && flushes.active.load(std::memory_order_relaxed) == 1)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
				upgraded = volume.try_lock_upgrade();
				if (upgraded) flushes.drained.fetch_add(1, std::memory_order_relaxed);
			}
			finish();
			if (upgraded)
			{
				reader.release();
				writer = std::unique_lock(volume, std::adopt_lock);
				return true;
			}
			reader.unlock();
			writer = std::unique_lock(volume);
			flushes.reacquired.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
	};

	// A known LBP2 profile sync holds the original exclusive HDD0 lock
	// from validation through final close. Lend access to one short read
	// of a different native file during FlushFileBuffers only. The extra
	// mutex is a lifetime barrier; the owner must recover it before any
	// descriptor or mapping can change. No guest path or ID is reported.
	struct backing
	{
		wide volume{}, low{}, high{};
		bool legacy{};
		explicit operator bool() const { return volume && (low || high); }
		bool distinct(backing other) const
		{
			return *this && other && legacy == other.legacy && volume == other.volume &&
				(low != other.low || high != other.high);
		}
	};

	backing identify_handle(void* native);
	struct no_handle { backing operator()() const { return {}; } };

	class profile_window
	{
		std::mutex gate;
		std::atomic<bool> active{};
		backing owner{};
		unsigned admitted{};

		struct interval
		{
			profile_window& state;
			bool& used;
			~interval()
			{
				state.active.store(false, std::memory_order_release);
				std::lock_guard lock(state.gate);
				used = state.admitted != 0;
				state.owner = {};
			}
		};
	public:
		// Called under the HDD0 writer lock, never for a guest write.
		template<class Sync>
		bool run(backing id, Sync sync)
		{
			if (!id)
			{
				sync();
				return false;
			}
			bool used = false;
			{
				interval scope{*this, used};
				{
					std::lock_guard lock(gate);
					owner = id;
					admitted = 0;
					active.store(true, std::memory_order_release);
				}
				sync();
			}
			return used;
		}

		template<class Query>
		std::unique_lock<std::mutex> try_read(mount drive, access mode, wide size, Query id)
		{
			if (drive != mount::hdd0 || mode != access::cursor || !size || size > 16384 ||
				!active.load(std::memory_order_acquire)) return {};
			std::unique_lock lock(gate, std::try_to_lock);
			// Query only while the owner pins the entire mount. Waiters
			// already queued on the original mutex keep their place.
			if (!lock || !active.load(std::memory_order_acquire) || admitted >= 16 ||
				!owner.distinct(id())) return {};
			++admitted;
			return lock;
		}
	};
	inline profile_window profile;

	struct waits
	{
		wide start{}, mount_start{}, acquired{};
		bool readonly_hdd{}, write{}, flush{}, concurrent{}, staged{}, batched{};
		wide host_us{};
		word calls{};
		bool fight_disc{}, level_disc{}, shared_flush{}, profile_read{};

		void select_disc(word game, mount drive, bool regular, bool read_only)
		{
			const bool eligible = drive == mount::bdvd && regular && read_only;
			fight_disc = eligible && (game == 5 || game == 6);
			level_disc = eligible && game >= 1 && game <= 3;
		}

		bool can_batch() const { return readonly_hdd || fight_disc || level_disc; }
	};

	// Keep protected destinations behind the normal guest copy. Batch
	// only checked, regular read-only HDD or selected disc ranges.
	template<class Fetch, class Copy, class Clock>
	wide staged_read(wide bytes, waits* trace, bool checked, Fetch fetch, Copy copy, Clock now)
	{
		const bool batch = checked && trace && trace->can_batch() && bytes >= (128u << 10);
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
	// descriptor. A shared flush owns the descriptor throughout. Seek,
	// write, final close and other mutators still require the whole mount.
	template<class Mutex>
	class read_lock
	{
		std::unique_lock<Mutex> cursor, writer;
		std::shared_lock<Mutex> offset, reader;
		std::unique_lock<std::mutex> profile_lease;

	public:
		waits delay{};

		template<class Clock, class Query = no_handle>
		read_lock(Mutex& volume, Mutex& handle, access mode, Clock now, mount drive = mount::other,
			wide bytes = 0, Query id = {})
		{
			delay.start = now();
			if (mode == access::cursor) cursor = std::unique_lock(handle);
			if (mode == access::independent_offset || mode == access::sync_offset) offset = std::shared_lock(handle);
			delay.readonly_hdd = mode == access::cursor || mode == access::independent_offset;
			delay.mount_start = cursor || offset ? now() : delay.start;
			const auto* disk = counters(drive);
			const auto writes = disk ? disk->writes.load(std::memory_order_relaxed) : 0u;
			const auto prior_flushes = disk ? disk->flushes.load(std::memory_order_relaxed) : 0u;
			profile_lease = profile.try_read(drive, mode, bytes, id);
			if (profile_lease) delay.profile_read = true;
			else if (mode == access::exclusive) writer = std::unique_lock(volume);
			else reader = std::shared_lock(volume);
			delay.acquired = now();
			if (drive == mount::hdd1 && delay.readonly_hdd && flushes.active.load(std::memory_order_relaxed))
			{
				delay.shared_flush = true;
				flushes.overlap.fetch_add(1, std::memory_order_relaxed);
			}
			if (disk && delay.acquired >= delay.mount_start + 10'000)
			{
				delay.write = writes != disk->writes.load(std::memory_order_relaxed);
				delay.flush = prior_flushes != disk->flushes.load(std::memory_order_relaxed);
			}
		}

		void unlock()
		{
			if (profile_lease) profile_lease.unlock();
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
				(word{queue->staged} << 27) | (word{queue->batched} << 28) | (word{queue->readonly_hdd} << 29) |
				(word{queue->shared_flush} << 30) | (word{queue->profile_read} << 31) : 0;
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
