// c++ -std=c++20 -I.. lbp_eboot_test.cpp && ./a.out
#include "uwp_lbp_eboot.h"

#include <cassert>
#include <string>

using namespace uwp_lbp::patchwork::eboot;

namespace
{
	// Stand-in for the RPCS3 SHA-1 adapter so this test needs no emulator
	// dependencies. Hash every byte to catch missed or repeated overlaps.
	struct test_digest
	{
		std::array<unsigned char, 20> value{};
		std::size_t count = 0;
		void update(const unsigned char* bytes, std::size_t n)
		{
			for (std::size_t i = 0; i < n; ++i)
				value[count++ % value.size()] ^= bytes[i];
		}
		auto finish() const { return value; }
	};

	constexpr std::size_t header = 424; // one program header

	void put(std::string& file, std::size_t pos, std::uint64_t value, unsigned bytes)
	{
		while (bytes)
		{
			file.at(pos + --bytes) = static_cast<char>(value);
			value >>= 8;
		}
	}

	std::string sample(std::size_t path_offset = chunk - 5, std::size_t length = 2 * chunk + 7)
	{
		std::string file(header + length, '\0');
		put(file, 0, 0x5343450000000002ull, 8);
		put(file, 8, 0x80000001, 4);
		put(file, 16, header, 8);
		put(file, 24, length, 8);
		put(file, 0x90, 0x7f454c4602020100ull, 8);
		put(file, 0x90 + 18, 21, 2);
		put(file, 0x90 + 52, 64, 2);
		put(file, 0x90 + 54, 56, 2);
		put(file, 0x90 + 56, 1, 2);
		put(file, header - 64, 0x200000040ull, 8);
		std::memcpy(file.data() + header, file.data() + 0x90, 64);
		if (path_offset)
		{
			assert(path_offset + sizeof(plugin) <= length);
			std::memcpy(file.data() + header + path_offset, plugin, sizeof(plugin));
		}
		test_digest digest;
		digest.update(reinterpret_cast<const unsigned char*>(file.data() + header), length);
		const auto expected = digest.finish();
		std::memcpy(file.data() + header - 28, expected.data(), expected.size());
		return file;
	}

	result read_file(std::string_view file, std::uint64_t size = 0)
	{
		test_digest digest;
		return scan(size ? size : file.size(), [&](unsigned char* data, std::size_t requested)
		{
			assert(requested <= chunk);
			const auto count = std::min(requested, file.size());
			if (count) std::memcpy(data, file.data(), count);
			file.remove_prefix(count);
			return count;
		}, digest);
	}
}

int main()
{
	static_assert(valid_serial("BCUS98245") && valid_serial("BCUS98372"));
	static_assert(!valid_serial("../999999") && !valid_serial("BCUS9837/") && !valid_serial("bcus98372"));
	const auto original = sample();
	assert(read_file(original) == result::detected);
	assert(read_file(sample(80, chunk)) == result::detected);
	assert(read_file(sample(chunk, chunk + sizeof(plugin))) == result::detected);
	for (std::size_t split = 1; split < sizeof(plugin); ++split)
		assert(read_file(sample(chunk - split)) == result::detected);
	assert(read_file(sample(0)) == result::no_patch);
	auto copy = sample(0);
	std::memcpy(copy.data() + 64, plugin, sizeof(plugin)); // Metadata is not the payload.
	assert(read_file(copy) == result::no_patch);
	copy = sample(128);
	copy[header + 128 + sizeof(plugin) - 1] = '.';
	test_digest digest;
	digest.update(reinterpret_cast<const unsigned char*>(copy.data() + header), copy.size() - header);
	const auto expected = digest.finish();
	std::memcpy(copy.data() + header - 28, expected.data(), expected.size());
	assert(read_file(copy) == result::no_patch);

	copy = original;
	put(copy, 8, 0x0010, 2); // Retail SELF, ignore any accidental path match.
	assert(read_file(copy) == result::no_patch);
	for (const auto pos : std::array<std::size_t, 10>{0, 10, 16, 24, 0x90, 0x90 + 56, header - 64,
		header - 28, header, original.size() - 1})
	{
		copy = original;
		copy[pos] ^= 1;
		assert(read_file(copy) == result::unknown);
	}
	assert(read_file(original, limit + 1) == result::unknown);
	assert(read_file(original, 1) == result::unknown);
	assert(read_file(original + "x", original.size()) == result::unreadable);
	for (const auto len : std::array<std::size_t, 4>{1, header - 1, header + 1, original.size() - 1})
		assert(read_file(std::string_view(original).substr(0, len), original.size()) == result::unreadable);

	assert(std::string_view(message(result::no_patch, true, true)).find(".ORIG") != std::string_view::npos);
	assert(std::string_view(message(result::missing, false, false)).find("EBOOT") != std::string_view::npos);
	assert(std::string_view(message(result::detected, true, false)).find("incomplete") != std::string_view::npos);
	for (const auto state : {result::missing, result::unreadable, result::unknown, result::no_patch, result::detected})
		for (const bool backup : {true, false})
			for (const bool configured : {true, false})
				assert(std::strlen(message(state, backup, configured)) <= 105);
}
