#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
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

		template <typename Map, typename Pipeline, typename Rank = std::nullptr_t>
		auto collect(Map& storage, std::size_t limit, std::uint64_t idle_us, std::uint64_t now,
			const Pipeline* current, const Pipeline* previous, std::size_t max_retired = 0, Rank rank = nullptr)
		{
			std::vector<typename Map::mapped_type> retired;
			if (!limit || storage.size() <= limit || (now < next_scan && previous_limit == limit)) return retired;
			previous_limit = limit;
			std::size_t ready = 0;

			next_scan = now + idle_us;
			using order = std::pair<unsigned, std::uint64_t>;
			std::vector<std::pair<order, typename Map::iterator>> idle;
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
				{
					unsigned weight = 0;
					if constexpr (!std::is_same_v<Rank, std::nullptr_t>) weight = rank(*program);
					idle.emplace_back(order{weight, last}, it);
				}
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

	// Optional LocalState copy of fixed-size pipeline descriptors. The live
	// directory is authoritative. A missing, replaced or newly discovered
	// file never inherits an ordinal from a previous directory walk.
	class descriptor_index
	{
		static constexpr std::size_t header = 48, name_bytes = 72, prefix = name_bytes + 8;
		static constexpr std::string_view magic = "NXDESC01";
		std::size_t width{}, stride{};
		std::string old, next;
		std::unordered_map<std::string_view, const char*> records;
		std::atomic<unsigned> reused{}, filled{};

		bool eligible(std::string_view name, std::int64_t stamp) const
		{
			return width && stamp > 0 && name.size() < name_bytes && name.ends_with(".bin") &&
				name.find_first_not_of("0123456789ABCDEF+") == name.size() - 4;
		}

	public:
		static constexpr std::size_t limit = 12u << 20;
		using digest = std::array<std::uint8_t, 32>;

		bool begin(std::size_t count, std::size_t size)
		{
			if (width || !count || count > 8192 || !size || size > (limit - header) / count - prefix)
				return false;
			width = size;
			stride = prefix + size;
			next.resize(header + count * stride);
			std::memcpy(next.data() + 32, magic.data(), magic.size());
			const std::uint64_t format = size;
			std::memcpy(next.data() + 40, &format, sizeof(format));
			return true;
		}

		template<class Hash>
		bool restore(std::string bytes, Hash hash)
		{
			if (!width || !old.empty() || bytes.size() <= header || bytes.size() > limit ||
				(bytes.size() - header) % stride || (bytes.size() - header) / stride > 8192 ||
				bytes.compare(32, 16, next, 32, 16)) return false;
			digest expected{};
			if (!hash(std::string_view(bytes).substr(32), expected) ||
				std::memcmp(expected.data(), bytes.data(), expected.size())) return false;
			old = std::move(bytes);
			for (std::size_t i = header; i < old.size(); i += stride)
			{
				const char* slot = old.data() + i;
				if (!slot[0]) continue;
				const auto len = std::string_view(slot, name_bytes).find(char{});
				if (len == std::string_view::npos || !records.emplace(std::string_view(slot, len), slot).second)
				{
					records.clear();
					return false;
				}
			}
			return true;
		}

		// Lookup is read-only while workers run. Revalidate the reconstructed
		// descriptor filename on the caller before using any packed bytes.
		bool lookup(std::string_view name, std::int64_t stamp, void* out) const
		{
			if (!eligible(name, stamp)) return false;
			const auto it = records.find(name);
			if (it == records.end() || std::memcmp(it->second + name_bytes, &stamp, sizeof(stamp))) return false;
			std::memcpy(out, it->second + prefix, width);
			return true;
		}

		void record(std::size_t index, std::string_view name, std::int64_t stamp, const void* data, bool hit)
		{
			if (!eligible(name, stamp) || index >= (next.size() - header) / stride) return;
			// Every load worker owns a different directory position.
			char* slot = next.data() + header + index * stride;
			std::memcpy(slot, name.data(), name.size());
			std::memcpy(slot + name_bytes, &stamp, sizeof(stamp));
			std::memcpy(slot + prefix, data, width);
			if (hit) reused.fetch_add(1, std::memory_order_relaxed);
			filled.fetch_add(1, std::memory_order_relaxed);
		}

		unsigned hits() const { return reused.load(std::memory_order_relaxed); }

		template<class Hash>
		std::string finish(Hash hash)
		{
			// Avoid wear on unchanged launches, even if the listing order
			// differs. Partial listings cannot displace a larger good index.
			if (!width || filled == hits() || filled < records.size()) return {};
			digest sum{};
			if (!hash(std::string_view(next).substr(32), sum)) return {};
			std::memcpy(next.data(), sum.data(), sum.size());
			return std::move(next);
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
		// A slow file open should not monopolize the entire map bucket.
		std::array<std::mutex, 256> readers;

	public:
		// At most 4 MiB of retained program bytes per stage, plus a bounded index.
		static constexpr std::size_t bucket_bytes = 128 * 1024;
		static constexpr std::size_t bucket_entries = 512;

		template <typename Open>
		std::vector<T> read(std::uint64_t hash, Open open)
		{
			const auto lane = hash ^ (hash >> 32);
			auto& slot = buckets[lane % buckets.size()];
			std::lock_guard reader(readers[lane % readers.size()]);
			{
				std::lock_guard lock(slot.mutex);
				if (const auto it = slot.entries.find(hash); it != slot.entries.end())
					return it->second;
			}

			auto file = open();
			const std::uint64_t size = file ? file.size() : 0;
			// RSX instructions are 16 bytes. Never retain a failed or torn read.
			if (!size || size % 16 || size > (16u << 20))
				return {};

			std::vector<T> data(size / sizeof(T));
			if (file.read(data.data(), size) != size)
				return {};

			std::lock_guard lock(slot.mutex);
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
			auto& slot = slots[(hash ^ (hash >> 32)) % slots.size()];
			std::lock_guard lock(slot.mutex);
			return check_owned(hash, bytes, verify);
		}

		// Only the dedicated disk writer touches its raw file indexes.
		template <typename Verify>
		bool check_owned(std::uint64_t hash, std::uint64_t bytes, Verify verify)
		{
			if (!bytes)
				return false;
			auto& slot = slots[(hash ^ (hash >> 32)) % slots.size()];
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

		void invalidate_owned()
		{
			for (auto& slot : slots) slot.remaining = 0;
		}
	};

	// Producers publish the live pipeline before submitting its optional disk
	// copy. The front entry stays in the budget and duplicate check during I/O.
	template <typename Record>
	class write_queue
	{
	public:
		static constexpr std::size_t max_jobs = 96;
		static constexpr std::size_t max_bytes = 2u << 20;
		struct stats
		{
			unsigned saved{}, failed{}, merged{}, skipped{}, peak{};
		};

	private:
		struct job
		{
			Record descriptor;
			std::size_t fp_size;
			std::vector<unsigned char> raw;
		};
		std::list<job> pending;
		std::mutex mutex;
		std::condition_variable changed;
		std::size_t bytes = 0;
		bool closing = false;
		stats totals{};

	public:
		bool submit(const Record& descriptor, const void* fp, std::size_t fp_size, const void* vp, std::size_t vp_size)
		{
			std::unique_lock lock(mutex);
			if (closing || !fp || !vp || !fp_size || !vp_size || fp_size % 16 || vp_size % 16 ||
				fp_size > max_bytes || vp_size > max_bytes - fp_size)
			{
				++totals.skipped;
				return false;
			}
			const auto size = fp_size + vp_size;
			for (const auto& entry : pending)
			{
				if (entry.fp_size == fp_size && entry.raw.size() == size &&
					!std::memcmp(&entry.descriptor, &descriptor, sizeof(Record)) &&
					!std::memcmp(entry.raw.data(), fp, fp_size) &&
					!std::memcmp(entry.raw.data() + fp_size, vp, vp_size))
				{
					++totals.merged;
					return true;
				}
			}
			// Never stall the compiler on a full or disconnected drive. A
			// skipped descriptor isn't memoized, so it remains retryable.
			if (pending.size() >= max_jobs || size + sizeof(Record) > max_bytes - bytes)
			{
				++totals.skipped;
				return false;
			}
			pending.push_back(job{descriptor, fp_size, std::vector<unsigned char>(size)});
			auto& entry = pending.back();
			std::memcpy(entry.raw.data(), fp, fp_size);
			std::memcpy(entry.raw.data() + fp_size, vp, vp_size);
			bytes += size + sizeof(Record);
			totals.peak = (std::max)(totals.peak, static_cast<unsigned>(pending.size()));
			lock.unlock();
			changed.notify_one();
			return true;
		}

		// A single consumer, joined by the renderer. Entries are immutable
		// while queued. No lock is held during any stat, write or rename.
		template <typename Raw, typename Commit>
		void run(Raw raw, Commit commit)
		{
			std::unique_lock lock(mutex);
			for (;;)
			{
				changed.wait(lock, [&] { return closing || !pending.empty(); });
				if (pending.empty()) return;
				const auto& entry = pending.front();
				lock.unlock();
				const bool ok = raw(true, entry.descriptor.fragment_program_hash, entry.raw.data(), entry.fp_size) &&
					raw(false, entry.descriptor.vertex_program_hash, entry.raw.data() + entry.fp_size, entry.raw.size() - entry.fp_size) &&
					commit(entry.descriptor);
				lock.lock();
				if (ok) ++totals.saved;
				else ++totals.failed;
				bytes -= entry.raw.size() + sizeof(Record);
				pending.pop_front();
			}
		}

		void close()
		{
			{
				std::lock_guard lock(mutex);
				closing = true;
			}
			changed.notify_one();
		}

		stats report()
		{
			std::lock_guard lock(mutex);
			return totals;
		}
	};

	struct preload
	{
		raw_cache<std::uint32_t> vertex;
		raw_cache<char> fragment;
	};
}
