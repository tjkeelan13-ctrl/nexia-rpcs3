#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace uwp_shader
{
	// Many PSOs reference the same raw program. Keep this index only for the
	// duration of the parallel preload. Give each consumer its own mutable copy.
	template <typename T>
	class raw_cache
	{
		static_assert(16 % sizeof(T) == 0);

		struct bucket
		{
			std::mutex mutex;
			std::unordered_map<std::uint64_t, std::vector<T>> entries;
			std::size_t bytes = 0;
		};

		std::array<bucket, 32> buckets;

	public:
		// At most 4 MiB of retained program bytes per stage, plus a bounded index.
		static constexpr std::size_t bucket_bytes = 128 * 1024;
		static constexpr std::size_t bucket_entries = 512;

		template <typename Open>
		std::vector<T> read(std::uint64_t hash, Open open)
		{
			// Serialize opens of the same program, leaving other buckets independent.
			auto& slot = buckets[(hash ^ (hash >> 32)) % buckets.size()];
			std::lock_guard lock(slot.mutex);
			if (const auto it = slot.entries.find(hash); it != slot.entries.end())
				return it->second;

			auto file = open();
			const std::uint64_t size = file ? file.size() : 0;
			// RSX instructions are 16 bytes. Never retain a failed or torn read.
			if (!size || size % 16 || size > (16u << 20))
				return {};

			std::vector<T> data(size / sizeof(T));
			if (file.read(data.data(), size) != size)
				return {};

			if (size <= bucket_bytes - slot.bytes && slot.entries.size() < bucket_entries)
			{
				slot.entries.emplace(hash, data);
				slot.bytes += size;
			}
			return data;
		}
	};

	// Per renderer and shader stage. Avoid checking the same file on every new
	// pipeline, but revalidate periodically and retry every unsuccessful write.
	class recent_files
	{
		struct entry
		{
			std::mutex mutex;
			std::uint64_t hash = 0;
			std::uint64_t bytes = 0;
			unsigned remaining = 0;
		};

		std::array<entry, 1024> slots{};

	public:
		template <typename Verify>
		bool check(std::uint64_t hash, std::uint64_t bytes, Verify verify)
		{
			if (!bytes)
				return false;
			auto& slot = slots[(hash ^ (hash >> 32)) % slots.size()];
			std::lock_guard lock(slot.mutex);
			if (slot.remaining && slot.hash == hash && slot.bytes == bytes)
			{
				--slot.remaining;
				return true;
			}
			slot.remaining = 0;
			if (!verify())
				return false;
			slot.hash = hash;
			slot.bytes = bytes;
			slot.remaining = 63;
			return true;
		}
	};

	struct preload
	{
		raw_cache<std::uint32_t> vertex;
		raw_cache<char> fragment;
	};
}
