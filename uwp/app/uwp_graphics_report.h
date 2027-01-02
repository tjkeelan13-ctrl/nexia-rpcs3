#pragma once

#include "uwp_rsx_inputs.h"
#include "uwp_scanout.h"
#include "uwp_spu_images.h"

namespace uwp_rsx
{
	// Compare each window with the most recent completed one. Early
	// successes must not conceal a later stop during active SPU reads.
	template <class Row>
	void check_input_progress(Row& row, const Row& previous)
	{
		if (!(row[288] & 1u)) return;
		if (!row[303] && row[1] >= 500 && row[73] >= 50000) row[306] |= 1u;
		if (row[256] != previous[256] || row[288] != previous[288]) return;
		for (unsigned i : {289u, 294u})
		{
			const auto advanced = [&](unsigned col, unsigned amount)
			{
				return row[col] >= previous[col] && row[col] - previous[col] >= amount;
			};
			if (advanced(i, 60) && !advanced(i+1, 1)) row[306] |= 2u;
			if (advanced(i+1, 60) && !advanced(i+2, 1)) row[306] |= 4u;
			if (advanced(i+2, 32) && !advanced(i+4, 1)) row[306] |= 8u;
		}
	}

	// Numeric, session-cumulative measurements. Snapshot only at report
	// boundaries. No addresses, images, title identifiers or guest data.
	// Avoid reading any non-atomic fields while the renderer is active.
	template <typename Row>
	void report_graphics(Row& row, const input_trace& trace, const scanout_stats& output)
	{
		constexpr auto order = std::memory_order_relaxed;
		using word = input_trace::word;
		const word profile = trace.profile.load(order);
		row[288] = profile;
		if (profile & 1u)
		{
			// Stable publication order, even if alternating surfaces overtake
			// one another by one frame. Extra targets remain visible as a count.
			unsigned count = 0;
			for (const auto& t : trace.targets)
			{
				const word binds = t.candidates.load(order);
				if (!binds) continue;
				if (++count > 2) continue;
				const unsigned i = 289 + (count - 1) * 5;
				row[i] = binds;
				row[i + 1] = t.protected_binds.load(order);
				row[i + 2] = t.spu_faults.load(order);
				row[i + 3] = t.queued.load(order);
				row[i + 4] = t.flushed.load(order);
			}
			row[299] = count;
			row[300] = trace.mapped_high.load(order);
			row[301] = trace.renewals.load(order);
			row[302] = trace.missed.load(order);
			row[303] = trace.near_matches.load(order);
			row[304] = trace.alternate_formats.load(order);
			row[305] = trace.retagged.load(order);
			// These are investigation flags, never a visual pass/fail test.
			// Wait for sustained use before flagging an inactive path. An
			// outstanding speculative copy at the last frame is expected.
			word flags = trace.overflow.load(order) ? 32u : 0u;
			if (row[303] >= 120 && count < 2) flags |= 1u;
			for (unsigned i : {289u, 294u})
			{
				if (row[i] < 60) continue;
				if (!row[i+1]) flags |= 2u;
				if (row[i+1] >= 60 && !row[i+2]) flags |= 4u;
				if (row[i+2] >= 32 && !row[i+4]) flags |= 8u;
			}
			if (row[302]) flags |= 16u;
			row[306] = flags;
		}
		if (profile & 2u)
		{
			row[307] = output.render.load(order);
			row[308] = output.cached.load(order);
			row[309] = output.linear.load(order);
			row[310] = output.pitch_rejected.load(order);
			row[311] = output.offset_applied.load(order);
			row[312] = output.invalid.load(order);
			row[313] = output.width.load(order);
			row[314] = output.height.load(order);
			row[315] = output.pitch.load(order);
		}
		// LBP3 has neither the LBP1 buffer trace nor the LBP2 scanout
		// profile. Keep the intervening audio and timing columns intact.
		if (const auto flags = output.tiles.flags.load(order); !(profile & 3u) && (flags & tile_trace::active))
		{
			row[306] = flags;
			row[315] = output.tiles.counts();
		}
		row[316] = static_cast<word>(uwp_spu_images::current.load(order)) |
			(uwp_spu_images::variant.load(order) << 8);
	}
}
