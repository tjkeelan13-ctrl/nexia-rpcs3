#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>

namespace uwp_mk_draw
{
	using word = std::uint32_t;
	using sample = std::array<word, 8>;
	inline std::array<std::atomic<word>, 8> latest{};

	// The existing material index reports probes and hits as two counters
	// packed into a single 64-bit word. Batch the updates on the RSX thread.
	inline thread_local std::uint64_t probes{};
	inline void probe(bool hit)
	{
		probes += hit ? 0x100000001ull : 1ull;
	}

	inline void flush(std::atomic<std::uint64_t>& total)
	{
		if (probes) total.fetch_add(probes, std::memory_order_relaxed);
		probes = 0;
	}

	// RSX thread owns the running counts. Publish once per presented
	// frame, independently of the polling interval of the statistics UI.
	struct activity
	{
		word referenced{}, skipped{}, uploads{}, invalid{};
		word direct{}, reused{}, deferred{}, missing{};

		void resolved(word active, word inspected)
		{
			referenced += std::popcount(active);
			skipped += std::popcount(active & ~inspected);
		}

		void publish() const
		{
			const sample counters{referenced, skipped, uploads, invalid, direct, reused, deferred, missing};
			for (unsigned i = 0; i < counters.size(); ++i)
				latest[i].store(counters[i], std::memory_order_relaxed);
		}
	};

	inline sample snapshot()
	{
		sample result{};
		for (unsigned i = 0; i < result.size(); ++i)
			result[i] = latest[i].load(std::memory_order_relaxed);
		return result;
	}

	// Reuse the sampler already owned by this slot only. The image,
	// cache protection, component mapping and barriers are still resolved
	// for the current texture. An address change alone cannot change the
	// sampler of an ordinary, single-sample shader-read color texture.
	struct sampler_recipe
	{
		using key = std::array<word, 13>;
		key state{};
		std::uintptr_t sampler{};

		static key capture(const word* registers, word control2, word control3,
			word remap, word features, word anisotropy, float lod_bias, word direct_mips = 0)
		{
			key result{registers[1], registers[2], registers[3], registers[4],
				registers[5], registers[6], registers[7], control2, control3,
				remap, features, anisotropy, std::bit_cast<word>(lod_bias)};
			if (direct_mips)
			{
				// For direct 2D color images, dimensions only affect
				// sampler setup through the clamped mip count. Pitch
				// and depth still participate in the image lookup.
				result[0] &= 0xffffu;
				result[5] = direct_mips;
				result[8] = 0;
			}
			return result;
		}

		bool matches(std::uintptr_t current, const key& request) const
		{
			return current && sampler == current && state == request;
		}
	};
}
