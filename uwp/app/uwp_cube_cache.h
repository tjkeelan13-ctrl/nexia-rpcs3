#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>

namespace uwp_cube_cache
{
	using word = std::uint32_t;
	using sample = std::array<word, 2>;
	inline std::atomic<word> adjusted{}, aliases{};

	// An address can have several live layouts. Retain only the first
	// section at a base, never a view or its contents. The storage owner
	// invalidates the slot whenever a range joins or leaves that address.
	// All section access remains inside the ordinary texture cache lock.
	template<typename Section>
	class material_index
	{
		static constexpr word capacity = 2048;
		// Two frequently alternating materials can map to one slot.
		// Keep the previous occupant alongside the most recent one.
		// Both pointers are advisory, even under a shared cache lock.
		struct slot
		{
			std::atomic<Section*> recent{}, previous{};
			void clear()
			{
				recent.store(nullptr, std::memory_order_relaxed);
				previous.store(nullptr, std::memory_order_relaxed);
			}
		};
		std::array<slot, capacity> entries{};

		static constexpr word bucket(word base)
		{
			return ((base >> 6) * 2654435761u) >> 21;
		}

	public:
		void invalidate(word address)
		{
			entries[bucket(address)].clear();
		}

		void clear()
		{
			for (auto& entry : entries) entry.clear();
		}

		template<typename Block, typename Accept>
		Section* lookup(Block& block, word address, Accept accept, bool& hit)
		{
			auto& entry = entries[bucket(address)];
			const auto matches = [address](Section* item)
			{
				return item && item->valid_range() && item->get_section_base() == address;
			};
			auto* const recent = entry.recent.load(std::memory_order_relaxed);
			auto* prior = recent;
			if (!matches(prior))
			{
				prior = entry.previous.load(std::memory_order_relaxed);
				if (!matches(prior)) prior = nullptr;
			}
			hit = prior && accept(*prior);
			if (hit) return prior;

			// A dirty or incompatible first section can hide another
			// eligible view. Keep normal scan order on every such lookup.
			bool first = !prior;
			for (auto& item : block)
			{
				if (!item.valid_range() || item.get_section_base() != address) continue;
				if (first)
				{
					entry.previous.store(recent, std::memory_order_relaxed);
					entry.recent.store(&item, std::memory_order_relaxed);
					first = false;
				}
				if (&item != prior && accept(item)) return &item;
			}
			return nullptr;
		}
	};

	// The sampler clamps the LOD to the requested chain. A longer
	// compatible chain is fine, but a shorter one loses distant detail.
	template<class Section, class Attr>
	bool material_compatible(const Section& section, const Attr& attr, bool same_type)
	{
		return same_type && section.get_mipmaps() >= attr.mipmaps &&
			section.is_swizzled() == attr.swizzled && section.get_rsx_pitch() == attr.pitch;
	}

	// Halving an already rounded BC block count can miss the last row or
	// column of a smaller level. For example, 10 texels become 5, which
	// takes two blocks rather than half of three. Protect the complete
	// uploaded chain, including the tail that a later guest write may hit.
	template<class Layouts, class Readable>
	word material_span(const Layouts& parts, word levels, word base, word estimate, Readable readable)
	{
		if (levels < 2 || levels > 16 || parts.size() != levels) return estimate;
		const auto start = reinterpret_cast<std::uintptr_t>(parts.front().data.raw().first);
		if (!start) return 0;
		word bytes = 0;
		for (word i = 0; i < levels; ++i)
		{
			const auto& part = parts[i];
			const auto [ptr, length] = part.data.raw();
			if (part.layer || part.level != i || part.depth != 1 || part.border) return estimate;
			if (!length || length > UINT32_MAX - bytes || start > UINTPTR_MAX - bytes ||
				reinterpret_cast<std::uintptr_t>(ptr) != start + bytes) return 0;
			bytes += static_cast<word>(length);
		}
		if ((std::max)(bytes, estimate) - 1 > UINT32_MAX - base) return 0;
		if (bytes <= estimate) return estimate;
		return readable(base + estimate, bytes - estimate) ? bytes : 0;
	}

	// Native BC1/2/3 use the guest block bytes directly. Accept only
	// complete, tightly packed, contiguous 2D levels in ascending order.
	template<class Layouts>
	word mip_bytes(const Layouts& parts, word block, word levels)
	{
		if ((block != 8 && block != 16) || parts.size() < 2 || parts.size() > 16 || parts.size() > levels)
			return 0;
		const auto start = reinterpret_cast<std::uintptr_t>(parts.front().data.raw().first);
		if (!start || start > UINTPTR_MAX - (4u << 20)) return 0;
		word total = 0, level = 0;
		word w = parts.front().width_in_texel, h = parts.front().height_in_texel;
		if (!w || !h || w > 16384 || h > 16384) return 0;
		for (const auto& part : parts)
		{
			const auto [ptr, length] = part.data.raw();
			const word cols = (w + 3) / 4, rows = (h + 3) / 4;
			const word bytes = cols * rows * block;
			if (part.layer || part.level != level || part.border || part.depth != 1 ||
				part.width_in_texel != w || part.height_in_texel != h ||
				part.width_in_block != cols || part.height_in_block != rows || part.pitch_in_block != cols ||
				bytes > (4u << 20) - total || bytes != length ||
				reinterpret_cast<std::uintptr_t>(ptr) != start + total) return 0;
			total += bytes;
			if (++level < parts.size() && w == 1 && h == 1) return 0;
			w = (std::max)(w / 2, 1u);
			h = (std::max)(h / 2, 1u);
		}
		return total;
	}

