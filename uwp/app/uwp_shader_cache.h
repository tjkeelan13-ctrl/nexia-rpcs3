#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace uwp_shader
{
	// The cache path includes the game and the PPU executable. Keep it opaque
	// here so no component of an external path can escape LocalState.
	struct driver_cache
	{
		static constexpr std::uint64_t max_file = 64u << 20, max_total = 256u << 20;
		static constexpr std::uint64_t reserve = 256u << 20, legacy_limit = 512u << 20;

		template <typename Hash>
		static std::string path(const std::string& root, std::string_view source, Hash hash)
		{
			std::array<std::uint8_t, 32> key{};
			if (root.empty() || source.empty() || !hash(source, key)) return {};
			constexpr char hex[] = "0123456789abcdef";
			std::string result = root + "driver-cache/";
			for (auto byte : key)
			{
				result += hex[byte >> 4];
				result += hex[byte & 15];
			}
			return result + ".bin";
		}

		static constexpr bool fits(std::uint64_t size, std::uint64_t used, std::uint64_t available)
		{
			// Both the previous file and the new temporary file must fit.
			if (!size || size > max_file) return false;
			const std::uint64_t staged = (size + 4095) & ~std::uint64_t{4095};
			return used <= max_total - staged && available >= reserve + staged;
		}

		// Never replace the previous blob with a partial write. Give the
		// background writer cancellation points even on slow removable media.
		static constexpr std::size_t chunk = 512u << 10;
		template <typename Write, typename Cancel>
		static bool write_snapshot(std::size_t size, Write write, Cancel cancelled)
		{
			if (!size || size > legacy_limit) return false;
			for (std::size_t pos = 0; pos < size;)
			{
				const auto n = (std::min)(size - pos, chunk);
				if (cancelled() || write(pos, n) != n) return false;
				pos += n;
			}
			return !cancelled();
		}

		static constexpr bool keep_baseline(std::uint64_t capacity, std::uint64_t free, std::uint64_t reserve)
		{
			return capacity && capacity <= (32u << 20) && free >= (std::max)(reserve, std::uint64_t{1280}) + 128;
		}

		template <typename Load>
		static bool restore(const std::string& local, const std::string& legacy, bool newer_legacy, Load load)
		{
			const auto use_local = [&] { return !local.empty() && load(local, max_file); };
			const auto use_legacy = [&] { return !legacy.empty() && load(legacy, legacy_limit); };
			return newer_legacy ? use_legacy() || use_local() : use_local() || use_legacy();
		}
	};

	// Runs under the pipeline map lock. Lookups can only postpone expiration,
	// so while over budget we can skip scans up to the first possible expiry.
	struct pipeline_expiry
	{
		std::uint64_t next_scan = 0;
		std::size_t previous_limit = 0;

		static constexpr std::size_t retirement_count(std::size_t resident, std::size_t limit)
		{
			if (!limit || resident <= limit) return 0;
			return resident - (limit - limit / 8);
		}

		template <typename Map, typename Pipeline>
		auto collect(Map& storage, std::size_t limit, std::uint64_t idle_us, std::uint64_t now,
			const Pipeline* current, const Pipeline* previous, std::size_t max_retired = 0)
		{
			std::vector<typename Map::mapped_type> retired;
			if (!limit || storage.size() <= limit || (now < next_scan && previous_limit == limit)) return retired;
			previous_limit = limit;
			std::size_t ready = 0;

			next_scan = now + idle_us;
			std::vector<std::pair<std::uint64_t, typename Map::iterator>> idle;
			for (auto it = storage.begin(); it != storage.end(); ++it)
			{
				const auto* program = it->second.get();
				if (!program) continue; // Pending, stamped when published.
				++ready;
				const std::uint64_t last = program->uwp_last_use.load(std::memory_order_relaxed);
				if (last + idle_us > now)
					next_scan = std::min(next_scan, last + idle_us);
				else if (program == current || program == previous)
					next_scan = std::min(next_scan, now + 100'000); // Binding may change.
				else
					idle.emplace_back(last, it);
			}

			// Pending entries reserve keys, not resident driver objects. During a
			// scene burst they could otherwise evict hundreds of preloaded PSOs.
			// Check again soon as workers publish, even when all entries look cold.
			if (ready < storage.size()) next_scan = std::min(next_scan, now + 250'000);
			const auto excess = retirement_count(ready, limit);
			if (!excess) return retired;
			auto count = std::min(idle.size(), excess);
			if (max_retired && count > max_retired) count = max_retired;
			if (count < idle.size()) next_scan = 0;
			std::partial_sort(idle.begin(), idle.begin() + count, idle.end(),
				[](const auto& a, const auto& b) { return a.first < b.first; });
			retired.reserve(count);
			for (std::size_t i = 0; i < count; ++i)
			{
				auto it = idle[i].second;
				retired.emplace_back(std::move(it->second));
				storage.erase(it);
			}
			return retired;
		}
	};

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
