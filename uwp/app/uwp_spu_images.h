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
#include <vector>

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
	// Last recognized recipe, including skipped images. Only Fast means it ran.
	inline std::atomic<unsigned> variant{0};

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

	inline void record(result state, unsigned recipe = 0)
	{
		if (state == result::absent) return;
		if (recipe) variant.store(recipe, std::memory_order_relaxed);
		auto prior = result::absent;
		if (!current.compare_exchange_strong(prior, state) && prior != state)
			current = result::mixed;
	}

	// Whatcookie, RPCS3 community patches, SPU_MLAA_09 v1.5.
	// https://github.com/DestinationHome/Destination-Home-Online/blob/801bceb6cb6bd1365ef3a0d9032a513cef37811c/RPCS3/Patches/patch.yml#L9172-L9181
	// This specific library is embedded in early LBP2. Match the complete
	// pre-patch SPU program digest, never a disc name or version string.
	inline constexpr std::string_view mlaa_hash = "SPU-a129a01a270246c85df18eee0e959ef4263b6510";

	// Whatcookie v1.5, SPU_MLAA_08 and SPU_MLAA_10. The latter is shared
	// with LBP3. Limit the new automatic choices to LBP2 Special Edition.
	// https://github.com/DestinationHome/Destination-Home-Online/blob/801bceb6cb6bd1365ef3a0d9032a513cef37811c/RPCS3/Patches/patch.yml#L8911-L8921
	// https://github.com/DestinationHome/Destination-Home-Online/blob/801bceb6cb6bd1365ef3a0d9032a513cef37811c/RPCS3/Patches/patch.yml#L9161-L9192
	struct mlaa_recipe
	{
		std::string_view hash;
		unsigned number;
		std::uint32_t first, second; // SPU virtual addresses, in patch order
		std::uint8_t reg1, reg2;
	};
	inline constexpr std::array<mlaa_recipe, 2> alternates{{
		{"SPU-976d2128f08c362731413b75c934101b76c3d73b", 8, 0x36d4, 0x33d0, 29, 5},
		{"SPU-702d0205a89d445d15dc0f96548546c4e2e7a59f", 10, 0x36bc, 0x33c0, 28, 5}
	}};

	inline constexpr const mlaa_recipe* alternate_for(std::string_view hash, std::string_view serial)
	{
		if (serial == "BCUS98372")
			for (const auto& recipe : alternates)
				if (hash == recipe.hash) return &recipe;
		return nullptr;
	}

	// Both ordinary and serial-prefixed patch keys address the same program.
	inline constexpr bool managed_key(std::string_view name, std::string_view serial,
		std::string_view description = {}, bool enabled = false)
	{
		if (!serial.empty() && name.size() == serial.size() + 1 + mlaa_hash.size() &&
			name.starts_with(serial) && name[serial.size()] == '-')
			name.remove_prefix(serial.size() + 1);
		if (name == mlaa_hash) return true;
		// Existing external choices and unrelated patches remain accessible.
		return !enabled && alternate_for(name, serial) &&
			(description.empty() || description.starts_with("Disable SPU MLAA - LittleBigPlanet 2"));
	}

	// Big-endian SPU il rN, 0.
	inline void write_zero(std::span<std::uint8_t> code, std::size_t i, std::uint8_t reg)
	{
		code[i] = 0x40;
		code[i + 1] = 0x80;
		code[i + 2] = 0;
		code[i + 3] = reg;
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
		static_assert(0x3430 >= start && 0x3744 + 4 <= start + length);
		write_zero(code, 0x3744 - start, 30);
		write_zero(code, 0x3430 - start, 6);
		return result::fast;
	}

	// The loader hashes SPU bytes and virtual addresses, but file offsets
	// and flags are not part of that digest. Resolve both words against the
	// parsed ELF32 instead of borrowing the file layout of recipe 09.
	template <typename Object>
	result apply_alternate(std::string_view hash, std::string_view serial, std::span<std::uint8_t> image,
		const Object& obj, bool restoring, std::vector<std::uint32_t>& applied)
	{
		const auto* recipe = alternate_for(hash, serial);
		if (!recipe) return result::absent;
		if (restoring) return result::restored;
		if (!applied.empty()) return result::rejected; // An external patch already owns this program.

		const auto& h = obj.header;
		const std::uint64_t ph_end = std::uint64_t(h.e_phoff) + std::uint64_t(h.e_phentsize) * h.e_phnum;
		const std::uint64_t sh_end = std::uint64_t(h.e_shoff) + std::uint64_t(h.e_shentsize) * h.e_shnum;
		if (h.e_phnum != obj.progs.size() || ph_end > image.size() || sh_end > image.size())
			return result::rejected;

		const auto lo = recipe->second;
		const auto hi = recipe->first + 4;
		constexpr std::uint32_t ls_size = 256 * 1024;
		std::uint64_t begin = 0;
		for (const auto& prog : obj.progs)
		{
			if (prog.p_type != 1u) continue;
			const std::uint32_t base = prog.p_vaddr, file = prog.p_offset;
			const std::uint32_t bytes = prog.p_filesz, size = prog.p_memsz;
			if (base > ls_size || size > ls_size - base || bytes > size ||
				(bytes && std::uint64_t(file) + bytes > image.size()))
				return result::rejected;
			if (!size || base >= hi || base + size <= lo) continue;
			// One executable PT_LOAD must own the entire instruction span.
			// An overlap, a partial word or an address in zero-fill is unsafe.
			if (begin || !(prog.p_flags & 1u) || ((base | file) & 3u) || base > lo || base + bytes < hi)
				return result::rejected;
			begin = std::uint64_t(file) + (lo - base);
			if (begin < h.e_ehsize || begin < ph_end ||
				(h.e_shnum && begin < sh_end && begin + (hi - lo) > h.e_shoff))
				return result::rejected;
		}
		if (!begin) return result::rejected;

		// Reject aliases of the code bytes through another file segment.
		unsigned owners = 0;
		for (const auto& prog : obj.progs)
			if (prog.p_filesz && prog.p_offset < begin + (hi - lo) &&
				std::uint64_t(prog.p_offset) + prog.p_filesz > begin)
				++owners;
		if (owners != 1) return result::rejected;

		applied.push_back(recipe->first);
		applied.push_back(recipe->second);
		write_zero(image, begin + (recipe->first - lo), recipe->reg1);
		write_zero(image, begin, recipe->reg2);
		return result::fast;
	}
}
