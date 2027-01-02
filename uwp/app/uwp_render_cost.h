#pragma once

#include <array>
#include <cstdint>

namespace uwp_render_cost
{
	using word = std::uint32_t;
	using wide = std::uint64_t;

	// Accumulate on the delivery thread alongside the other per-frame
	// stage measures. A quiet window and a new session both start at zero.
	struct counters
	{
		word texture_bind_us{}, delayed{}, leads{}, entry_leads{};

		void record(word upload, wide bind_us, bool late, bool lead, bool at_entry)
		{
			if (upload >= (3u << 20))
			{
				const auto remaining = UINT32_MAX - texture_bind_us;
				texture_bind_us += bind_us < remaining ? static_cast<word>(bind_us) : remaining;
			}
			if (late && delayed < 1023) ++delayed;
			if (lead && leads < 1023) ++leads;
			if (lead && at_entry && entry_leads < 1023) ++entry_leads;
		}

		std::array<word, 2> read() const
		{
			return {texture_bind_us, delayed | (leads << 10) | (entry_leads << 20)};
		}
	};
}
