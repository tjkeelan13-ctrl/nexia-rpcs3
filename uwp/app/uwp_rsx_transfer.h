#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string_view>
#include "uwp_compile_work.h"
#include "uwp_spu_defaults.h"

namespace uwp_rsx
{
	// The 16 MiB transform ring is larger than a Dozen uniform descriptor.
	// Use the same window and byte offset convention for all subdraws.
	template<typename Heap, typename Descriptor, typename Offset>
	void select_transform_window(Heap& heap, Descriptor& descriptor, Offset& offset,
		std::uint64_t bytes, std::uint64_t limit)
	{
		descriptor = heap.template window<16>(offset, bytes, limit);
		offset -= descriptor.offset;
	}

	// Keep the ordinary single-write path. Later writes can be disjoint or
	// overlap, so remember precisely which other vec4s need copying.
	template<typename Config>
	void record_transform_write(Config& state, unsigned first, unsigned count)
	{
		const auto capacity = static_cast<unsigned>(state.additional_constants.size());
		if (!count || first >= capacity) return;
		if (count > capacity - first) count = capacity - first;
		if (!state.transform_constants_data_changed)
		{
			state.transform_constants_data_changed = true;
			state.patch_load_offset = first;
			state.patch_load_count = count;
			return;
		}

		for (unsigned i = 0; i < count; ++i)
			state.additional_constants[first + i] = true;
	}

	template<typename Config, typename Ids, typename Copy>
	void visit_transform_writes(const Config& state, unsigned slots, const Ids& ids, Copy copy)
	{
		for (unsigned i = 0; i < slots; ++i)
		{
			const unsigned reg = ids.empty() ? i : ids[i];
			if (reg >= state.additional_constants.size()) continue;
			if ((reg >= state.patch_load_offset && reg - state.patch_load_offset < state.patch_load_count) ||
				state.additional_constants[reg])
			{
				copy(i, reg);
			}
		}
	}

	// The watchdog samples presence only. Never acquire a driver or queue
	// lock to find out which thread is active during a frame gap.
	inline std::atomic<unsigned> dma_waits{}, readback_waits{}, queue_submits{}, shell_copies{}, shell_presents{};
	inline unsigned active_waits()
	{
		return (dma_waits.load(std::memory_order_relaxed) ? 1u : 0u) |
			(queue_submits.load(std::memory_order_relaxed) ? 2u : 0u) |
			(readback_waits.load(std::memory_order_relaxed) ? 4u : 0u) |
			(shell_copies.load(std::memory_order_relaxed) ? 8u : 0u) |
			(shell_presents.load(std::memory_order_relaxed) ? 16u : 0u);
	}
	struct activity
	{
		std::atomic<unsigned>& counter;
		explicit activity(std::atomic<unsigned>& value) : counter(value) { counter.fetch_add(1, std::memory_order_relaxed); }
		activity(const activity&) = delete;
		~activity() { counter.fetch_sub(1, std::memory_order_relaxed); }
	};

	// A8 and the X8 variants can share the same Vulkan allocation. A change of
	// alpha source affects sampled views only. Keep the rendered pixels intact.
	template<typename Surface, typename Format, typename Lookup>
	bool rebind_color_alias(Surface& surface, Format format, Lookup lookup)
	{
		if (surface.samples() != 1 || surface.get_surface_color_format() == format)
			return false;
		const auto [storage, components] = lookup(format);
		if (surface.info.format != storage || surface.native_component_map.a == components.a)
			return false;
		surface.set_format(format);
		surface.set_native_component_layout(components);
		return true;
	}

	// Include units unused by the current shader. Their cached view can still
	// refer to the old layout when a later shader uses the same texture slot.
	template<typename Slots>
	std::uint32_t color_alias_units(const Slots& slots, std::uint32_t address)
	{
		std::uint32_t mask = 0;
		for (std::uint32_t i = 0; i < slots.size(); ++i)
			if (slots[i] && slots[i]->ref_address == address)
				mask |= 1u << i;
		return mask;
	}

	// Set by the shell before boot. Each texture cache takes its own snapshot.
	inline bool lbp1_glass = false;

	// A short run of quads may be rewritten at the same address with the
	// first screen position unchanged. The weak cache checks only that
	// first eight-byte word, which does not cover later vertices or UVs.
	struct hud_streams
	{
		static constexpr unsigned max_bytes = 16 * 1024;
		bool enabled{}, candidate{}, queue_only{}, prioritize{};
		unsigned draws{}, skipped{}, refreshed{};
		std::uint64_t refreshed_bytes{};

		static constexpr bool supports(std::string_view title)
		{
			return title == "BCUS98148";
		}

