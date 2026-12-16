#include "uwp_spirv_cache.h"
#include <cassert>
#include <thread>

namespace
{
	using cache = uwp_shader::spirv_cache;
	using code = cache::code;
	using digest = cache::digest;
	using word = cache::word;
	// Deterministic test digest. The renderer supplies SHA-256.
	bool hash(std::string_view bytes, digest& out)
	{
		std::uint64_t h = 14695981039346656037ull;
		for (unsigned char c : bytes) h = (h ^ c) * 1099511628211ull;
		std::memcpy(out.data(), &h, sizeof(h));
		return true;
	}

	// Minimal framing used by the cache, never passed to a real Vulkan device.
	code module(word model)
	{
		return {0x07230203, 0x00010500, 0, 2, 0, 0x0005000f, model, 1, 0x6e69616d, 0};
	}

	std::string seal(std::string bytes)
	{
		digest d{};
		assert(hash(bytes, d));
		bytes.append(reinterpret_cast<const char*>(d.data()), d.size());
		return bytes;
	}

	void round_trip()
	{
		cache cold("private", {}, hash);
		code words;
		unsigned compiled = 0, called = 0;
		const auto translate = [&] { ++compiled; words = module(0); return true; };
		const auto create = [&] { ++called; return words == module(0); };
		assert(cold.resolve(0, "same", words, translate, create));
		assert(compiled == 1 && called == 1);
		const auto saved = cold.snapshot();
		assert(!saved.empty());
		cache warm("private", {}, hash);
		assert(warm.restore(saved));
		words.clear();
		assert(warm.resolve(0, "same", words, translate, create));
		assert(compiled == 1 && called == 2 && warm.snapshot().empty());
		assert(warm.resolve(0, "different", words, translate, create));
		assert(compiled == 2);
		assert(warm.resolve(4, "same", words, [&] { ++compiled; words = module(4); return true; },
			[&] { return words == module(4); }));
		assert(compiled == 3);

		// A cached shader rejected by the driver retries with normal GLSL.
		assert(warm.resolve(0, "same", words, translate, [&] { return ++called == 5; }));
		assert(compiled == 4 && called == 5);
		assert(!warm.resolve(0, "failure", words, [] { return false; }, create));
		assert(!warm.resolve(0, "failure", words, translate, [] { return false; }));
		assert(warm.resolve(0, "failure", words, translate, create));
		assert(compiled == 6);
		cache updated("private", digest{1}, hash);
		assert(updated.restore(saved));
		assert(updated.resolve(0, "same", words, translate, create));
		assert(compiled == 7);
	}

	void malformed()
	{
		cache c("private", {}, hash);
		code words;
		assert(c.resolve(0, "A", words, [&] { words = module(0); return true; }, [] { return true; }));
		auto bytes = c.snapshot();
		cache target("private", {}, hash);
		assert(!target.restore(bytes.substr(0, bytes.size() - 1)));
		auto flipped = bytes;
		flipped[cache::overhead] ^= 1;
		assert(!target.restore(flipped));
		bytes.resize(bytes.size() - sizeof(digest));
		const auto record = bytes.substr(cache::magic.size() + sizeof(digest));
		assert(!target.restore(seal(bytes + record))); // Duplicate key
		assert(!target.restore(seal(bytes + "truncated")));
		const auto data = cache::magic.size() + sizeof(digest) + cache::prefix;
		for (auto index : {data - 1, data, data + 5 * sizeof(word), data + 6 * sizeof(word)})
		{
			auto bad = bytes;
			bad[index] ^= 1;
			assert(!target.restore(seal(bad)));
		}
		unsigned compiled = 0;
		assert(target.resolve(0, "A", words, [&] { ++compiled; words = module(0); return true; }, [] { return true; }));
		assert(compiled == 1);
	}

	void concurrent()
	{
		cache c("private", {}, hash);
		std::array<std::thread, 8> workers;
		std::atomic<unsigned> builds{};
		const auto use = [&](cache& pack)
		{
			for (unsigned i = 0; i < 64; ++i)
			{
				code words;
				assert(pack.resolve(0, std::to_string(i), words, [&] { ++builds; words = module(0); return true; },
					[&] { return words == module(0); }));
			}
		};
		for (auto& t : workers) t = std::thread([&] { use(c); });
		for (auto& t : workers) t.join();
		assert(builds >= 64 && builds <= 512);
		cache next("private", {}, hash);
		assert(next.restore(c.snapshot()));
		builds = 0;
		use(next);
		assert(!builds && next.snapshot().empty());
	}
}

int main()
{
	assert(uwp_shader::spirv_path("", "BCUS98372").empty());
	assert(uwp_shader::spirv_path("private/", "../S98372").empty());
	assert(uwp_shader::spirv_path("private/", "BCUS98372") == "private/spirv-cache/BCUS98372.bin");
	assert(!cache::fits(cache::max_file + 1, 0, cache::reserve + cache::max_file));
	assert(!cache::fits(cache::max_file, cache::max_total - cache::max_file + 1, ~std::uint64_t{}));
	assert(!cache::fits(4096, 0, cache::reserve + 4095));
	assert(cache::fits(4096, 0, cache::reserve + 4096));
	round_trip();
	malformed();
	concurrent();
}