	struct streaming_stats
	{
		using wide = std::uint64_t;
		std::atomic<wide> probes{}, staged{}, bytes{}, preparation{}, transfer{};
		std::atomic<word> misses{}, peak_us{}, levels{};

		void upload(wide before, wide during, wide after)
		{
			if (during < before || after < during) return;
			preparation.fetch_add(during - before, std::memory_order_relaxed);
			transfer.fetch_add(after - during, std::memory_order_relaxed);
			misses.fetch_add(1, std::memory_order_relaxed);
			const auto cost = static_cast<word>((std::min)(after - before, wide{UINT32_MAX}));
			auto prior = peak_us.load(std::memory_order_relaxed);
			while (prior < cost && !peak_us.compare_exchange_weak(prior, cost, std::memory_order_relaxed)) {}
		}

		std::array<word, 6> read(bool consume)
		{
			const auto get = [consume](auto& n)
			{
				return consume ? n.exchange(0, std::memory_order_relaxed) : n.load(std::memory_order_relaxed);
			};
			const auto halves = [](wide lo, wide hi)
			{
				return static_cast<word>((std::min)(lo, wide{65535}) | ((std::min)(hi, wide{65535}) << 16));
			};
			const auto n = get(probes), s = get(staged);
			return {static_cast<word>(n), static_cast<word>(n >> 32), halves(static_cast<word>(s), s >> 32),
				halves(get(bytes) >> 14, get(levels)), halves(get(preparation) / 1000, get(transfer) / 1000),
				halves(get(misses), get(peak_us) / 1000)};
		}
	};
	inline streaming_stats streaming;

	inline sample read()
	{
		return {adjusted.load(std::memory_order_relaxed), aliases.load(std::memory_order_relaxed)};
	}

	// Layout generation includes cross-face alignment, block rounding and
	// borders. A sum of the pixel counts alone can omit the end of face 5.
	// Use the final supplied byte, never the padding after the last face.
	template<class Layouts, class Readable>
	word upload_span(const Layouts& parts, word levels, word base, word estimate, Readable readable)
	{
		if (!levels || levels > 16 || parts.size() != 6 * levels) return 0;
		const auto& first = parts.front();
		const auto& last = parts.back();
		if (first.layer || first.level || last.layer != 5 || last.level != levels - 1) return 0;
		const auto begin = reinterpret_cast<std::uintptr_t>(first.data.raw().first);
		const auto [tail, length] = last.data.raw();
		const auto end = reinterpret_cast<std::uintptr_t>(tail);
		if (!begin || end < begin || !length || length > UINT32_MAX || end - begin > UINT32_MAX - length) return 0;
		const auto bytes = static_cast<word>(end - begin + length);
		if (bytes - 1 > UINT32_MAX - base) return 0;
		if (bytes > estimate && !readable(base + estimate, bytes - estimate)) return 0;
		if (bytes != estimate) adjusted.fetch_add(1, std::memory_order_relaxed);
		return bytes;
	}

	// Matching only the dimensions and format allows a 3D texture of
	// depth six, or a cube with a different per-face mip stride, to hit.
	template<class Section, class Attr>
	bool compatible(const Section& section, const Attr& attr, bool want_cube, bool have_cube)
	{
		if (!want_cube && !have_cube) return true;
		if (have_cube == want_cube && section.get_mipmaps() == attr.mipmaps &&
			section.is_swizzled() == attr.swizzled && section.get_rsx_pitch() == attr.pitch)
			return true;
		aliases.fetch_add(1, std::memory_order_relaxed);
		return false;
	}

	// Reconstructed faces can share an address and dimensions but have
	// different contributors. Compare identities only, never dereference
	// a source carried by an older snapshot.
	template<class Desc>
	bool same_faces(const Desc& a, const Desc& b)
	{
		if (a.external_handle != b.external_handle || a.force_bg_load != b.force_bg_load ||
			a.pitch != b.pitch || a.slice_h != b.slice_h || a.swizzled != b.swizzled ||
			a.sections_to_copy.size() != b.sections_to_copy.size()) return false;
		for (unsigned i = 0; i < a.sections_to_copy.size(); ++i)
		{
			const auto& x = a.sections_to_copy[i];
			const auto& y = b.sections_to_copy[i];
			if (x.src != y.src || x.xform != y.xform || x.base_addr != y.base_addr || x.level != y.level ||
				x.src_x != y.src_x || x.src_y != y.src_y || x.src_w != y.src_w || x.src_h != y.src_h ||
				x.dst_x != y.dst_x || x.dst_y != y.dst_y || x.dst_z != y.dst_z || x.dst_w != y.dst_w || x.dst_h != y.dst_h)
				return false;
		}
		return true;
	}
}
