#include "uwp_iso_read.h"
#include "uwp_read_peak.h"
#include <array>
#include <cassert>
#include <thread>
#include <vector>

static void check_mutation_peak()
{
	using namespace uwp_read_peak;
	mutation_peak p;
	p.observe(10, 9, 50'000, mount::hdd1, operation::write);
	p.observe(10, 50'001, 50'000, mount::hdd1, operation::write);
	p.observe(10, 10, 20'009, mount::hdd1, operation::write);
	assert(!p.snapshot(false)[0]);
	p.observe(50, 50, 20'050, mount::hdd0, operation::fsync);
	assert(p.snapshot(false)[0] == 0xbf00001au);
	std::thread a([&]{ p.observe(1, 2'000'001, 25'540'001, mount::hdd1, operation::close_sync, true, true); });
	std::thread b([&]{ p.observe(1, 1, 25'540'000, mount::bdvd, operation::offset); });
	a.join();
	b.join();
	const auto slow = p.snapshot(false);
	assert(slow[0] == 0xbf07d0f3u && slow[1] == 25'540'000);
	assert(p.snapshot(true) == slow && !p.snapshot(false)[0] && !p.snapshot(false)[1]);
	p.observe(0, 100'000'000, UINT64_MAX, mount::usb, operation::datasync);
	const auto capped = p.snapshot(true);
	assert(capped[0] == 0xbfffff24u && capped[1] == UINT32_MAX);
}

static void check_cache_flush()
{
	using namespace uwp_read_peak;
	static_assert(stream_flush(2, mount::hdd1, true, true));
	static_assert(!stream_flush(1, mount::hdd1, true, true));
	static_assert(stream_flush(3, mount::hdd1, true, true));
	static_assert(!stream_flush(3, mount::hdd1, false, true));
	static_assert(!stream_flush(3, mount::hdd1, true, false));
	static_assert(!stream_flush(3, mount::hdd0, true, true));
	static_assert(!stream_flush(4, mount::hdd1, true, true));
	static_assert(!stream_flush(2, mount::hdd0, true, true));
	static_assert(!stream_flush(2, mount::hdd1, false, true));
	static_assert(!stream_flush(2, mount::hdd1, true, false));
	constexpr auto sync_mode = policy(mount::hdd1, true, false, true, true);
	static_assert(sync_mode == uwp_read_peak::access::sync_offset);
	static_assert(policy(mount::hdd1, true, false, true) == uwp_read_peak::access::positioned);
	static_assert(policy(mount::hdd1, true, false, false, true) == uwp_read_peak::access::exclusive);
	static_assert(policy(mount::hdd1, false, false, true, true) == uwp_read_peak::access::exclusive);

	// Standard shared_mutex has no atomic upgrade. Exercise a competing
	// reader and the revalidation path explicitly.
	struct volume_lock : std::shared_mutex
	{
		bool try_lock_upgrade() { return false; }
	} cache, writer, stream;
	{
		flush_lock guard(cache, writer, stream_flush(3, mount::hdd1, true, true));
		std::thread story([&]
		{
			assert(!cache.try_lock() && !writer.try_lock() && !writer.try_lock_shared());
			read_lock data(cache, stream, uwp_read_peak::access::cursor, []{ return 0u; }, mount::hdd1);
			assert(data.delay.readonly_hdd && data.delay.shared_flush && flushes.active == 1);
			observer observation;
			observation.observe(0, 0, 33'333, 65536, 65536, mount::hdd1, 0, false, &data.delay);
			std::array<word, 2> io{};
			observation.read(true, nullptr, &io);
			assert(io[1] == 0x60010021u);
		});
		story.join();
		assert(!guard.before_close());
		std::thread closing([&]{ assert(!cache.try_lock_shared() && !writer.try_lock()); });
		closing.join();
	}
	assert(!flushes.active && flushes.snapshot(true) == 0xbe010101u && !flushes.snapshot(false));
	{
		read_lock offset(cache, writer, sync_mode, []{ return 0u; }, mount::hdd1);
		assert(!offset.delay.readonly_hdd);
		std::thread check([&]
		{
			assert(!writer.try_lock());
			flush_lock independent(cache, stream, true);
		});
		check.join();
	}
	assert(flushes.snapshot(true) == 0xbe000001u);
	{
		flush_lock guard(cache, writer, false);
		assert(guard.before_close());
		std::thread exclusive([&]{ assert(!cache.try_lock_shared()); });
		exclusive.join();
	}
	// Model the RPCS3 mutex's atomic, single-reader conversion. There
	// must be exactly one unlock, in write mode, with no unlocked gap.
	struct model
	{
		int held = 0;
		void lock_shared() { assert(!held); held = 1; }
		void unlock_shared() { assert(held == 1); held = 0; }
		void lock() { assert(!held); held = 2; }
		void unlock() { assert(held == 2); held = 0; }
		bool try_lock_upgrade() { assert(held == 1); held = 2; return true; }
	} drive, fd;
	{
		flush_lock guard(drive, fd, true);
		assert(drive.held == 1 && fd.held == 2 && guard.before_close());
		assert(drive.held == 2 && fd.held == 2 && !flushes.active);
	}
	assert(!drive.held && !fd.held && flushes.snapshot(true) == 0xbe000001u);
	{
		flush_lock sync(drive, fd, true);
		assert(drive.held == 1 && fd.held == 2 && flushes.active == 1);
	}
	assert(!drive.held && !fd.held && !flushes.active && flushes.snapshot(true) == 0xbe000001u);
	struct draining : model
	{
		unsigned attempts{};
		bool try_lock_upgrade()
		{
			assert(held == 1);
			return ++attempts == 2 && model::try_lock_upgrade();
		}
	} volume, descriptor;
	for (bool slow : {false, true})
	{
		volume.attempts = 0;
		{
			flush_lock close(volume, descriptor, true);
			assert(close.before_close(slow) == slow);
			assert(volume.held == 2 && descriptor.held == 2 && !flushes.active);
			assert(volume.attempts == 1u + slow);
		}
		assert(!volume.held && !descriptor.held);
		assert(flushes.snapshot(true) == (slow ? 0xbe000001u : 0xbe010001u));
		assert(flushes.drained.exchange(0) == unsigned(slow));
	}
}

static void check_profile_flush()
{
	using namespace uwp_read_peak;
	using mode = uwp_read_peak::access;
	const auto writer = []{ return backing{1, 3, 5}; };
	const auto story = []{ return backing{1, 7, 5}; };
	const auto clock = []{ return 0u; };
	unsigned calls = 0;
	assert(!profile.run({}, [&]{ ++calls; }));
	assert(calls == 1);
	assert(!profile.run(writer(), [&]
	{
		for (auto id : {backing{}, writer(), backing{2, 4, 5}, backing{1, 7, 5, true}})
			assert(!profile.try_read(mount::hdd0, mode::cursor, 2048, [&]{ return id; }));
		for (auto access : {mode::independent_offset, mode::exclusive, mode::positioned, mode::sync_offset})
			assert(!profile.try_read(mount::hdd0, access, 2048, story));
		for (auto drive : {mount::hdd1, mount::bdvd, mount::usb, mount::other})
			assert(!profile.try_read(drive, mode::cursor, 2048, story));
		assert(!profile.try_read(mount::hdd0, mode::cursor, 0, story));
		assert(!profile.try_read(mount::hdd0, mode::cursor, 16385, story));
	}));
	assert(profile.run(writer(), [&]
	{
		for (unsigned i = 0; i < 16; ++i)
			assert(profile.try_read(mount::hdd0, mode::cursor, 16384, story));
		assert(!profile.try_read(mount::hdd0, mode::cursor, 2048, story));
	}));
	assert(!profile.try_read(mount::hdd0, mode::cursor, 2048, story));

	// Model the three synchronization sites. A queued reader stays on
	// the original lock. A different handle on the same file also waits.
	struct volume_lock : std::shared_mutex
	{
		std::atomic<unsigned> queued{};
		void lock_shared() { ++queued; std::shared_mutex::lock_shared(); }
		bool try_lock_upgrade() { return false; }
	};
	for (auto op : {operation::fsync, operation::datasync, operation::close_sync})
	{
		volume_lock disk, fd, stream, alias, early;
		std::thread before, same, other;
		std::atomic<bool> started{}, release{}, done{};
		std::atomic<unsigned> full_waits{};
		{
			flush_lock flush(disk, fd, false);
			before = std::thread([&]
			{
				read_lock queued(disk, early, mode::cursor, clock, mount::hdd0, 2048, story);
				assert(!queued.delay.profile_read);
				++full_waits;
			});
			while (disk.queued != 1) std::this_thread::yield();
			const bool overlap = profile.run(writer(), [&]
			{
				same = std::thread([&]
				{
					read_lock saved(disk, alias, mode::cursor, clock, mount::hdd0, 2048, writer);
					assert(!saved.delay.profile_read);
					++full_waits;
				});
				while (disk.queued != 2) std::this_thread::yield();
				other = std::thread([&]
				{
					// Rename, write, close and ordinary shared operations stay excluded.
					assert(!disk.try_lock() && !disk.try_lock_shared());
					read_lock playing(disk, stream, mode::cursor, clock, mount::hdd0, 14336, story);
					assert(playing.delay.profile_read && playing.delay.readonly_hdd);
					observer observation;
					observation.observe(0, 0, 33'333, 14336, 14336, mount::hdd0, 0, false, &playing.delay);
					std::array<word, 2> io{};
					observation.read(true, nullptr, &io);
					assert(io[1] == 0xa0010021u);
					started = true;
					while (!release) std::this_thread::yield();
					done = true;
				});
				while (!started) std::this_thread::yield();
				assert(!stream.try_lock() && !stream.try_lock_shared());
				assert(!profile.try_read(mount::hdd0, mode::cursor, 2048, story));
				release = true;
			});
			assert(overlap && done && !full_waits);
			if (op == operation::close_sync) assert(flush.before_close());
			std::thread renaming([&]{ assert(!disk.try_lock() && !disk.try_lock_shared()); });
			renaming.join();
		}
		other.join();
		same.join();
		before.join();
		assert(full_waits == 2);
	}
}

static void check_read_locks()
{
	using namespace uwp_read_peak;
	using mode = uwp_read_peak::access;
	static_assert(policy(mount::hdd0, true, true, false) == mode::cursor);
	static_assert(policy(mount::hdd1, true, true, true) == mode::independent_offset);
	static_assert(policy(mount::hdd0, true, false, false) == mode::exclusive);
	static_assert(policy(mount::hdd1, false, true, true) == mode::exclusive);
	static_assert(policy(mount::hdd1, false, true, false) == mode::exclusive);
	static_assert(policy(mount::bdvd, true, true, false) == mode::exclusive);
	static_assert(policy(mount::usb, true, true, true) == mode::positioned);

	std::shared_mutex volume, a, b;
	const auto clock = []{ return 0u; };
	{
		unsigned n = 0;
		read_lock first(volume, a, mode::cursor, [&]{ return ++n; });
		assert(first.delay.start == 1 && first.delay.mount_start == 2 && first.delay.acquired == 3);
		std::thread concurrent([&]
		{
			// No mutation or same-descriptor read, even by offset, while
			// one cursor advances. Another file may make progress.
			assert(!volume.try_lock() && !a.try_lock() && !a.try_lock_shared());
			read_lock second(volume, b, mode::cursor, clock);
			second.unlock();
		});
		concurrent.join();
	}
	{
		read_lock first(volume, a, mode::independent_offset, clock);
		std::thread concurrent([&]
		{
			assert(!volume.try_lock() && !a.try_lock());
			read_lock second(volume, a, mode::independent_offset, clock);
		});
		concurrent.join();
		first.unlock();
	}
	{
		read_lock writer(volume, a, mode::exclusive, clock);
		std::thread check([&]{ assert(!volume.try_lock_shared()); });
		check.join();
	}

	// Model simultaneous cursor readers and an exclusive seek/write.
	unsigned pos = 0;
	std::array<std::thread, 4> workers;
	for (unsigned i = 0; i < workers.size(); ++i)
		workers[i] = std::thread([&, i]
		{
			for (unsigned j = 0; j < 2000; ++j)
			{
				read_lock lock(volume, a, i ? mode::cursor : mode::exclusive, clock);
				++pos;
			}
		});
	for (auto& worker : workers) worker.join();
	assert(pos == 8000);

	observer reports;
	// The four stages are scheduled independently. Mount queue time
	// must not include cursor delay, setup or the actual transfer.
	word detail = 0;
	waits queued{200, 3'201, 4'802'473};
	reports.observe(100, 4'802'480, 4'821'490, 16'384, 16'384, mount::hdd1, 0, false, &queued);
	const auto peek = reports.read(false, &detail);
	assert((peek == sample{4'821'390, 4'799'272, 16'384u << 8 | 0x83}));
	assert(detail == (19u << 16 | 3u));
	queued.acquired = 1;
	reports.observe(100, 4'802'480, 9'821'490, 16'384, 16'384, mount::hdd1, 0, false, &queued);
	assert(reports.read(true, &detail) == peek && detail == (19u << 16 | 3u));
	assert(reports.read(false, &detail) == sample{} && !detail);
	queued = waits{0, 80'000'000, 80'000'000};
	reports.observe(0, 80'000'000, 160'000'000, 32, 31, mount::bdvd, 0, true, &queued);
	assert((reports.read(true, &detail) == sample{160'000'000, 0, 32u << 8 | 0xe1}));
	assert(detail == UINT32_MAX);
}

static void check_peaks()
{
	using namespace uwp_read_peak;
	observer reports;
	reports.observe(100, 101, 20'099, 1024, 1024, mount::hdd0, 0, false);
	reports.observe(100, 99, 20'100, 1024, 1024, mount::hdd0, 0, false);
	reports.observe(100, 20'101, 20'100, 1024, 1024, mount::hdd0, 0, false);
	reports.observe(100, 101, 20'100, 0, 0, mount::hdd0, 0, false);
	assert(reports.read(false) == sample{});
	reports.observe(100, 109, 20'100, 2048, 2048, mount::bdvd, 0, false);
	assert((reports.read(false) == sample{20'000, 9, (2048u << 8) | 1u}));
	reports.observe(100, 19'001, 21'000, UINT64_MAX, 2048, mount::hdd1, 2, true);
	reports.observe(100, 101, 21'000, 1, 0, mount::usb, 0, false);
	assert((reports.read(true) == sample{20'900, 18'901, 0xffffff73u}));
	assert(reports.read(true) == sample{});
	reports.observe(0, UINT64_MAX, UINT64_MAX, 512, 512, mount::usb, 1, true);
	assert((reports.read(true) == sample{UINT32_MAX, UINT32_MAX, (512u << 8) | 44u}));

	std::array<std::thread, 4> workers;
	for (word i = 0; i < workers.size(); ++i)
		workers[i] = std::thread([&, i]
		{
			for (word j = 1; j <= 200; ++j)
			{
				const word n = 200 * i + j;
				reports.observe(0, n, 20'000 + n, n, n, mount::hdd0, 0, false);
				const auto peak = reports.read(false);
				assert(peak[0] == peak[1] + 20'000 && (peak[2] >> 8) == peak[1]);
			}
		});
	for (auto& worker : workers) worker.join();
	assert((reports.read(true) == sample{20'800, 800, (800u << 8) | 2u}));
}

static void check_read_detail()
{
	using namespace uwp_read_peak;
	// Complete a write and flush while the read is queued on one
	// particular mount. Activity on the other mount must be ignored.
	struct disk_lock
	{
		mount drive{};
		void lock_shared() { completed(drive, true); completed(drive, false); }
		void unlock_shared() {}
		void lock() {}
		void unlock() {}
	};
	disk_lock volume{mount::hdd1}, handle{};
	for (auto drive : {mount::hdd1, mount::hdd0, mount::other})
	{
		wide t = 0;
		read_lock lock(volume, handle, uwp_read_peak::access::cursor, [&]{ return t += 15'000; }, drive);
		assert(lock.delay.write == (drive == mount::hdd1) && lock.delay.flush == (drive == mount::hdd1));
	}

	observer reports;
	waits slow{0, 0, 40'000};
	slow.write = slow.concurrent = true;
	reports.observe(0, 40'000, 49'000, 256, 256, mount::hdd1, 0, false, &slow);
	slow.write = slow.concurrent = false;
	slow.flush = true;
	slow.acquired = 12'000;
	for (unsigned i = 0; i < 300; ++i)
		reports.observe(0, 12'000, 30'000, 32, 32, mount::hdd0, 0, false, &slow);
	std::array<word, 2> detail{};
	assert(reports.read(false, nullptr, &detail)[0] == 49'000);
	assert(detail[0] == 0x01ff0101 && detail[1] == 0x05010009);
	const auto peek = detail;
	assert(reports.read(true, nullptr, &detail)[0] == 49'000 && peek == detail);
	reports.read(false, nullptr, &detail);
	assert((detail == std::array<word, 2>{}));

	for (unsigned game = 0; game <= 7; ++game)
	for (auto drive : {mount::usb, mount::hdd1, mount::bdvd})
	for (bool regular : {true, false})
	for (bool read_only : {true, false})
	{
		waits w{};
		w.select_disc(game, drive, regular, read_only);
		const bool ok = regular && read_only && drive == mount::bdvd;
		assert(w.fight_disc == (ok && (game == 5 || game == 6)));
		assert(w.level_disc == (ok && game >= 1 && game <= 3));
		assert(w.can_batch() == (w.fight_disc || w.level_disc));
	}

	for (const unsigned type : {0u, 1u, 2u, 3u})
	for (const bool checked : {false, true})
	for (const unsigned size : {0u, 65535u, 65536u, 65537u, 131071u, 131072u, 262145u, 316532u, 1299166u})
	for (const auto available : {size, size / 3, 0u})
	{
		waits sample{};
		sample.readonly_hdd = type == 1;
		sample.select_disc(type == 2 ? 6 : type == 3 ? 3 : 0, mount::bdvd, true, true);
		wide t = 0;
		std::vector<unsigned char> output(size + 1, 255);
		const auto n = staged_read(size, &sample, checked,
			[&](wide offset, unsigned char* ptr, wide count)
			{
				const auto len = (std::min)(count, available - offset);
				for (wide j = 0; j < len; ++j)
					ptr[j] = static_cast<unsigned char>((offset + j) % 251);
				return len;
			},
			[&](wide offset, const void* data, wide count)
			{
				std::memcpy(output.data() + offset, data, count);
			}, [&]{ return t += 4000; });
		assert(n == available && output[available] == 255 && sample.staged);
		for (word i = 0; i < n; ++i) assert(output[i] == i % 251);
		const bool batch = type && checked && size >= 131072;
		assert(sample.batched == batch);
		const unsigned block = batch ? 262144u : 65536u;
		const unsigned calls = available == size ? (size + block - 1) / block : available / block + 1;
		assert(sample.calls == calls && sample.host_us == calls * 4000u);
		if (type == 3 && checked && size == available && (size == 131072 || size == 316532))
			assert(calls == (size == 131072 ? 1u : 2u) && !sample.fight_disc);
		if (batch && size == 1299166 && size == available)
		{
			assert(calls == 5);
			reports.observe(0, 0, t, size, n, mount::hdd0, 0, true, &sample);
			reports.read(true, nullptr, &detail);
			assert(detail[0] == 0 && detail[1] == (type == 1 ? 0x38050014u : 0x18050014u));
		}
	}
}

static void fight_reads()
{
	using namespace uwp_iso;
	constexpr unsigned unit = 128u << 10, total = unit * 32;
	constexpr std::uint64_t base = (1ull << 34) + 321;
	struct timer
	{
		std::chrono::microseconds& elapsed;
		auto now() const { return elapsed; }
	};
	std::chrono::microseconds elapsed{};
	std::vector<unsigned char> data(total), dst(unit + 1);
	for (unsigned i = 0; i < total; ++i) data[i] = static_cast<unsigned char>((i / 251 + i) % 251);
	const auto no_read = [](void*, unsigned){ assert(false); return false; };
	for (bool optimize : {false, true})
	{
		read_ahead image(base + total);
		unsigned host = 0, transferred = 0;
		stream_scope active(optimize);
		for (unsigned pos = 0; pos < total; pos += unit)
		{
			uwp_read_peak::waits sample{};
			sample.fight_disc = optimize;
			dst[unit] = 0xfe;
			auto bytes = uwp_read_peak::staged_read(unit, &sample, true,
				[&](std::uint64_t off, void* out, std::uint64_t n)
				{
					const auto read = [&](void* buffer, unsigned amount)
					{
						assert(amount <= 1024 * 1024 && pos + off + amount <= total);
						++host;
						transferred += amount;
						std::memcpy(buffer, data.data() + pos + off, amount);
						return true;
					};
					if (!image.serve(base + pos + off, out, static_cast<unsigned>(n), read, timer{elapsed}))
						read(out, static_cast<unsigned>(n));
					return n;
				}, [&](std::uint64_t off, const void* src, std::uint64_t n)
				{
					std::memcpy(dst.data() + off, src, n);
				}, []{return 1u;});
			assert(bytes == unit && !std::memcmp(dst.data(), data.data() + pos, unit) && dst[unit] == 0xfe);
			assert(sample.calls == (optimize ? 1u : 2u));
		}
		assert(host == (optimize ? 7u : 64u) && transferred == total);
		assert(stats.requests == (optimize ? 32u : 0u) && stats.hits == (optimize ? 25u : 0u));
		stats.snapshot(true);
	}
	assert(!stream_scope::enabled);
	read_ahead cache(base + total);
	stream_scope active(true);
	for (unsigned delay : {7999u, 8000u, 49999u, 50000u, 951894u})
	{
		read_ahead image(base + total);
		std::vector<unsigned> requests;
		auto serve = [&](unsigned i)
		{
			const unsigned offset = i * unit;
			const auto read = [&](void* target, unsigned bytes)
			{
				requests.push_back(bytes / unit);
				elapsed += std::chrono::microseconds(delay);
				std::memcpy(target, data.data() + offset, bytes);
				return true;
			};
			const bool served = image.serve(base + offset, dst.data(), unit, read, timer{elapsed});
			if (!served) read(dst.data(), unit);
			assert(!std::memcmp(dst.data(), data.data() + offset, unit));
		};
		for (unsigned i = 0; i < 10; ++i) serve(i);
		if (delay < 8000) assert((requests == std::vector<unsigned>{1,2,4,8}));
		else if (delay < 50000) assert((requests == std::vector<unsigned>{1,2,2,2,2,2}));
		else assert((requests == std::vector<unsigned>{1,2,1,1,2,1,1,2}));
		// A different stream must prove itself again.
		serve(20);
		assert(requests.back() == 1);
		serve(21);
		assert(requests.back() == (delay < 50000 ? 2u : 1u));
	}
	// Model fully consumed 128 KiB reads. Only an actual 1 MiB fill
	// at the intermediate latency can reuse the last fast 512 KiB size.
	for (unsigned delay : {7'999u, 8'000u, 15'999u, 16'000u, 50'000u})
	for (bool seek : {false, true})
	{
		read_ahead image(base + total);
		std::vector<unsigned> requests;
		const auto serve = [&](unsigned i)
		{
			const auto offset = i * unit;
			const auto read = [&](void* target, unsigned bytes)
			{
				assert(bytes <= 8 * unit && offset + bytes <= total);
				requests.push_back(bytes / unit);
				elapsed += std::chrono::microseconds(bytes == 8 * unit ? delay : 3'000u);
				std::memcpy(target, data.data() + offset, bytes);
				return true;
			};
			if (!image.serve(base + offset, dst.data(), unit, read, timer{elapsed})) read(dst.data(), unit);
			assert(!std::memcmp(dst.data(), data.data() + offset, unit));
		};
		for (unsigned i = 0; i < (seek ? 9u : 15u); ++i) serve(i);
		assert((requests == std::vector<unsigned>{1,2,4,8}));
		if (seek)
		{
			serve(18);
			serve(19);
			assert(requests[4] == 1 && requests[5] == (delay < 50'000 ? 2u : 1u));
		}
		else
		{
			for (unsigned i = 15; i < 27; ++i) serve(i);
			assert(requests[4] == (delay < 8'000 ? 8u : delay < 16'000 ? 4u : delay < 50'000 ? 2u : 1u));
			if (delay >= 8'000 && delay < 16'000) assert((requests == std::vector<unsigned>{1,2,4,8,4,8}));
		}
	}
	stats.snapshot(true);
	assert(!cache.serve(base, dst.data(), unit, no_read));
	assert(!cache.serve(base + unit * 2, dst.data(), unit, no_read));
	std::fill(dst.begin(), dst.end(), 0xab);
	bool attempted = false;
	assert(!cache.serve(base + unit * 3, dst.data(), unit, [&](void* ptr, unsigned amount)
	{
		attempted = true;
		std::memset(ptr, 42, amount / 2);
		std::thread other([&]
		{
			assert(!stream_scope::enabled);
			stream_scope stream(true);
			assert(!cache.serve(base + unit * 4, dst.data(), unit, no_read));
		});
		other.join();
		return false;
	}));
	assert(attempted && std::all_of(dst.begin(), dst.end(), [](auto c){return c == 0xab;}));
	assert(!cache.serve(base + unit * 4, dst.data(), unit, no_read));
	assert(!cache.serve(base + total - 2 * unit, dst.data(), unit, no_read));
	assert(!cache.serve(base + total - unit, dst.data(), unit, no_read));
	assert(!cache.serve(base + total - unit + 1, dst.data(), unit, no_read));
	{
		stream_scope off(false);
		assert(!stream_scope::enabled && !cache.serve(base, dst.data(), unit, no_read));
	}
	assert(stream_scope::enabled);
}

static void fight_prefetch()
{
	using namespace uwp_iso;
	constexpr unsigned unit = 128u << 10;
	constexpr std::uint64_t base = (1ull << 34) + 441;
	constexpr unsigned size = 32 * unit + 127;

	// The disk can hold the worker inside a read. It has no access to
	// the guest, a filename or the foreground callback's stack.
	struct disk
	{
		std::vector<unsigned char> data;
		std::atomic<unsigned> background{}, bytes{};
		std::atomic<bool> block{}, entered{}, finished{};
		bool partial{};

		explicit disk(unsigned seed) : data(size)
		{
			for (unsigned i = 0; i < size; ++i)
				data[i] = static_cast<unsigned char>((i / 251 + i + seed) % 251);
		}

		static bool read(void* context, std::uint64_t offset, void* dst, unsigned n)
		{
			auto& image = *static_cast<disk*>(context);
			assert(!stream_scope::enabled && offset >= base && offset - base <= size - n);
			assert(n && n % unit == 0 && n <= unit * 4);
			++image.background;
			image.bytes += n;
			image.entered = true;
			while (image.block) std::this_thread::yield();
			std::memcpy(dst, image.data.data() + (offset - base), n - unsigned(image.partial));
			image.finished = true;
			return !image.partial;
		}
	};

	// Do not let a preempted test runner simulate 50 ms foreground
	// backoff while the synchronization checks are arming the worker.
	struct instant
	{
		unsigned cost;
		unsigned elapsed{};
		auto now() { return std::chrono::microseconds(elapsed += cost); }
	};
	std::vector<unsigned char> dst(unit + 2);
	const auto demand = [&](read_ahead& image, disk& source, unsigned index, bool must_miss = false, unsigned latency = 200)
	{
		const unsigned pos = index * unit;
		std::fill(dst.begin(), dst.end(), 0xf6);
		const bool served = image.serve(base + pos, dst.data() + 1, unit, [&](void* target, unsigned n)
		{
			assert(pos + n <= size && n <= 8 * unit);
			source.bytes += n;
			std::memcpy(target, source.data.data() + pos, n);
			return true;
		}, instant{latency});
		if (must_miss) assert(!served);
		if (!served)
		{
			assert(std::all_of(dst.begin(), dst.end(), [](auto v){ return v == 0xf6; }));
			source.bytes += unit;
			std::memcpy(dst.data() + 1, source.data.data() + pos, unit);
		}
		assert(dst.front() == 0xf6 && dst.back() == 0xf6);
		assert(!std::memcmp(dst.data() + 1, source.data.data() + pos, unit));
	};

	stats.detail36(true);
	stats.snapshot(true);
	stream_scope scope(true);
	{
		// Preserve the original hot-cache behavior below the crossover.
		disk source(8);
		read_ahead image(base + size, &source, disk::read);
		for (unsigned i = 0; i < 32; ++i) demand(image, source, i, false, 199);
		assert(!source.background && !stats.queued);
	}
	{
		// Two independent images at identical offsets, no work outside
		// the opt-in scope. Never fetch the trailing fractional block.
		disk a(1), b(99);
		read_ahead first(base + size, &a, disk::read);
		read_ahead second(base + size, &b, disk::read);
		{
			stream_scope off(false);
			for (unsigned i = 0; i < 6; ++i) demand(first, a, i, true);
			assert(!a.background);
			a.bytes = 0;
		}
		for (unsigned i = 0; i < 32; ++i)
		{
			demand(first, a, i);
			demand(second, b, i);
		}
		assert(a.bytes == 32 * unit && b.bytes == 32 * unit);
		assert(a.background && b.background);
	}
	const auto completed = stats.detail36(false);
	assert((completed[0] & 65535) == completed[0] >> 16 && (completed[0] >> 16));
	assert(completed[1] <= completed[0] >> 16);
	assert(stats.detail36(true) == completed && (stats.detail36(false) == std::array<std::uint32_t, 4>{}));
	{
		disk source(3);
		source.partial = true;
		read_ahead image(base + size, &source, disk::read);
		for (unsigned i = 0; i < 3; ++i) demand(image, source, i);
		// A short fill must leave the destination completely untouched
		// and suppress further speculative reads during recovery.
		for (unsigned i = 3; i < 6; ++i) demand(image, source, i, true);
		assert(source.background == 1 && source.finished);
	}
	const auto failed = stats.detail36(true);
	assert(failed[0] == 1 && failed[1] == 0x01000000);
	{
		disk source(4);
		source.block = true;
		{
			read_ahead image(base + size, &source, disk::read);
			for (unsigned i = 0; i < 3; ++i) demand(image, source, i);
			while (!source.entered) std::this_thread::yield();
			// Seek while the other bank is being written. The foreground
			// must not wait, adopt the wrong offset or overwrite the bank.
			demand(image, source, 20, true);
			demand(image, source, 21, true);
			source.block = false;
		}
		assert(source.finished && source.background == 1);
	}
	const auto discarded = stats.detail36(true);
	assert(discarded[0] == 1 && discarded[1] == 0x00010000);
	{
		stream_stats local;
		local.queued = 65536;
		local.adopted = 6;
		local.ready = 4;
		local.discarded = 256;
		local.failed = 300;
		local.wait_us = 12345;
		local.peak_wait = 11111;
		local.peak_background = 70000000;
		local.peak_foreground = 5999;
		assert((local.detail36(true) == std::array<std::uint32_t, 4>{0x0006ffff, 0xffff0004, 0x000b000c, 0x0005ffff}));
		assert((local.detail36(false) == std::array<std::uint32_t, 4>{}));
	}
	stats.snapshot(true);
}

int main()
{
	fight_reads();
	fight_prefetch();
	check_read_detail();
	check_peaks();
	check_read_locks();
	check_profile_flush();
	check_cache_flush();
	check_mutation_peak();
	using uwp_iso::read_ahead;
	constexpr std::uint64_t start = (1ull << 35) + 211;
	constexpr unsigned size = 1 << 20;
	std::vector<unsigned char> source(size);
	for (unsigned i = 0; i < size; ++i)
		source[i] = static_cast<unsigned char>((i * 31) ^ (i >> 12));

	read_ahead cache(start + size);
	const auto read = [&](unsigned offset, unsigned count)
	{
		std::array<unsigned char, 16 * 1024 + 2> result{};
		result.fill(0xa5);
		const bool hit = cache.serve(start + offset, result.data() + 1, count, [&](void* data, unsigned amount)
		{
			assert(amount <= 65536 && amount > count && amount <= size - offset);
			std::memcpy(data, source.data() + offset, amount);
			return true;
		});
		if (!hit) std::memcpy(result.data() + 1, source.data() + offset, count);
		assert(!std::memcmp(result.data() + 1, source.data() + offset, count));
		assert(result.front() == 0xa5 && result[count + 1] == 0xa5);
	};

	// 4 KiB requests need one exact read, one 32 KiB window and 16
	// further windows (the last bounded by EOF), down from 33 calls.
	unsigned calls = 0;
	std::array<unsigned char, 4096> block{};
	for (unsigned pos = 0; pos < size; pos += block.size())
	{
		if (!cache.serve(start + pos, block.data(), block.size(), [&](void* data, unsigned amount)
		{
			assert(amount <= size - pos);
			++calls;
			std::memcpy(data, source.data() + pos, amount);
			return true;
		}))
		{
			++calls;
			std::memcpy(block.data(), source.data() + pos, block.size());
		}
		assert(!std::memcmp(block.data(), source.data() + pos, block.size()));
	}
	assert(calls == 18);

	// Step up only on complete fixed-stride sector runs. Starting a new
	// stream, jumping into an old window or shrinking to directory-sized
	// requests should all retain the original small first window.
	read_ahead sectors(start + size);
	const auto probe = [&](unsigned offset, unsigned count, unsigned expected)
	{
		unsigned fetched = 0;
		const bool hit = sectors.serve(start + offset, block.data(), count, [&](void* out, unsigned amount)
		{
			fetched = amount;
			assert(amount <= size - offset);
			std::memcpy(out, source.data() + offset, amount);
			return true;
		});
		assert(fetched == expected);
		if (hit) assert(!std::memcmp(block.data(), source.data() + offset, count));
		return hit;
	};
	assert(!probe(0, 2048, 0));
	for (unsigned i = 1; i <= 25; ++i)
		assert(probe(i * 2048, 2048, i == 1 ? 16384 : i == 9 ? 32768 : i == 25 ? 65536 : 0));
	assert(!probe(100 * 2048, 2048, 0));
	assert(probe(101 * 2048, 2048, 16384));
	assert(probe(108 * 2048, 2048, 0));
	assert(probe(109 * 2048, 2048, 16384));
	assert(probe(117 * 2048 - 32, 32, 0));
	assert(probe(117 * 2048, 32, 4096));

	// No reuse across a file switch, implausible offset, EOF or large transfer.
	read_ahead replacement(start + size);
	const auto none = [](void*, unsigned) { assert(false); return false; };
	assert(!replacement.serve(start + size - 4096, block.data(), 4096, none));
	assert(!cache.serve(UINT64_MAX, block.data(), 1, none));
	assert(!cache.serve(start + size - 4095, block.data(), 4096, none));
	assert(!cache.serve(start, block.data(), 65536, none));
	assert(!cache.serve(start, block.data(), 0, none));

	// A short or failed speculative read must invalidate its partial result.
	block.fill(0xbc);
	assert(!cache.serve(start, block.data(), 1, none));
	assert(!cache.serve(start + 1, block.data(), 32, [](void* data, unsigned)
	{
		std::memset(data, 1, 31);
		return false;
	}));
	assert(!cache.serve(start + size - block.size(), block.data(), block.size(), none));
	assert(!cache.serve(start + 1, block.data(), 1, none));
	for (auto value : block) assert(value == 0xbc);

	// Mixed short metadata records, seeks, overlapping streams and contention.
	for (unsigned i = 0; i < size - 64; i += 64)
	{
		read(i, 1);
		read(i + 1, 32);
		read(i + 33, 23);
	}
	std::array<std::thread, 4> readers;
	for (unsigned i = 0; i < readers.size(); ++i)
		readers[i] = std::thread([&, i]
		{
			for (unsigned j = 0; j < 1024; ++j)
				read((j * 4096 + i * 97) % (size - 16384), (j % 4 + 1) * 4096);
		});
	for (auto& thread : readers) thread.join();
}
