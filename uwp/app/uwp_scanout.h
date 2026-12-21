#pragma once

#include <atomic>
#include <cstdint>
#include <string_view>

namespace uwp_rsx
{
	// Only known full releases inherit the graphics default. A display
	// name match is useful for classifying reports, never for overrides.
	inline constexpr bool is_lbp3(std::string_view title)
	{
		constexpr std::string_view ids[] = {"BCUS98362", "NPUA81116", "BCES02068", "NPEA00515",
			"BCJS30095", "NPJA00123"};
		for (auto id : ids) if (title == id) return true;
		return false;
	}

	// Count commands recorded for registered main-memory tiles. The
	// setting alone cannot tell whether any transfers used these paths.
	struct tile_trace
	{
		using word = std::uint32_t;
		static constexpr word active = 32;
		std::atomic<word> flags{}, encodes{}, decodes{};

		void begin(bool enabled)
		{
			flags = 0;
			encodes = decodes = 0;
			if (enabled) flags = active;
		}

		void encode(word rows, bool partial, bool pitch_matches)
		{
			constexpr auto order = std::memory_order_relaxed;
			const word seen = flags.load(order);
			if (!seen) return;
			encodes.fetch_add(1, order);
			const word bits = (rows == 720 ? 1u : 0u) | (partial ? 4u : 0u) | (!pitch_matches ? 8u : 0u);
			if (bits & ~seen) flags.fetch_or(bits, order);
		}

		void decode(word rows, bool unsupported_mipmaps)
		{
			constexpr auto order = std::memory_order_relaxed;
			const word seen = flags.load(order);
			if (!seen) return;
			if (!unsupported_mipmaps) decodes.fetch_add(1, order);
			const word bits = unsupported_mipmaps ? 16u : (rows == 720 ? 2u : 0u);
			if (bits & ~seen) flags.fetch_or(bits, order);
		}

		word counts() const
		{
			const auto limited = [](word n) { return n < 65535u ? n : 65535u; };
			return limited(encodes.load(std::memory_order_relaxed)) |
				(limited(decodes.load(std::memory_order_relaxed)) << 16);
		}
	};

	// Display buffers are in RSX local memory. GCM main-memory tiling
	// does not describe these rows, even if that option is enabled.
	struct scanout_stats
	{
		using word = std::uint32_t;
		using size = std::uint64_t;
		std::atomic<bool> enabled{};
		std::atomic<word> render{}, cached{}, linear{}, pitch_rejected{}, offset_applied{}, invalid{};
		std::atomic<word> width{}, height{}, pitch{};
		tile_trace tiles{};

		// Enable registered *main-memory* tiles before the per-game
		// configuration is applied. Local display memory stays linear.
		static constexpr bool tiled_default(std::string_view title)
		{
			return title == "BCUS98372" || is_lbp3(title);
		}

		void begin(std::string_view title)
		{
			tiles.begin(is_lbp3(title));
			enabled = false;
			render = cached = linear = pitch_rejected = offset_applied = invalid = 0;
			width = height = pitch = 0;
			enabled = title == "BCUS98372";
		}

		bool record(word w, word h, word stride)
		{
			if (!enabled.load(std::memory_order_relaxed)) return false;
			width.store(w, std::memory_order_relaxed);
			height.store(h, std::memory_order_relaxed);
			pitch.store(stride, std::memory_order_relaxed);
			return true;
		}

		// Only replace a known, conflicting *linear* view. The normal
		// invalidate/upload path needs the entire pitch x height range.
		static constexpr bool reject_pitch(word w, word h, word stride, word cached_stride,
			bool swizzled, bool can_upload, word address, word local_base, word local_bytes)
		{
			if (!can_upload || swizzled || !w || h < 2 || !cached_stride || cached_stride == stride ||
				(stride & 3u) || (address & 3u) || size{w} * 4 > stride || address < local_base) return false;
			const size bytes = size{stride} * h;
			return bytes + (address - local_base) <= local_bytes && bytes + address <= (size{1} << 32);
		}

		// Map only the bytes actually written. The final row need not
		// have trailing padding. Check the quotient before multiplying.
		static constexpr size map_bytes(word w, word h, word stride, size offset,
			size row_pitch, size subresource, size allocation)
		{
			const size row = size{w} * 4;
			if (!w || !h || row > stride || row > row_pitch || (stride & 3u) ||
				((row_pitch | offset) & 3u) || offset > allocation) return 0;
			const size remaining = allocation - offset;
			const size limit = remaining < subresource ? remaining : subresource;
			if (row > limit || h - 1 > (limit - row) / row_pitch) return 0;
			return (h - 1) * row_pitch + row;
		}
	};

	inline scanout_stats scanout;
}
