#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uwp_spu
{
	// The shell sets this before boot. Never load native objects from the
	// removable game/cache drive or from a game-controlled path.
	inline std::string private_root, object_abi;

	inline std::string object_path(std::string_view root, std::string_view id)
	{
		// Only canonical disc and PSN serials. Never interpret a title as
		// a directory, drive, stream name or arbitrary filename.
		if (root.empty() || id.size() != 9 ||
			id.substr(0, 4).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != std::string_view::npos ||
			id.substr(4).find_first_not_of("0123456789") != std::string_view::npos) return {};
		return std::string(root) + "spu-" + std::string(id) + ".objects";
	}

	// One bounded private file per title. A single
	// read before the workers start and an atomic replacement after join keep
	// the compiler threads free of filesystem calls. Objects are relocatable,
	// never copies of executable memory. No live mapping survives shutdown.
	class object_pack
	{
	public:
		using key = std::array<std::uint8_t, 32>;
		// A warm 5,302-program cache can run out of bytes before slots.
		// Reserve four more MiB per title inside the same aggregate quota.
		static constexpr std::size_t max_file = 28u << 20;
		static constexpr std::size_t max_total = 256u << 20;
		static constexpr std::size_t max_object = 2u << 20;
		// A 4,870-program cache previously had to compile hundreds of short
		// blocks on every replay. Allow more entries within the same byte
		// limits. Priority objects still displace short ones under pressure.
		static constexpr std::size_t max_records = 6144;
		static constexpr std::size_t min_words = 128;
		static constexpr std::size_t priority_words = 32; // .91 replay floor
		using encoder = std::string (*)(std::string_view);
		using decoder = bool (*)(std::string_view, std::span<char>);
	private:
		static constexpr std::string_view magic = "NSPUOBJ2";
		static constexpr std::size_t overhead = sizeof(key) + 2 * sizeof(std::uint32_t);
		struct record
		{
			std::string bytes;
			std::uint32_t original{};
			bool used = false;
			bool fresh = false;
			bool spare = false;
		};
		std::map<key, record> records;
		std::vector<record*> pending;
		// Workers can finish out of size order. Only fresh, unpublished
		// short objects can be displaced while workers are active.
		std::vector<decltype(records)::iterator> spare_pending;
		std::size_t spare_bytes{};
		std::size_t occupied = magic.size() + sizeof(key), kept{}, staged = magic.size() + sizeof(key);
		std::mutex mutex;
		const encoder compress;
		const decoder expand;
		bool read_only = false;
	public:
		explicit object_pack(encoder encode = nullptr, decoder decode = nullptr)
			: compress(encode), expand(decode) {}

		// Read after join only.
		unsigned hits{}, misses{}, added{}, skipped{}, invalid{};
		unsigned byte_skips{}, oversize{}, timer_misses{}, short_misses{};
		std::uint64_t backend_us{};
		// Four non-overlapping CPU worker intervals. Backend work on
		// misses is already included in the last (object) interval.
		std::array<std::uint64_t, 4> replay_us{};

		// Subset of the optimization interval. Reuse the per-module lock,
		// never take it or read the clock for each function in a module.
		std::uint64_t replay_functions{}, straight_functions{}, verify_us{};

		void note_replay(const std::array<std::uint64_t, 4>& elapsed,
			std::size_t functions, std::size_t straight, std::uint64_t verification)
		{
			std::lock_guard lock(mutex);
			replay_functions += functions;
			straight_functions += straight;
			verify_us += verification;
			for (unsigned i = 0; i < replay_us.size(); ++i) replay_us[i] += elapsed[i];
		}

		// These are overlapping observations on a newly emitted object.
		// Time excludes IR transforms, archive lookup, compression and linking.
		void note_backend(bool timer, std::size_t words, std::uint64_t elapsed_us)
		{
			std::lock_guard lock(mutex);
			timer_misses += timer;
			short_misses += words < priority_words;
			backend_us += elapsed_us;
		}

		// Validate the complete archive before exposing any bytes to LLVM.
		template<typename Hash>
		bool load(std::string_view input, Hash hash, bool preserve = false)
		{
			if (!records.empty() || input.size() > max_file || input.size() <= magic.size() + sizeof(key) ||
				!input.starts_with(magic)) return false;
			key expected{};
			std::memcpy(expected.data(), input.data() + input.size() - expected.size(), expected.size());
			input.remove_suffix(expected.size());
			if (expected == key{} || hash(input) != expected) return false;
			input.remove_prefix(magic.size());

			decltype(records) checked;
			while (!input.empty())
			{
				if (input.size() < overhead || checked.size() >= max_records) return false;
				key id{};
				std::uint32_t size = 0, original = 0;
				std::memcpy(id.data(), input.data(), id.size());
				std::memcpy(&size, input.data() + id.size(), sizeof(size));
				std::memcpy(&original, input.data() + id.size() + sizeof(size), sizeof(original));
				input.remove_prefix(overhead);
				if (!size || size > original || original > max_object || size > input.size() ||
					(size < original && !expand)) return false;
				if (!checked.emplace(id, record{std::string(input.substr(0, size)), original}).second) return false;
				input.remove_prefix(size);
			}
			records.swap(checked);
			// A speculative pass can read a good pack but won't replace it.
			// Only a successful load changes the policy, before workers start.
			read_only = preserve;
			return true;
		}

		// Allocate only on a match. The caller owns the destination and must
		// discard it if an incomplete or damaged frame fails to decode.
		template<typename Allocate>
		bool lookup_into(const key& id, Allocate&& allocate, std::size_t words = min_words)
		{
			std::unique_lock lock(mutex);
			const auto it = records.find(id);
			if (it == records.end() || (it->second.fresh && it->second.spare && !it->second.used))
			{
				++misses;
				return false;
			}
			auto& item = it->second;
			// All exposed map nodes and payloads are stable until join.
			// Expand outside the lock, up to 2 MiB per job.
			lock.unlock();
			const std::span<char> result = allocate(item.original);
			if (result.size() != item.original)
			{
				lock.lock();
				++misses;
				return false;
			}
			if (item.original == item.bytes.size())
				std::memcpy(result.data(), item.bytes.data(), result.size());
			else if (!expand(item.bytes, result))
			{
				lock.lock();
				++invalid;
				++misses;
				return false;
			}
			lock.lock();
			if (!item.used && !item.fresh)
			{
				if (words < priority_words) item.spare = true;
				else
				{
					++kept;
					item.used = true;
					occupied += overhead + item.bytes.size();
				}
			}
			++hits;
			return true;
		}

		std::string lookup(const key& id, std::size_t words = min_words)
		{
			std::string result;
			if (!lookup_into(id, [&](std::size_t size) -> std::span<char>
			{
				result.resize(size);
				return result;
			}, words)) return {};
			return result;
		}

		void insert(const key& id, std::string_view object, std::size_t words = min_words)
		{
			if (read_only || object.empty() || object.size() > max_object)
			{
				std::lock_guard lock(mutex);
				++skipped;
				oversize += !read_only && object.size() > max_object;
				return;
			}
			auto encoded = compress && expand ? compress(object) : std::string{};
			if (encoded.empty() || encoded.size() >= object.size()) encoded.assign(object);
			std::lock_guard lock(mutex);
			const bool spare = words < priority_words;
			const auto cost = overhead + encoded.size();
			const auto full = [&]
			{
				return staged + spare_bytes + cost > max_file || pending.size() + spare_pending.size() >= max_records;
			};
			if (staged + cost > max_file || pending.size() >= max_records || (spare && full()))
			{
				++skipped;
				byte_skips += staged + cost + (spare ? spare_bytes : 0) > max_file;
				return;
			}
			const auto [it, ok] = records.try_emplace(id, record{std::move(encoded), static_cast<std::uint32_t>(object.size()), false, true, spare});
			if (!ok) return;
			if (spare)
			{
				spare_pending.push_back(it);
				spare_bytes += cost;
			}
			else
			{
				// A late large function must fit whenever it would have fit in
				// .91. Each short candidate can be removed at most once.
				while (full())
				{
					byte_skips += staged + spare_bytes + cost > max_file;
					const auto victim = spare_pending.back();
					spare_bytes -= overhead + victim->second.bytes.size();
					records.erase(victim);
					spare_pending.pop_back();
					++skipped;
					--added;
				}
				pending.push_back(&it->second);
				staged += cost;
			}
			++added;
		}

		template<typename Hash>
		std::string save(Hash hash)
		{
			// Only priority hits reserved space during lookup. Keep priority
			// additions next, then short hits and finally short additions.
			const auto keep = [&](record& item)
			{
				if (occupied + overhead + item.bytes.size() > max_file || kept >= max_records)
				{
					if (item.fresh)
					{
						byte_skips += occupied + overhead + item.bytes.size() > max_file;
						++skipped;
						--added;
					}
					return;
				}
				++kept;
				item.used = true;
				occupied += overhead + item.bytes.size();
			};
			for (auto* item : pending) keep(*item);
			pending.clear();
			for (auto& [id, item] : records)
				if (item.spare && !item.fresh && !item.used) keep(item);
			for (auto it : spare_pending) keep(it->second);
			spare_pending.clear();
			spare_bytes = 0;
			if (!added) return {};
			// All workers have joined and no borrowed payload is live. Drop
			// superseded objects before reserving the output buffer. At most
			// two packs of payload coexist, including when every key changed.
			std::erase_if(records, [](const auto& entry) { return !entry.second.used; });
			std::string out(magic);
			out.reserve(occupied);
			for (const auto& [id, item] : records)
			{
				const auto size = static_cast<std::uint32_t>(item.bytes.size());
				out.append(reinterpret_cast<const char*>(id.data()), id.size());
				out.append(reinterpret_cast<const char*>(&size), sizeof(size));
				out.append(reinterpret_cast<const char*>(&item.original), sizeof(item.original));
				out.append(item.bytes);
			}
			const auto sum = hash(out);
			if (sum == key{}) return {};
			out.append(reinterpret_cast<const char*>(sum.data()), sum.size());
			return out;
		}
	};
}
