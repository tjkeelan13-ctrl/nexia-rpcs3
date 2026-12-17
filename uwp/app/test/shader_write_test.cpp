#include "uwp_shader_cache.h"

#include <cassert>
#include <thread>

namespace
{
	struct record
	{
		std::uint64_t fragment_program_hash;
		std::uint64_t vertex_program_hash;
		std::uint64_t pipeline;
	};

	using queue = uwp_shader::write_queue<record>;
	using block = std::array<unsigned char, 16>;

	void ownership_and_shutdown()
	{
		queue q;
		record data{11, 22, 33};
		block fp{1}, vp{2};
		assert(q.submit(data, fp.data(), fp.size(), vp.data(), vp.size()));
		std::atomic<bool> started{}, release{};
		unsigned step = 0;
		std::thread disk([&]
		{
			q.run([&](bool fragment, auto hash, const auto* ptr, auto size)
			{
				started = true;
				while (!release) std::this_thread::yield();
				assert(size == 16 && fragment == (step % 3 == 0));
				assert(*ptr == (fragment ? 1 : 2));
				assert(hash == (fragment ? 11u : 22u));
				++step;
				return true;
			}, [&](const record& item)
			{
				assert(step % 3 == 2 && item.pipeline == 33 + step / 3);
				++step;
				return true;
			});
		});
		while (!started) std::this_thread::yield();
		// I/O is blocked. Submission must still work, including matching the
		// current job, and the owner can destroy the original buffers.
		assert(q.submit(data, fp.data(), fp.size(), vp.data(), vp.size()));
		++data.pipeline;
		assert(q.submit(data, fp.data(), fp.size(), vp.data(), vp.size()));
		data = {};
		fp = vp = {};
		q.close();
		assert(!q.submit(data, fp.data(), fp.size(), vp.data(), vp.size()));
		release = true;
		disk.join();
		const auto result = q.report();
		assert(step == 6 && result.saved == 2 && result.merged == 1 && result.skipped == 1 && result.peak == 2);
	}

	void short_writes()
	{
		queue q;
		block raw{};
		std::vector<unsigned> trace;
		std::thread disk([&]
		{
			q.run([&](bool fragment, auto, auto, auto)
			{
				trace.push_back(fragment ? 1 : 2);
				return trace.size() != 1 && trace.size() != 3;
			}, [&](const record&)
			{
				trace.push_back(3);
				return trace.size() != 6;
			});
		});
		for (unsigned i = 0; i < 4; ++i)
		{
			assert(q.submit({1, 2, 3}, raw.data(), raw.size(), raw.data(), raw.size()));
			while (q.report().failed < i + 1 && i < 3) std::this_thread::yield();
		}
		q.close();
		disk.join();
		assert((trace == std::vector<unsigned>{1, 1, 2, 1, 2, 3, 1, 2, 3}));
		assert(q.report().saved == 1 && q.report().failed == 3);

		uwp_shader::recent_files files;
		assert(files.check_owned(1, 16, [] { return true; }));
		assert(files.check_owned(1, 16, [] { return false; }));
		files.invalidate_owned();
		assert(!files.check_owned(1, 16, [] { return false; }));
		assert(files.check_owned(1, 16, [] { return true; }));
	}

	void pressure()
	{
		queue q;
		std::vector<unsigned char> big(queue::max_bytes / 2);
		block raw{};
		assert(!q.submit({}, nullptr, 16, raw.data(), 16));
		assert(!q.submit({}, raw.data(), 15, raw.data(), 16));
		assert(!q.submit({}, raw.data(), 16, raw.data(), ~std::size_t{15}));
		assert(!q.submit({}, big.data(), big.size(), big.data(), big.size()));
		assert(q.submit({}, big.data(), big.size(), raw.data(), 16));
		assert(!q.submit({}, raw.data(), 16, big.data(), big.size()));

		std::array<std::thread, 6> producers;
		std::atomic<unsigned> accepted{};
		for (std::size_t i = 0; i < producers.size(); ++i)
		{
			producers[i] = std::thread([&, i]
			{
				for (unsigned j = 1; j <= 100; ++j)
					if (q.submit({i, j, j}, raw.data(), 16, raw.data(), 16)) ++accepted;
			});
		}
		for (auto& producer : producers) producer.join();
		q.close();
		q.run([](auto...) { return true; }, [](const auto&) { return true; });
		assert(accepted + 1 == queue::max_jobs && q.report().peak == queue::max_jobs);
		assert(q.report().saved == queue::max_jobs && q.report().skipped == 606 - queue::max_jobs);
	}
}

int main()
{
	ownership_and_shutdown();
	short_writes();
	pressure();
}
