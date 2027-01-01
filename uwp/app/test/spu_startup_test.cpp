#include "uwp_spu_startup_report.h"
#include "uwp_spu_cache.h"
#include "uwp_spu_defaults.h"

#include <cassert>
#include <thread>

using namespace uwp_spu;

namespace
{
	static_assert(mk9_edition("BLUS30522") == 1 && mk9_edition("BLES01132") == 1);
	static_assert(mk9_edition("NPUB30668") == 1 && mk9_edition("NPEB00847") == 1);
	static_assert(mk9_edition("BLUS30902") == 2 && mk9_edition("BLES01508") == 2);
	static_assert(!mk9_edition("BLUS30902X") && !mk9_edition("blus30902") && !mk9_edition(""));
	static_assert(!mk9_edition("NPUB30902") && !mk9_edition("BCUS98119") && !mk9_edition("BCUS98362"));
	static_assert(safe_blocks("BLUS30522") && safe_blocks("BLES01508"));
	static_assert(safe_blocks("BCUS98362") && safe_blocks("NPUA81116") && safe_blocks("BCES02068"));
	static_assert(safe_blocks("NPEA00515") && safe_blocks("BCJS30095") && safe_blocks("NPJA00123"));
	static_assert(!safe_blocks("BCUS98148") && !safe_blocks("BCUS98245") && !safe_blocks("BCUS98119"));
	static_assert(!safe_blocks("BCUS98372") && !safe_blocks("BCUS98372_USER1") && !safe_blocks("bcus98372"));
	static_assert(!safe_blocks("BCUS98362X") && !safe_blocks("bcus98362") && !safe_blocks(""));

	static_assert(is_infamous("BCUS98119") && is_infamous("NPUA80480"));
	static_assert(is_infamous("BCES00609") && is_infamous("NPEA00252"));
	static_assert(is_infamous("BCAS20074") && is_infamous("BCJS30037") && is_infamous("BCKS10082"));
	static_assert(!is_infamous("BCUS98119X") && !is_infamous("") && !is_infamous("bcus98119"));
	static_assert(!is_infamous("BCUS98125") && !is_infamous("NPUA80657") && !is_infamous("NPUA70046"));
	static_assert(!is_infamous("BCUS98148") && !is_infamous("BCUS98372"));

	void replay_cleanup()
	{
		struct inst
		{
			enum code { Ret, Store, PHI, Add, Branch, Tail, Call, Pure, Intrinsic } op;
			bool used = false;
			code getOpcode() const { return op; }
			bool use_empty() const { return !used; }
		};
		using block = std::vector<inst>;
		const auto eligible = [](const std::vector<block>& function)
		{
			return complete_straight_line(function, [](const inst& i) { return i.op == inst::Tail; });
		};
		const block ret{{inst::Ret}};
		assert(!eligible({}) && !eligible({{}}) && !eligible({ret, ret}));
		assert(eligible({ret}));
		assert(eligible({{{inst::Add, true}, {inst::Store}, {inst::Tail}, {inst::Ret}}}));
		assert(eligible({{{inst::Add, true}, {inst::Ret}}}));
		assert(!eligible({{{inst::Branch}}}));
		assert(!eligible({{{inst::PHI, true}, {inst::Ret}}}));
		for (auto op : {inst::Add, inst::Pure, inst::Intrinsic, inst::Call})
			assert(!eligible({{{inst::Add, true}, {op}, {inst::Ret}}}));
	}

