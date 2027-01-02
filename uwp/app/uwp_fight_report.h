#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace uwp_fight_report
{
	using word = std::uint32_t;
	using wide = std::uint64_t;
	using fields = std::array<word, 40>;
	constexpr word marker = 0x400;
	constexpr word narrow(wide n) { return static_cast<word>((std::min<wide>)(n, UINT32_MAX)); }
	constexpr word pair(wide a, wide b)
	{
		return (std::min)(narrow(a), 65535u) | ((std::min)(narrow(b), 65535u) << 16);
	}

	// Keep the authenticated CSV width. An occupied port, a busy row or
	// an oversized payload always wins over this optional measurement.
	// The mask names precisely the zeroes borrowed from the old layout.
	constexpr unsigned column(unsigned bit) { return bit < 108 ? 108 + bit : 221 + bit - 108; }
	constexpr word detail37 = 0x800;
	template<class Row>
	static bool attach_uniforms(Row& row, const std::array<word, 4>& values)
	{
		// Non-fight windows only lend four entirely unused polling words.
		if (!(values[0] || values[2]) || !row[523] || row[523] > 4 ||
			(row[351] & ~0x300u) != (0x4e320000u | row[523]) ||
			row[216] || row[217] || row[218] || row[219]) return false;
		unsigned bytes = 80;
		for (word v : row)
		{
			bytes += 2;
			while (v >= 10) { v /= 10; ++bytes; }
		}
		if (bytes + 36 > 4096) return false;
		row[351] |= detail37;
		std::copy(values.begin(), values.end(), row.begin() + 216);
		return true;
	}

	template<class Row, std::size_t N>
	static bool pack(Row& row, const std::array<word, N>& values)
	{
		if ((row[351] & ~0x100u) != 0x4e320005u && (row[351] & ~0x100u) != 0x4e320006u) return false;
		if (row[216] || row[217] || row[218] || row[219]) return false;
		std::array<word, 4> used{};
		unsigned found = 0;
		for (unsigned i = 0; i < 128 && found < values.size(); ++i)
		{
			if (row[column(i)]) continue;
			used[i / 32] |= 1u << (i % 32);
			++found;
		}
		if (found != values.size()) return false;
		// Preserve room for the full row and version envelope even for
		// anomalously large counters. No allocation on the frame thread.
		const auto digits = [](word v)
		{
			unsigned n = 1;
			while (v >= 10) { v /= 10; ++n; }
			return n;
		};
		unsigned bytes = 80;
		for (word v : row) bytes += digits(v) + 1;
		for (word v : used) bytes += digits(v) - 1;
		for (word v : values) bytes += digits(v) - 1;
		if (bytes > 4096) return false;
		row[351] |= marker | (N > 40 ? detail37 : 0u);
		std::copy(used.begin(), used.end(), row.begin() + 216);
		unsigned n = 0;
		for (unsigned i = 0; i < 128; ++i)
			if (used[i / 32] & (1u << (i % 32))) row[column(i)] = values[n++];
		return true;
	}

	template<class Row>
	static bool attach(Row& row, const fields& base, const std::array<word, 4>& uniforms = {},
		const std::array<word, 3>& picture = {})
	{
		if (uniforms[0] || uniforms[2] || picture[0] || picture[1])
		{
			std::array<word, 47> extra{};
			std::copy(base.begin(), base.end(), extra.begin());
			std::copy(uniforms.begin(), uniforms.end(), extra.begin() + 40);
			std::copy(picture.begin(), picture.end(), extra.begin() + 44);
			if (pack(row, extra)) return true;
		}
		return pack(row, base);
	}

	// Producer stage times overlap other queues. These are correlations,
	// never additive estimates of lost frame time. Discard no-draw loading
	// intervals only here. The underlying timeline still includes them.
	struct timings
	{
		word frames{}, over{}, slow{}, over20{}, over25{}, over33{}, over50{}, peak_skips{};
		word holes{}, audio{}, fences{}, setup{}, fifo{}, sync{}, shaders{}, spu{}, io{}, upload{};
		word armed{}, sent{}, sent_slow{};
		wide duration{}, excess{}, fence_total{}, sent_fence{}, sent_time{};
		wide setup_total{}, texture_total{}, draw_total{}, vertex_total{};
		word worst{}, peak_draws{};

		template<class Counters>
		void add(wide us, wide fence, wide feed, wide semaphore, const Counters& a, const Counters& b)
		{
			const auto& g = b.rsx.graphics;
			if (!g.geometry_draws && !g.skipped_draws) return;
			++frames;
			duration += us;
			fence_total += fence;
			over += us > 16'667;
			if (us > 16'667) excess += us - 16'667;
			over20 += us > 20'000;
			over25 += us > 25'000;
			over33 += us > 33'333;
			over50 += us > 50'000;
			peak_skips = (std::max)(peak_skips, g.skipped_draws);
			if (us > worst)
			{
				worst = narrow(us);
				peak_draws = g.geometry_draws;
			}
			armed += g.feedback_armed;
			if (g.feedback_sent)
			{
				++sent;
				sent_fence += fence;
				sent_time += us;
				sent_slow += us > 18'000;
			}
			setup_total += g.setup_us;
			vertex_total += g.vertex_us;
			texture_total += g.texture_us;
			draw_total += g.draw_us;
			if (us <= 18'000) return;
			++slow;
			holes += g.skipped_draws != 0;
			audio += b.missing > a.missing || b.interrupted > a.interrupted;
			fences += fence >= 3'000;
			setup += g.setup_us >= 4'000;
			fifo += feed >= 4'000;
			sync += semaphore >= 4'000;
			shaders += g.pipeline_requests || b.loading.gfx_queue;
			spu += b.loading.spu_queue || b.loading.spu_active;
			io += b.rsx.detail.longest_read >= 4'000;
			upload += g.host_upload_bytes >= (256u << 10);
		}

		fields collect(const std::array<word, 8>& links, const std::array<word, 8>& materials,
			const std::array<word, 4>& disc) const
		{
			fields result{pair(frames, over), pair(slow, over20), pair(over25, over33), pair(over50, peak_skips),
				narrow(duration), narrow(excess), pair(holes, audio), pair(fences, setup), pair(fifo, sync),
				pair(shaders, spu), pair(io, upload), pair(armed, sent), narrow(fence_total), narrow(sent_fence),
				narrow(sent_time), pair(sent_slow, peak_draws), worst, narrow(setup_total), narrow(texture_total),
				pair(vertex_total / 1000, draw_total / 1000)};
			std::copy(links.begin(), links.end(), result.begin() + 20);
			std::copy(materials.begin(), materials.end(), result.begin() + 28);
			std::copy(disc.begin(), disc.end(), result.begin() + 36);
			return result;
		}
	};
}