		static constexpr bool matches(bool single_target, unsigned texture_mask, bool blend, bool depth_writes, bool full_mask)
		{
			return single_target && texture_mask && !(texture_mask & (texture_mask - 1)) &&
				blend && !depth_writes && full_mask;
		}

		void draw(bool single_target, unsigned texture_mask, bool blend, bool depth_writes, bool full_mask)
		{
			// LBP2 can borrow the menu heuristic for scheduling. Only LBP1
			// needs to refresh the vertices of a matching draw.
			prioritize = (enabled || queue_only) && matches(single_target, texture_mask, blend, depth_writes, full_mask);
			candidate = enabled && prioritize;
			// LBP2 counts only candidates that reach a pipeline lookup.
			draws += prioritize;
		}
	};

	template<typename WeakCache, typename Range>
	class hud_vertex_cache final : public WeakCache
	{
		hud_streams& streams;

	public:
		explicit hud_vertex_cache(hud_streams& state) : streams(state) {}

		const Range* find_vertex_range(std::uint32_t address, std::uint32_t length) override
		{
			const auto* hit = WeakCache::find_vertex_range(address, length);
			if (!hit || !streams.candidate || !length || length > hud_streams::max_bytes)
				return hit;

			// Let the normal uploader allocate, copy and replace the old range.
			// Never alter a buffer that was already submitted to the GPU.
			++streams.refreshed;
			streams.refreshed_bytes += length;
			return nullptr;
		}
	};

	// Per renderer context. Only the submitting RSX thread touches these
	// counters. A worker receives its usual job, never a pointer to this state.
	struct pipeline_burst
	{
		unsigned requests{}, spare_jobs{}, peak_outstanding{}, free_mib{};
		unsigned skipped[4]{}, skipped_other{};

		template<typename Load>
		unsigned select(unsigned start, unsigned active, unsigned pool, bool automatic, Load load)
		{
			++requests;
			// Automatic on Series X retains the startup workers after reducing
			// the normal gameplay selection to two. Leave manual limits alone.
			if (!automatic || active != 2 || pool < uwp_work::draw_lanes)
				return uwp_work::least_loaded(start, active, load);

			const unsigned counts[4] = { load(0), load(1), load(2), load(3) };
			// Count borrowed jobs too, while keeping assignments on lanes 0–3.
			auto outstanding = counts[0] + counts[1] + counts[2] + counts[3];
			for (unsigned i = 4; i < uwp_work::draw_lanes; ++i)
				outstanding += load(i);
			if (outstanding > peak_outstanding) peak_outstanding = outstanding;

			// A blocked LLVM worker can outlive an entire level. Keep its
			// reservation rule, but use the latest app headroom for graphics.
			// Admit one extra short queue, then a second only with more room.
			const bool waiting = uwp_work::memory_waiters.load(std::memory_order_relaxed) != 0;
			const bool primary_busy = counts[0] && counts[1];
			const bool backlog = counts[0] >= 2 && counts[1] >= 2;
			unsigned limit = 2;
			if (!waiting && backlog && (!free_mib || free_mib >= 960))
				limit = 4;
			else if (primary_busy && free_mib >= 960)
			{
				const unsigned depth = outstanding >= 12 ? 6u : 2u;
				if (!counts[2] || (backlog && counts[2] < depth)) limit = 3;
				if (backlog && free_mib >= 1152 && counts[3] < depth) limit = 4;
			}
			const auto index = uwp_work::least_loaded(start, limit, [&](unsigned i) { return counts[i]; });
			spare_jobs += index >= 2;
			return index;
		}
	};

	// BCUS98148 stores two lighting samples in adjacent words. A nearest
	// expansion after shading cannot recover a write to only one sample.
	// Reserve unused fragment control bits 12..14 (gcm_enums.h) so ordinary
	// shaders, including the default single-sample path, have no extra kills.
	struct sample_pair
	{
		static constexpr unsigned active = 0x4000;
		static constexpr unsigned bits = 0x7000;
		static constexpr unsigned control(unsigned mask) { return active | ((mask & 3u) << 12); }
		static constexpr unsigned lanes(unsigned ctrl) { return (ctrl >> 12) & 3u; }

		bool requested{}, candidate{}, wide{};
		unsigned masks[4]{}, alpha_coverage{}, targets{};

		void bind(bool enabled, bool diagonal, unsigned width, unsigned height)
		{
			candidate = enabled && diagonal && width == 1280 && height == 720;
			wide = candidate && requested;
			targets += candidate;
		}

		unsigned draw(unsigned mask, bool a2c)
		{
			if (!candidate) return 0;
			++masks[mask & 3u];
			alpha_coverage += a2c;
			return wide ? control(mask) : 0;
		}
	};