	void live_dispatch_buffers()
	{
		using words = std::vector<std::uint32_t>;
		static thread_local words scratch;
		words block;
		block.reserve(10'000);
		const words original{1, 0, 0x12345678u, 0xffccaa11u};
		block.assign(original.begin(), original.end());
		const auto prior = block.data();
		startup_batch::compact_live(block, scratch);
		assert(block == original && block.capacity() < 1024);
		words saved = std::move(block);
		words next;
		startup_batch::borrow_words(next, &scratch);
		assert(next.empty() && next.capacity() >= 10'000);
		next.assign(9391, 0xfefefefeu);
		assert(next.data() == prior && saved == original);
		startup_batch::compact_live(next, scratch);
		assert(next.size() == 9391 && next.data() == prior);
		startup_batch::borrow_words(block, &scratch);
		assert(!block.capacity());
	}

	void live_dispatch_order()
	{
		constexpr unsigned count = 2287;
		hot_queue<unsigned, std::atomic<unsigned>> pending;
		std::array<unsigned, count> items{};
		std::array<std::atomic<unsigned>, count> samples{};
		for (unsigned i = 0; i < count; ++i)
		{
			items[i] = i;
			pending.push(&items[i], samples[i]);
		}
		// Hundreds of high totals left over from an intro. New activity
		// should be recognized even when older totals are much higher.
		for (unsigned i = 0; i < 500; ++i) samples[i] = 1'000 - i;
		std::array<bool, count> done{};
		const auto take = [&]()
		{
			const auto item = pending.take(true);
			assert(item && *item < count && !done[*item]);
			done[*item] = true;
			return *item;
		};
		assert(take() == 0 && take() == 1);
		samples[1800] = 12;
		assert(take() == 1800);
		samples[1801] = 4;
		assert(take() == 2); // cumulative pick
		assert(take() == 1801); // second dispatch retains new demand
		while (!pending.empty()) take();
		assert(!pending.take(true));
		for (bool seen : done) assert(seen);
		hot_queue<unsigned, std::atomic<unsigned>> classic;
		classic.push(&items[3], samples[3]);
		classic.push(&items[1801], samples[1801]);
		++samples[1801];
		assert(classic.take() == &items[3]);
	}

	void archive_coverage()
	{
		struct program { std::vector<std::uint32_t> data; };
		std::vector<program> programs;
		assert(replay_threshold(programs) == object_pack::min_words);
		programs.resize(3708);
		assert(replay_threshold(programs) == 1);
		programs.resize(4870);
		assert(replay_threshold(programs) == 1);
		programs.resize(object_pack::max_records);
		assert(replay_threshold(programs) == 1);
		object_pack pack;
		{
			startup_batch batch(mode::gameplay, &pack, replay_threshold(programs));
			startup_batch::binding bind(batch);
			assert(!startup_batch::archive(0));
			assert(startup_batch::archive(1) == &pack);
			assert(startup_batch::archive(31) == &pack);
			assert(startup_batch::archive(32) == &pack);
		}
		programs.resize(object_pack::max_records + 1);
		programs.back().data.resize(1);
		assert(replay_threshold(programs) == 2);
		programs.back().data.resize(31);
		assert(replay_threshold(programs) == 32);
		programs.back().data.resize(56);
		assert(replay_threshold(programs) == 57);
		startup_batch batch(mode::gameplay, &pack, replay_threshold(programs));
		startup_batch::binding bind(batch);
		assert(startup_batch::archive(127) == &pack);
		assert(startup_batch::archive(57) == &pack);
		assert(!startup_batch::archive(56));
		programs.back().data.resize(500);
		assert(replay_threshold(programs) == object_pack::min_words);
	}

	void archive_loading()
	{
		constexpr auto mib = 1ull << 20;
		static_assert(!overlap_pack_read(0, 5120 * mib, 1280, 128));
		static_assert(!overlap_pack_read(5120 * mib, 5120 * mib, 1280, 128));
		static_assert(!overlap_pack_read(3700 * mib, 5120 * mib, 1280, 128));
		static_assert(!overlap_pack_read(3700 * mib, 5120 * mib, 1, 1));
		static_assert(!overlap_pack_read(3000 * mib, 5120 * mib, 2048, 128));
		static_assert(overlap_pack_read(2100 * mib, 5120 * mib, 1280, 128));
		static_assert(overlap_pack_read(3656 * mib, 5120 * mib, 1280, 128));
		static_assert(!overlap_pack_read(3656 * mib + 1, 5120 * mib, 1280, 128));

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
		object_pack timing;
		std::array<std::thread, 6> emitters;
		for (auto& worker : emitters)
			worker = std::thread([&] {
				timing.note_backend(true, 31, 500);
				timing.note_backend(true, 32, 1500);
				timing.note_replay({1000, 2000, 4000, 6000}, 9, 4, 130);
			});
		for (auto& worker : emitters) worker.join();
		assert(timing.replay_functions == 54 && timing.straight_functions == 24 && timing.verify_us == 780);
		report.record_replay(timing.replay_us);
		report.record_backend(timing.timer_misses, timing.short_misses, 129, 2, timing.backend_us);
		publish_startup_report(id, report);
		const auto copy = read_startup_report();
		assert(copy.mode == 1 && copy.built == 100 && copy.hits == 42 && copy.elapsed_ms == 500);
		assert(copy.miss_profile == (12u | (6u << 16)));
		assert(copy.overflow == (129u | (2u << 16)) && copy.backend_ms == 12);
		assert(copy.ir_cost == (1u | (3u << 16)) && copy.object_cost == (6u | (9u << 16)));
		report.record_replay({3999, ~std::uint64_t{}, 4000, 0});
		assert(report.ir_cost == 0xffff0000u && report.object_cost == 1u);
		report.record_backend(65536, 0, 1, 99999, ~std::uint64_t{});
		assert(report.miss_profile == 65535 && report.overflow == 0xffff0001u && report.backend_ms == 0xffffffffu);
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
			assert(!read_startup_report().ir_cost && !read_startup_report().object_cost);
			assert(!read_startup_report().miss_profile && !read_startup_report().overflow && !read_startup_report().backend_ms);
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
	enum class status { created, aborting, errored, finished };
	for (const auto terminal : {status::finished, status::errored})
	{
		unsigned waits = 0;
		assert(wait_terminal([&] { return waits < 4 ? status::created : waits < 7 ? status::aborting : terminal; },
			[&] { ++waits; }) == (terminal == status::finished));
		assert(waits == 7);
	}
	checkpoint(boot_step::workers, 3, 8);
	assert(std::string_view(final_step(boot_position)) == "Finishing SPU workers");
	reset_startup_report();
	assert(!boot_position && !final_step(boot_position));
	replay_cleanup();
	std::thread also(live_dispatch_buffers);
	live_dispatch_buffers();
	also.join();
	live_dispatch_order();
	archive_coverage();
	archive_loading();
	replay_storage();
	session_measurements();
}
