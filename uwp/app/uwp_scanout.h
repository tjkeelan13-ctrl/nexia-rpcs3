#pragma once

#include <atomic>
#include <cstdint>
#include <string_view>

namespace uwp_rsx
{
	// Display buffers are in RSX local memory. GCM main-memory tiling
	// does not describe these rows, even if that option is enabled.
	struct scanout_stats
	{
		using word = std::uint32_t;
		using size = std::uint64_t;
		std::atomic<bool> enabled{};
		std::atomic<word> render{}, cached{}, linear{}, pitch_rejected{}, offset_applied{}, invalid{};
		std::atomic<word> width{}, height{}, pitch{};

		// Enable registered *main-memory* tiles before the per-game
		// configuration is applied. Local display memory stays linear.
		static constexpr bool tiled_default(std::string_view title)
		{
			return title == "BCUS98372";
		}

		void begin(std::string_view title)
		{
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
