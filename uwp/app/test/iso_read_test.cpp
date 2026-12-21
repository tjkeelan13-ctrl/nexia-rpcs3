#include "uwp_iso_read.h"
#include "uwp_read_peak.h"
#include <array>
#include <cassert>
#include <thread>
#include <vector>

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

int main()
{
	check_peaks();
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
