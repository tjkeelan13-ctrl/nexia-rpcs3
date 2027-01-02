#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>

// Host-only FIFO safeguards. No guest words, offsets or addresses leave
// the renderer, even after an unrecoverable desynchronization.
namespace uwp_fifo
{
	using word = std::uint32_t;
	enum class cause : word
	{
		method = 1, header_mapping, malformed_control, first_argument,
		later_argument, nested_call, unmatched_return
	};

	// A single writer (the RSX puller) resets with the launch, independently
	// of pairing. The watchdog may concurrently read the terminal observation.
	struct history
	{
		std::atomic<word> summary{};
		static constexpr word terminal = 1u << 31;
		static constexpr word tag = 0x46333801u;

		bool ordered(unsigned title, bool explicit_order) const
		{
			return explicit_order || title == 1 || summary.load(std::memory_order_relaxed) != 0;
		}

		void record(cause reason, bool ordered_read, bool inside, bool at_restore, bool stopped)
		{
			// First and latest reason, all categories, cumulative attempts
			// (saturating), and the conditions of the latest recovery.
			const auto old = summary.load(std::memory_order_relaxed);
			const auto code = static_cast<word>(reason);
			const auto first = old ? old & 15u : code;
			const auto seen = (old & 0x7f00u) | (1u << (code + 7));
			const auto n = (old >> 16) & 255u;
			summary.store(first | (code << 4) | seen | ((n + (n < 255)) << 16) |
				(word(ordered_read) << 24) | (word(inside) << 25) | (word(at_restore) << 26) |
				(stopped ? terminal : 0u), std::memory_order_release);
		}

		template<class Sites>
		void annotate(Sites& s) const
		{
			const auto flags = summary.load(std::memory_order_acquire);
			if (!(flags & terminal) || (s[16] >> 4) || s[20] || s[23] || s[24] || s[26]) return;
			s[23] = tag;
			s[24] = flags;
		}
	};
	inline history faults;

	// A command handler may have already reset GET to the next header.
	// Only an argument still needs its trailing increment.
	constexpr word finish_packet(word position, word next_header)
	{
		return position == next_header ? position : position + 4u;
	}

	// Compare only bytes before PUT in the final reservation. The game
	// remains free to write the unpublished suffix of the same cache line.
	inline bool same_prefix(const void* copy, const void* live, word bytes)
	{
		return bytes && bytes <= 128 && !(bytes & 3u) && !std::memcmp(copy, live, bytes);
	}
}
