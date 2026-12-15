#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>

// Only the loader and the patch menu use this index. Nothing on the SPU
// execution path needs a lock, a hash calculation or a filesystem lookup.
namespace uwp_spu_images
{
	using key = std::pair<std::string, std::string>; // serial and installed game version
	using hashes = std::set<std::string>;
	class catalog
	{
		std::mutex mutex;
		std::map<key, hashes> seen;

	public:
		void begin(const key& game)
		{
			std::lock_guard guard(mutex);
			seen.erase(game);
		}

		void observe(const key& game, const std::string& hash)
		{
			if (game.first.empty() || hash.size() != 44 || !hash.starts_with("SPU-") ||
				hash.find_first_not_of("0123456789abcdef", 4) != std::string::npos)
				return;
			std::lock_guard guard(mutex);
			if (seen.size() >= 128 && !seen.contains(game))
				return;
			auto& entries = seen[game];
			if (entries.size() < 1024)
				entries.insert(hash);
		}

		hashes snapshot(const key& game)
		{
			std::lock_guard guard(mutex);
			const auto it = seen.find(game);
			return it == seen.end() ? hashes{} : it->second;
		}
	};
	inline catalog discovered;

	enum class result : unsigned { absent, fast, restored, rejected, mixed };
	inline std::atomic<result> current{result::absent};

	inline const char* label(result state)
	{
		switch (state)
		{
		case result::fast: return "Fast";
		case result::restored: return "Restored";
		case result::rejected: return "Skipped";
		case result::mixed: return "Mixed";
		default: return "";
		}
	}

	inline void record(result state)
	{
		if (state == result::absent) return;
		auto prior = result::absent;
		if (!current.compare_exchange_strong(prior, state) && prior != state)
			current = result::mixed;
	}

	// Whatcookie, RPCS3 community patches, SPU_MLAA_09 v1.5.
	// https://github.com/DestinationHome/Destination-Home-Online/blob/801bceb6cb6bd1365ef3a0d9032a513cef37811c/RPCS3/Patches/patch.yml#L9172-L9181
	// This specific library is embedded in early LBP2. Match the complete
	// pre-patch SPU program digest, never a disc name or version string.
	inline constexpr std::string_view mlaa_hash = "SPU-a129a01a270246c85df18eee0e959ef4263b6510";

	// Both ordinary and serial-prefixed patch keys address this one program.
	// Do not expose a second switch that competes with the built-in path.
	inline constexpr bool managed_key(std::string_view name, std::string_view serial)
	{
		return name == mlaa_hash || (!serial.empty() && name.size() == serial.size() + 1 + mlaa_hash.size() &&
			name.starts_with(serial) && name[serial.size()] == '-' && name.ends_with(mlaa_hash));
	}

	template <typename Programs>
	result apply(std::string_view hash, std::span<std::uint8_t> image, const Programs& programs, bool restoring)
	{
		if (hash != mlaa_hash) return result::absent;
		if (restoring) return result::restored;

		// The digest covers the loaded data and addresses, not file offsets.
		// Require both instructions in the exact observed file-backed LOAD
		// segment before touching either. Never write to the input file.
		constexpr std::uint32_t start = 0x3000, offset = 0x100, length = 0x8aa0;
		if (image.size() < offset + length) return result::rejected;
		unsigned matches = 0;
		for (const auto& prog : programs)
		{
			if (prog.p_type == 1u && prog.p_vaddr == start && prog.p_memsz == length &&
				prog.p_filesz == length && prog.p_offset == offset)
				++matches;
		}
		if (matches != 1) return result::rejected;

		const auto code = image.subspan(offset, length);
		const auto write = [&](std::uint32_t address, std::uint8_t reg)
		{
			const auto i = address - start;
			// Big-endian SPU il rN, 0.
			code[i] = 0x40;
			code[i + 1] = 0x80;
			code[i + 2] = 0;
			code[i + 3] = reg;
		};
		static_assert(0x3430 >= start && 0x3744 + 4 <= start + length);
		write(0x3744, 30);
		write(0x3430, 6);
		return result::fast;
	}
}