	// Owned by one texture cache. Keep the single-sample glass path
	// separate from the direction-only correction on inFamous.
	struct reflection_sampling
	{
		sample_pair pair{};
		pipeline_burst pipelines{};
		hud_streams hud{};
		std::uint32_t color_aliases{};
		bool enabled{};
		std::uint32_t feedback{}, expanded{}, cubes{}, unnormalized{}, direct{}, stale{};
		bool sky_enabled{}, mk9{};

		// Share only compressed material lookup, mip protection and
		// view retirement. Cube direction and glass remain title-specific.
		bool materials_enabled() const { return sky_enabled || mk9; }

		// RSX producer only. Hand the counters to the presentation worker
		// in the same immutable snapshot as the rest of the frame.
		std::array<std::uint32_t, 4> sky{};

		void begin(std::string_view title, bool single_sample, unsigned scale)
		{
			*this = {};
			enabled = title == "BCUS98148" && single_sample && scale == 100;
			sky_enabled = uwp_spu::is_infamous(title);
			mk9 = uwp_spu::mk9_edition(title) != 0;
			hud.enabled = hud_streams::supports(title);
			hud.queue_only = title == "BCUS98372";
		}

		// A cube sampler chooses a face by comparing the magnitudes of
		// all three coordinates. The 2D pitch fallback can collapse Y/Z,
		// and dividing X/Y by face size alone biases the result toward Z.
		// This changes only the direction transform, never the image layout.
		template<typename Scale>
		void cube_direction(Scale& scale, bool is_unnormalized, unsigned width, unsigned height)
		{
			if (enabled)
			{
				++cubes;
				unnormalized += is_unnormalized;
			}
			else
			{
				// Preserve the old fallback for other titles. The caller
				// has validated the texture dimensions.
				if (is_unnormalized)
				{
					scale.width /= width;
					scale.height /= height;
				}
				if (!sky_enabled) return;
				++sky[0];
				sky[1] += scale.width != 1.f || scale.height != 1.f || scale.depth != 1.f;
			}
			scale = {1.f, 1.f, 1.f};
		}

		void cube_binding(bool valid)
		{
			if (sky_enabled) ++sky[valid ? 3 : 2];
		}

		std::array<std::uint32_t, 4> take_sky()
		{
			const auto result = sky;
			sky = {};
			return result;
		}

		// Only replace the expanded copy for a complete, read-only color
		// view. A write through an attachment would still need a snapshot.
		bool direct_grid(bool bound, unsigned spp, unsigned x, unsigned y,
			unsigned w, unsigned h, unsigned host_w, unsigned host_h) const
		{
			return enabled && !bound && !x && !y && (spp == 2 || spp == 4) &&
				w == 2 * host_w && h == (spp == 4 ? 2 : 1) * host_h;
		}

		// A single-sample view cannot expose the RSX sample grid to a custom
		// resolve. Rebuild it with the existing nearest transfer, which also
		// keeps an attachment being written out of the texture descriptor.
		// Restrict expansion to complete pixels and bounded color images.
		bool copy_color(bool bound, unsigned samples, unsigned spp, unsigned bpp,
			unsigned x, unsigned y, unsigned w, unsigned h) const
		{
			if (!enabled || samples != 1 || !w || !h || !bpp || bpp > 4 ||
				std::uint64_t(w) * h > (16u << 20) / bpp)
				return false;
			if (spp == 1) return bound;
			if (spp != 2 && spp != 4) return false;
			return ((x | w) & 1u) == 0 && (spp == 2 || ((y | h) & 1u) == 0);
		}
	};

	// The four 16 KiB banks in a group can be permuted by the tile
	// addressing shader. A 64-row boundary alone can split such a group.
	struct bank_span
	{
		std::uint32_t offset{};
		std::uint32_t length{};
	};

	inline constexpr bank_span tile_banks(std::uint32_t tile_bytes, std::uint32_t offset, std::uint32_t span)
	{
		if (offset >= tile_bytes || !span) return {};
		constexpr std::uint64_t mask = 65535;
		const auto end = (std::uint64_t(offset) + span + mask) & ~mask;
		const std::uint32_t first = offset & ~65535u;
		return {first, static_cast<std::uint32_t>(end < tile_bytes ? end : tile_bytes) - first};
	}

	// Encode writes into the aligned DMA window following the linear image.
	// A partial first row may put the end past align(height,64)*pitch.
	// Keep conservative padding for the non-linear scatter fallback.
	inline constexpr std::uint32_t tile_window(std::uint32_t tile_bytes,
		std::uint32_t first, std::uint32_t span, bool contiguous)
	{
		if (!contiguous || first >= tile_bytes || !span || span > tile_bytes - first) return 0;
		return span;
	}

	// One layer, one sequential mip chain. The input starts at zero,
	// followed by one 128-byte-aligned output packet. Include both
	// packed output and the upload loop's spare-level requirement.
	struct upload_plan
	{
		std::uint64_t input{}, output{}, reserve{};
		unsigned levels{};
		bool valid = true;

