#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uwp_shader
{
	// The shell sets both before launching the renderer. No game/cache
	// drive, save directory or shader path is used to find these files.
	inline std::string spirv_root, spirv_version;
	inline std::atomic<std::uint32_t> spirv_hits{}, spirv_misses{}, spirv_added{}, spirv_invalid{};

	inline std::string spirv_path(std::string_view root, std::string_view title)
	{
		if (root.empty() || !root.ends_with('/') || title.size() != 9 ||
			title.substr(0, 4).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != title.npos ||
			title.substr(4).find_first_not_of("0123456789") != title.npos) return {};
		return std::string(root) + "spirv-cache/" + std::string(title) + ".bin";
	}

	// Cache only glslang output. Driver modules, Vulkan handles, descriptors
	// and shader bindings are recreated normally. A single private pack is
	// read before preload and replaced after the pipeline threads stop.
	class spirv_cache
	{
	public:
		using word = std::uint32_t;
		using code = std::vector<word>;
		using digest = std::array<std::uint8_t, 32>;
		using hash_fn = bool (*)(std::string_view, digest&);
		static constexpr std::size_t max_file = 8u << 20, max_module = 512u << 10, max_count = 2048;
		static constexpr std::uint64_t max_total = 96u << 20, reserve = 256u << 20;
		static constexpr std::string_view magic = "NSPIRV01";
		static constexpr std::size_t overhead = magic.size() + 2 * sizeof(digest);
		static constexpr std::size_t prefix = sizeof(digest) + 2 * sizeof(word);
		const std::string path;

		spirv_cache(std::string file, digest build, hash_fn hash)
			: path(std::move(file)), abi(build), sha256(hash) {}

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
		bool restore(std::string_view bytes)
		{
			if (bytes.size() <= overhead || bytes.size() > max_file || !bytes.starts_with(magic)) return false;
			digest sum{};
			bytes.remove_suffix(sizeof(sum));
			if (!sha256(bytes, sum) || std::memcmp(bytes.data() + bytes.size(), sum.data(), sizeof(sum))) return false;
			bytes.remove_prefix(magic.size());
			if (std::memcmp(bytes.data(), abi.data(), sizeof(abi))) return true; // Another compiler build, ordinary cold start.
			bytes.remove_prefix(sizeof(abi));
			decltype(entries) fresh;
			const auto payload = bytes.size();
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
				if (!sane(id.second, words) || !fresh.emplace(id, std::move(words)).second) return false;
			}
			entries.swap(fresh);
			occupied = payload + overhead;
			return true;
		}

		// No worker performs I/O. Neither hashing, glslang, nor any driver
		// operation runs under the cache lock. Simultaneous misses may both
		// compile, but only one successful result occupies space in the pack.
		template <typename Compile, typename Create>
		bool resolve(word model, std::string_view source, code& words, Compile compile, Create create)
		{
			key id{};
			id.second = model;
			const bool use = !source.empty() && source.size() <= (1u << 20) && (model == 0 || model == 4) &&
				sha256(source, id.first);
			if (use)
			{
				bool hit = false;
				{
					std::lock_guard lock(mutex);
					if (auto it = entries.find(id); it != entries.end())
					{
						words = it->second;
						hit = true;
					}
				}
				if (hit)
				{
					if (create())
					{
						++spirv_hits;
						return true;
					}
					// Never publish a rejected module. Retry from the original GLSL.
					++spirv_invalid;
					words.clear();
					std::lock_guard lock(mutex);
					if (auto it = entries.find(id); it != entries.end())
					{
						occupied -= prefix + it->second.size() * sizeof(word);
						entries.erase(it);
						dirty = true;
					}
				}
				++spirv_misses;
			}
			if (!compile() || !create()) return false;
			if (use && sane(model, words))
			{
				const auto bytes = prefix + words.size() * sizeof(word);
				std::lock_guard lock(mutex);
				if (bytes <= max_file - occupied && entries.size() < max_count &&
					entries.try_emplace(id, words).second)
				{
					occupied += bytes;
					++spirv_added;
					dirty = true;
				}
			}
			return true;
		}

		// Snapshot once, only if new data arrived. A full cache never
		// triggers eviction of a known-good object or another game's pack.
		std::string snapshot()
		{
			std::string bytes;
			{
				std::lock_guard lock(mutex);
				if (!dirty || entries.empty()) return {};
				bytes.reserve(occupied);
				bytes.append(magic);
				bytes.append(reinterpret_cast<const char*>(abi.data()), abi.size());
				for (const auto& [id, words] : entries)
				{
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
		std::mutex mutex;
		std::map<key, code> entries;
		std::size_t occupied = overhead;
		bool dirty = false;
	};

	// Implemented alongside the Vulkan shader compiler.
	std::shared_ptr<spirv_cache> begin_spirv_cache(std::string_view title);
	void end_spirv_cache(const std::shared_ptr<spirv_cache>& session);
}
