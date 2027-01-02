#pragma once

#include "uwp_depth_clip.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace uwp_shader
{
	// The shell sets both before launching the renderer. No game/cache
	// drive, save directory or shader path is used to find these files.
	inline std::string spirv_root, spirv_abi;
	inline std::atomic<std::uint32_t> spirv_hits{}, spirv_misses{}, spirv_added{}, spirv_invalid{};
	inline std::atomic<std::uint32_t> spirv_full{}, spirv_rejected{}, spirv_duplicate{}, spirv_bytes{};

	inline std::string spirv_path(std::string_view root, std::string_view title)
	{
		if (root.empty() || !root.ends_with('/') || title.size() != 9 ||
			title.substr(0, 4).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != title.npos ||
			title.substr(4).find_first_not_of("0123456789") != title.npos) return {};
		return std::string(root) + "spirv-cache/" + std::string(title) + ".bin";
	}

	// Cache only glslang output. Driver modules, Vulkan handles, descriptors
	// and shader bindings are recreated normally. Private packs are read
	// before preload and replaced only after the pipeline threads stop.
	class spirv_cache
	{
	public:
		using word = std::uint32_t;
		using code = std::vector<word>;
		using digest = std::array<std::uint8_t, 32>;
		using hash_fn = bool (*)(std::string_view, digest&);
		static constexpr std::size_t max_file = 8u << 20, max_module = 512u << 10, max_count = 2048;
		// Preserve the four original packs. A warm game can save small
		// additions without rewriting a nearly full 8 MiB file on exit.
		// Each incremental pack is independently readable and replaceable.
		// Keep the original seven files byte-compatible. Story levels can
		// spill into two additional packs. Allow room for other titles
		// and a staged replacement under the shared directory quota.
		static constexpr std::array<std::size_t, 9> capacity{
			max_file, max_file, max_file, max_file, 3u << 20, 3u << 20, 2u << 20,
			4u << 20, 4u << 20
		};
		static constexpr unsigned max_packs = capacity.size();
		static constexpr std::uint64_t max_total = 128u << 20, reserve = 256u << 20;
		static constexpr std::string_view magic = "NSPIRV01";
		static constexpr std::size_t overhead = magic.size() + 2 * sizeof(digest);
		static constexpr std::size_t prefix = sizeof(digest) + 2 * sizeof(word);
		const std::string path;

		// Keep the compiler's reserve and room for one temporary read buffer.
		// Loading and saving one pack at a time keeps that buffer bounded.
		static constexpr unsigned pack_limit(std::uint64_t available, std::uint64_t reserve_bytes, std::string_view title = {})
		{
			if (available < reserve_bytes) return 0;
			std::uint64_t needed = max_file;
			unsigned count = 0;
			for (const auto bytes : capacity)
			{
				if (count == 7 && title != "BCUS98372") break;
				needed += bytes;
				if (available - reserve_bytes < needed) break;
				++count;
			}
			return count;
		}

		spirv_cache(std::string file, digest build, hash_fn hash, unsigned extra_packs = 0)
			: path(std::move(file)), abi(build), sha256(hash),
			  pack_count(extra_packs >= max_packs ? max_packs : 1 + extra_packs) {}

		unsigned packs() const { return pack_count; }
		static std::string pack_path(const std::string& base, unsigned bank)
		{
			// A downgrade can still read both original files unchanged.
			if (!bank) return base;
			return bank == 1 ? base + ".extra" : base + ".extra" + std::to_string(bank);
		}
		std::string filename(unsigned bank) const { return pack_path(path, bank); }

		static constexpr bool fits(std::uint64_t bytes, std::uint64_t used, std::uint64_t free)
		{
			if (bytes <= overhead || bytes > max_file) return false;
			// Include both the previous archive and its temporary replacement.
			const auto staged = (bytes + 4095) & ~std::uint64_t{4095};
			return used <= max_total - staged && free >= reserve + staged;
		}

		// Additional bounds and stage checks on top of the whole-pack
		// checksum. This is not a validator for importing third-party SPIR-V.
		static bool sane(word model, const code& words)
		{
			if ((model != 0 && model != 4) || words.size() < 10 || words.size() > max_module / sizeof(word) ||
				words[0] != 0x07230203 || words[1] != 0x00010500 || !words[3] || words[4]) return false;
			bool entry = false;
			for (std::size_t i = 5; i < words.size();)
			{
				const auto length = words[i] >> 16;
				if (!length || length > words.size() - i) return false;
				if ((words[i] & 0xffff) == 15) // OpEntryPoint
				{
					if (entry || length < 5 || words[i + 1] != model || !words[i + 2] ||
						words[i + 2] >= words[3] || words[i + 3] != 0x6e69616d || words[i + 4]) return false; // "main"
					entry = true;
				}
				i += length;
			}
			return entry;
		}

		// Called before exposing this object to the compiler threads.
		bool restore(std::string_view bytes, unsigned bank = 0)
		{
			if (bank >= pack_count || occupied[bank] != overhead) return false;
			if (bytes.size() <= overhead || bytes.size() > capacity[bank] || !bytes.starts_with(magic)) return false;
			digest sum{};
			bytes.remove_suffix(sizeof(sum));
			if (!sha256(bytes, sum) || std::memcmp(bytes.data() + bytes.size(), sum.data(), sizeof(sum))) return false;
			bytes.remove_prefix(magic.size());
			if (std::memcmp(bytes.data(), abi.data(), sizeof(abi))) return true; // Another compiler build, ordinary cold start.
			bytes.remove_prefix(sizeof(abi));
			decltype(entries) fresh;
			std::size_t payload = 0;
			while (!bytes.empty())
			{
				if (bytes.size() < prefix || fresh.size() >= max_count) return false;
				key id{};
				word size{};
				std::memcpy(id.first.data(), bytes.data(), sizeof(digest));
				std::memcpy(&id.second, bytes.data() + sizeof(digest), sizeof(word));
				std::memcpy(&size, bytes.data() + sizeof(digest) + sizeof(word), sizeof(word));
				bytes.remove_prefix(prefix);
				if (size > bytes.size() || !size || size > max_module || size % sizeof(word)) return false;
				code words(size / sizeof(word));
				std::memcpy(words.data(), bytes.data(), size);
				bytes.remove_prefix(size);
				if (!sane(id.second, words) ||
					!fresh.emplace(id, record{std::make_shared<const code>(std::move(words)), bank, true}).second) return false;
			}
			// A run on an older build may have put a spill entry into the
			// primary pack. Keep the primary copy. Each pack is authenticated
			// and validated in full before publishing any new entry.
			for (auto it = fresh.begin(); it != fresh.end();)
			{
				if (entries.contains(it->first))
					it = fresh.erase(it);
				else
				{
					payload += prefix + it->second.words->size() * sizeof(word);
					++it;
				}
			}
			if (entries.size() + fresh.size() > max_count) return false;
			entries.merge(fresh);
			occupied[bank] = payload + overhead;
			report_size();
			return true;
		}

		// A shader can share immutable SPIR-V with the cache until destroy().
		// No worker performs file I/O or holds the cache lock during hashing,
		// compilation, driver calls or a copy of a restored module.
		template <typename Compile, typename Create, typename Retry = std::true_type>
		bool resolve(word model, std::string_view source, code& words, Compile compile, Create create,
			std::shared_ptr<const code>* shared = nullptr, Retry retry = {})
		{
			key id{};
			id.second = model;
			if (shared) shared->reset();
			const bool use = !source.empty() && source.size() <= (1u << 20) && (model == 0 || model == 4) &&
				sha256(source, id.first);
			if (use)
			{
				std::shared_ptr<const code> hit;
				{
					std::lock_guard lock(mutex);
					if (auto it = entries.find(id); it != entries.end()) hit = it->second.words;
				}
				if (hit)
				{
					if (shared) *shared = hit;
					else words = *hit;
					if (create())
					{
						++spirv_hits;
						return true;
					}
					if (shared) shared->reset();
					words.clear();
					// Device loss and memory failures say nothing about
					// the stored SPIR-V. Keep this entry and skip GLSL.
					if (!retry()) return false;
					// Retry from GLSL. A concurrent successful replacement
					// must survive a different worker rejecting the old code.
					++spirv_invalid;
					std::lock_guard lock(mutex);
					if (auto it = entries.find(id); it != entries.end() && it->second.words == hit)
					{
						const auto bank = it->second.bank;
						occupied[bank] -= prefix + hit->size() * sizeof(word);
						if (it->second.restored) additive = false;
						entries.erase(it);
						dirty[bank] = true;
						report_size();
					}
				}
				++spirv_misses;
			}
			if (!compile() || !create()) return false;
			if (!use) return true;
			if (!sane(model, words))
			{
				++spirv_rejected;
				return true;
			}

			// Only after a real, successfully created vertex module: identify
			// the exact previous source for the restricted depth fallback.
			// Never resolve the new shader using code from the old source.
			key previous{};
			bool migrated = false;
			if (!model)
			{
				const auto marker = uwp_depth_clip::new_expression;
				if (const auto at = source.find(marker); at != source.npos &&
					source.find(marker, at + marker.size()) == source.npos)
				{
					std::string prior(source);
					prior.replace(at, marker.size(), uwp_depth_clip::old_expression);
					migrated = sha256(prior, previous.first) && previous != id;
				}
			}

			const auto bytes = prefix + words.size() * sizeof(word);
			std::lock_guard lock(mutex);
			if (entries.contains(id))
			{
				++spirv_duplicate;
				return true;
			}
			// Prefer a replacement in the original bank. Preserve the old
			// entry if there is no room for its larger successor. Readers
			// retain shared ownership even when the original key is gone.
			const auto old = migrated ? entries.find(previous) : entries.end();
			const auto prior_bank = old == entries.end() ? pack_count : old->second.bank;
			const auto reclaimed = old == entries.end() ? 0 : prefix + old->second.words->size() * sizeof(word);
			unsigned bank = 0;
			if (prior_bank < pack_count && bytes <= capacity[prior_bank] - occupied[prior_bank] + reclaimed)
				bank = prior_bank;
			else
				while (bank < pack_count && bytes > capacity[bank] - occupied[bank]) ++bank;
			if (bank == pack_count || (old == entries.end() && entries.size() >= max_count))
			{
				++spirv_full;
				return true;
			}

			auto saved = shared ? std::make_shared<const code>(std::move(words)) : std::make_shared<const code>(words);
			if (shared) *shared = saved;
			entries.emplace(id, record{std::move(saved), bank});
			if (old != entries.end())
			{
				occupied[prior_bank] -= reclaimed;
				if (old->second.restored) additive = false;
				entries.erase(old);
				dirty[prior_bank] = true;
			}
			occupied[bank] += bytes;
			report_size();
			++spirv_added;
			dirty[bank] = true;
			return true;
		}

		// Only after the workers have joined. First-fit keeps admission and
		// memory use unchanged during play, but filling tiny holes can dirty
		// several multi-MiB files with just a few KiB of new translations.
		// If all additions fit in one smaller pack, write only that pack.
		// Never relocate a restored module or suppress a repair/migration.
		std::size_t consolidate_additions()
		{
			std::lock_guard lock(mutex);
			if (!additive || pack_count == 1) return 0;
			std::size_t planned = 0;
			for (unsigned i = 0; i < pack_count; ++i)
				if (dirty[i]) planned += occupied[i];
			if (!planned) return 0;

			auto base = occupied;
			std::size_t incoming = 0;
			for (const auto& [id, entry] : entries)
			{
				if (entry.restored) continue;
				const auto bytes = prefix + entry.words->size() * sizeof(word);
				base[entry.bank] -= bytes;
				incoming += bytes;
			}
			unsigned target = pack_count;
			for (unsigned i = 0; i < pack_count; ++i)
				if (incoming <= capacity[i] - base[i] && (target == pack_count || base[i] < base[target]))
					target = i;
			if (!incoming || target == pack_count) return 0;
			const auto replacement = base[target] + incoming;
			if (replacement >= planned) return 0;

			for (auto& [id, entry] : entries)
				if (!entry.restored) entry.bank = target;
			occupied = base;
			occupied[target] = replacement;
			dirty.fill(false);
			dirty[target] = true;
			report_size();
			return planned - replacement;
		}

		bool pending(unsigned bank)
		{
			std::lock_guard lock(mutex);
			return bank < pack_count && dirty[bank] && occupied[bank] > overhead;
		}

		// Snapshot once, only if new data arrived. A full cache never
		// triggers eviction of a known-good object or another game's pack.
		std::string snapshot(unsigned bank = 0)
		{
			std::string bytes;
			{
				std::lock_guard lock(mutex);
				if (bank >= pack_count || !dirty[bank] || occupied[bank] == overhead) return {};
				bytes.reserve(occupied[bank]);
				bytes.append(magic);
				bytes.append(reinterpret_cast<const char*>(abi.data()), abi.size());
				for (const auto& [id, entry] : entries)
				{
					if (entry.bank != bank) continue;
					const auto& words = *entry.words;
					const word size = static_cast<word>(words.size() * sizeof(word));
					bytes.append(reinterpret_cast<const char*>(id.first.data()), id.first.size());
					bytes.append(reinterpret_cast<const char*>(&id.second), sizeof(word));
					bytes.append(reinterpret_cast<const char*>(&size), sizeof(size));
					bytes.append(reinterpret_cast<const char*>(words.data()), size);
				}
			}
			digest sum{};
			if (!sha256(bytes, sum)) return {};
			bytes.append(reinterpret_cast<const char*>(sum.data()), sum.size());
			return bytes;
		}

	private:
		using key = std::pair<digest, word>;
		const digest abi;
		const hash_fn sha256;
		const unsigned pack_count;
		std::mutex mutex;
		struct record
		{
			std::shared_ptr<const code> words;
			unsigned bank;
			bool restored = false;
		};
		bool additive = true;
		std::map<key, record> entries;
		std::array<std::size_t, max_packs> occupied = []
		{
			std::array<std::size_t, max_packs> sizes{};
			sizes.fill(overhead);
			return sizes;
		}();
		std::array<bool, max_packs> dirty{};

		void report_size() const
		{
			word size = 0;
			for (const auto n : occupied)
				if (n > overhead) size += static_cast<word>(n);
			spirv_bytes.store(size, std::memory_order_relaxed);
		}
	};

	// Implemented alongside the Vulkan shader compiler.
	std::shared_ptr<spirv_cache> begin_spirv_cache(std::string_view title);
	void end_spirv_cache(const std::shared_ptr<spirv_cache>& session);
}