		void add(unsigned layer, unsigned level, std::uint64_t linear, std::uint64_t packed)
		{
			if (!valid || layer || level != levels || !packed || linear < packed ||
				linear > (1ull << 30) || input > (1ull << 30) - linear)
			{
				valid = false;
				return;
			}
			++levels;
			input += linear;
			output += packed;
			if (input + linear > reserve) reserve = input + linear;
		}

		std::uint64_t bytes(std::uint64_t fallback) const
		{
			if (!valid || !levels) return fallback;
			const auto total = ((input + 127) & ~127ull) + ((output + 3) & ~3ull);
			const auto needed = total > reserve ? total : reserve;
			return needed < fallback ? needed : fallback;
		}
	};

	// Keep large scene uploads in separate command lists. This counts bytes
	// since the last actual queue submission, independent of frame boundaries.
	struct blit_batch
	{
		static constexpr std::uint64_t limit = 16u << 20;
		std::uint64_t bytes{};
		unsigned splits{};
		bool enabled{}, limited{}, used{};

		void begin(std::string_view title, bool low_latency = false)
		{
			*this = {};
			limited = title != "BCUS98372" && title != "BCUS98148";
			enabled = !limited || low_latency;
		}

		void next_frame() { used = false; }

		bool record(unsigned width, unsigned height, unsigned bpp, bool safe)
		{
			if (!enabled || (limited && used) || !width || !height || !bpp) return false;
			const auto pixels = std::uint64_t(width) * height;
			bytes = pixels > (limit - bytes) / bpp ? limit : bytes + pixels * bpp;
			if (!safe || bytes < limit) return false;
			used = true;
			++splits;
			return true;
		}

		void submitted() { bytes = 0; }
	};

	// Retry the very same transfer. A timeout never authorizes a host read
	// or a command buffer reset. Four 2 s windows fit inside the 10 s
	// renderer deadline. Real driver errors are terminal on the first call.
	inline constexpr unsigned dma_attempts = 4;
	template<typename Result, typename Wait, typename Report>
	Result await_dma(Result timeout, Wait wait, Report report)
	{
		for (unsigned n = 1; ; ++n)
		{
			const auto result = wait();
			if (n > 1 || result != Result{}) report(n, result);
			if (result != timeout || n == dma_attempts) return result;
		}
	}

	// The transfer worker and the RSX can both finish waits during a frame.
	// Keep duration and attempt count in one atomic sample. On a tie retain
	// the larger attempt count, including a wait below clock resolution.
	struct dma_wait_peak
	{
		std::atomic<std::uint64_t> sample{};

		void record(std::uint64_t us, unsigned attempts)
		{
			const auto value = ((us > UINT32_MAX ? UINT32_MAX : us) << 32) | attempts;
			auto prev = sample.load(std::memory_order_relaxed);
			while (value > prev && !sample.compare_exchange_weak(prev, value, std::memory_order_relaxed)) {}
		}

		void take(std::uint32_t& us, std::uint32_t& attempts)
		{
			const auto value = sample.exchange(0, std::memory_order_relaxed);
			us = static_cast<std::uint32_t>(value >> 32);
			attempts = static_cast<std::uint32_t>(value);
		}
	};

	// One pair per texture cache. Report waits to the first submission
	// after they complete, independently of the display worker's fence.
	struct dma_timing
	{
		dma_wait_peak event, submit;

		template<typename Frame>
		void collect(Frame& frame)
		{
			event.take(frame.dma_event_us, frame.dma_event_attempts);
			submit.take(frame.dma_submit_us, frame.dma_submit_attempts);
		}
	};

	template<typename Result, typename Wait, typename Report, typename Clock>
	Result timed_dma(Result timeout, Wait wait, Report report, Clock clock, dma_wait_peak* peak)
	{
		if (!peak) return await_dma(timeout, wait, report);
		std::uint64_t us = 0;
		unsigned attempts = 0;
		const Result status = await_dma(timeout, [&]
		{
			++attempts;
			const auto start = clock();
			const auto result = wait();
			const auto end = clock();
			if (end > start)
			{
				const auto elapsed = end - start;
				us = elapsed >= UINT32_MAX - us ? UINT32_MAX : us + elapsed;
			}
			return result;
		}, report);
		peak->record(us, attempts);
		return status;
	}

	// Prefer a fallback over a cache hit over a surface for stereo. This
	// observes the final lookup after all pitch checks, never controls them.
	constexpr unsigned display_path(unsigned previous, bool surface, bool resolved)
	{
		const unsigned source = !resolved ? 3u : surface ? 1u : 2u;
		return previous > source ? previous : source;
	}
}
