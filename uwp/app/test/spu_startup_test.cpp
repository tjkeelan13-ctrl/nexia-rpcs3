#include "uwp_spu_startup_report.h"
#include "uwp_spu_cache.h"

#include <cassert>
#include <thread>

using namespace uwp_spu;

namespace
{
	void archive_loading()
	{
		constexpr auto mib = 1ull << 20;
		static_assert(!overlap_pack_read(0, 5120 * mib, 1280, 128));
		static_assert(!overlap_pack_read(5120 * mib, 5120 * mib, 1280, 128));
		static_assert(!overlap_pack_read(3700 * mib, 5120 * mib, 1280, 128));
		static_assert(!overlap_pack_read(3700 * mib, 5120 * mib, 1, 1));
		static_assert(!overlap_pack_read(3000 * mib, 5120 * mib, 2048, 128));
		static_assert(overlap_pack_read(2100 * mib, 5120 * mib, 1280, 128));

		startup_report report;
		unsigned reads = 0;
		const auto caller = std::this_thread::get_id();
		pack_reader disabled(false, true, [&] { ++reads; });
		disabled.finish(report);
		assert(!reads && !report.pack_ms && !report.pack_wait_ms);
		pack_reader serial(true, false, [&]
		{
			assert(std::this_thread::get_id() == caller);
			++reads;
		});
		assert(!reads);
		serial.finish(report);
		serial.finish(report);
		assert(reads == 1);
		std::atomic<bool> started{}, release{};
		pack_reader parallel(true, true, [&]
		{
			assert(std::this_thread::get_id() != caller);
			started = true;
			while (!release) std::this_thread::yield();
			++reads;
		});
		while (!started) std::this_thread::yield();
		assert(reads == 1);
		release = true;
		parallel.finish(report);
		assert(reads == 2);
		// An early return cannot leave a reader referencing destroyed state.
		{
			pack_reader early_exit(true, true, [&] { ++reads; });
		}
		assert(reads == 3);
	}

	void replay_storage()
	{
		startup_batch replay(mode::gameplay), plain(mode::standard);
		auto worker = [&]
		{
			startup_batch::binding scope(replay);
			std::vector<std::uint32_t> data(10000, 42);
			auto* original = data.data();
			startup_batch::recycle_words(data);
			assert(data.empty());
			{
				startup_batch::binding nested(plain);
				startup_batch::borrow_words(data);
				assert(!data.capacity());
			}
			for (unsigned i = 0; i < 1000; ++i)
			{
				std::vector<std::uint32_t> next;
				startup_batch::borrow_words(next);
				assert(next.empty());
				next.resize(i + 1);
				assert(next.data() == original && !next.front() && !next.back());
				next.back() = 42;
				startup_batch::recycle_words(next);
			}
		};
		std::thread other(worker);
		worker();
		other.join();
		std::vector<std::uint32_t> outside;
		startup_batch::borrow_words(outside);
		assert(!outside.capacity());
	}

	void session_measurements()
	{
		reset_startup_report();
		const auto id = startup_generation();
		startup_report report{};
		assert(!read_startup_report().mode);
		report.mode = 1;
		report.built = 100;
		report.hits = 42;
		report.elapsed_ms = 500;
		publish_startup_report(id, report);
		const auto copy = read_startup_report();
		assert(copy.mode == 1 && copy.built == 100 && copy.hits == 42 && copy.elapsed_ms == 500);
		live_pending = 2;
		{
			optimizer_job first;
			assert(live_active == 1 && live_pending == 1);
			{
				optimizer_job second;
				assert(live_active == 2 && !live_pending);
			}
			assert(live_active == 1);
			live_deferred = 20;
			live_stall_deferred = 4;
			reset_startup_report();
			publish_startup_report(id, report);
			assert(!read_startup_report().mode);
		}
		assert(!live_active && !live_pending && !live_deferred && !live_stall_deferred);
		assert(copy.hits == 42);
		std::array<std::thread, 6> workers;
		live_pending = workers.size();
		for (auto& worker : workers)
			worker = std::thread([] { optimizer_job job; });
		for (auto& worker : workers) worker.join();
		assert(!live_pending && !live_active);
	}
}

int main()
{
	archive_loading();
	replay_storage();
	session_measurements();
}
