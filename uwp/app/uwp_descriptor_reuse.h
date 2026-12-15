#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace uwp_descriptors
{
	// Only fixed, non-array graphics layouts qualify. Each normal commit can
	// append at most one descriptor per binding to any staging array. Flush
	// at the threshold and allow a whole extra commit without reallocating
	// memory referenced by queued VkWriteDescriptorSet pointers.
	inline constexpr unsigned max_bindings = 32;
	inline constexpr unsigned flush_at = 512;
	inline constexpr unsigned capacity = flush_at + max_bindings;

	constexpr bool eligible(bool graphics, unsigned slots, unsigned descriptors)
	{
		return graphics && slots && slots <= max_bindings && slots == descriptors;
	}

	// Layout and slot type are fixed by the owning table. Include resource IDs
	// as Vulkan handles can be recycled, and compare the entire key on a hit.
	using binding = std::array<std::uint64_t, 4>;
	inline std::atomic<std::uint64_t> recorded{}, reused{};

	template<typename Handle>
	class recent_sets
	{
		static constexpr unsigned ways = 4;
		std::array<Handle, ways> handles{};
		std::vector<binding> snapshots;
		std::uint64_t command{}, generation{};
		unsigned count{}, cursor{};

	public:
		Handle find(std::uint64_t recording, std::uint64_t pool, std::span<const binding> key) const
		{
			if (!recording || command != recording || generation != pool ||
				key.empty() || snapshots.size() != ways * key.size()) return {};

			for (unsigned i = 0; i < count; ++i)
			{
				if (!std::memcmp(snapshots.data() + i * key.size(), key.data(), key.size_bytes()))
					return handles[i];
			}
			return {};
		}

		void remember(std::uint64_t recording, std::uint64_t pool, std::span<const binding> key, Handle set)
		{
			if (!recording || key.empty() || key.size() > max_bindings || !set) return;
			if (command != recording || generation != pool || snapshots.size() != ways * key.size())
			{
				command = recording;
				generation = pool;
				cursor = count = 0;
				snapshots.resize(ways * key.size());
			}

			std::memcpy(snapshots.data() + cursor * key.size(), key.data(), key.size_bytes());
			handles[cursor] = set;
			if (count < ways) ++count;
			cursor = (cursor + 1) % ways;
		}
	};
}
