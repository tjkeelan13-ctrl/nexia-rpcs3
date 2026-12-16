#include "uwp_iso_read.h"
#include <array>
#include <cassert>
#include <thread>
#include <vector>

int main()
{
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

	// Sequential 4 KiB requests should need a single initial direct read
	// followed by at most 32 speculative requests for the entire MiB.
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
	assert(calls == 33);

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
