#pragma once

#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace uwp_draw
{
	// renderpass_op already compared both handles. Descriptor allocation
	// can flush a command list, so check the recording again after binding.
	inline constexpr bool keep_pass(bool matched, bool programmable_blend, std::uint64_t recording,
		std::uint64_t current)
	{
		return matched && !programmable_blend && recording && recording == current;
	}

	// Use the ring base as the bound address and select each draw's slice
	// with firstIndex. A raw binding must also end the previous run.
	template <typename Buffer>
	class index_binding
	{
		struct command
		{
			bool bind;
			std::uint64_t offset;
			std::uint32_t first;
		};
		std::uint64_t m_recording{};
		Buffer m_buffer{};
		unsigned m_width{};

	public:
		void invalidate() { m_recording = 0; }

		[[nodiscard]] command prepare(std::uint64_t recording, Buffer buffer, std::uint64_t capacity,
			unsigned width, std::uint64_t offset, std::uint32_t count, bool direct)
		{
			// The D3D12 index view size is in bytes and limited to UINT32_MAX.
			// Bounding the complete slice also bounds firstIndex + indexCount.
			if (!direct || !recording || !buffer || !count || (width != 2 && width != 4) ||
				(offset & (width - 1)) || capacity > UINT32_MAX || offset >= capacity ||
				std::uint64_t{count} * width > capacity - offset)
			{
				invalidate();
				return {true, offset, 0};
			}

			const bool bind = m_recording != recording || m_buffer != buffer || m_width != width;
			m_recording = recording;
			m_buffer = buffer;
			m_width = width;
			return {bind, 0, static_cast<std::uint32_t>(width == 2 ? offset / 2 : offset / 4)};
		}
	};

	// Native Vulkan fans retain every input index, including incomplete
	// ranges. Only expanded primitives use the generated list length.
	template <typename ExpandedCount>
	inline constexpr std::uint32_t indexed_range_count(bool native_fan, std::uint32_t input,
		std::uint32_t first, std::uint32_t uploaded, ExpandedCount expanded_count)
	{
		if (first >= uploaded) return 0;
		const auto count = native_fan ? input : expanded_count(input);
		return count <= uploaded - first ? count : uploaded - first;
	}

	struct expanded_indices
	{
		std::uint32_t minimum{UINT32_MAX}, maximum{}, written{};
	};

	enum class expansion { line_loop, quads, fan_first, fan_last };

	// Restart markers can change the size of each generated range. Keep
	// boundaries in the output stream, where the draw commands consume them.
	template <typename T, typename Read, typename Ranges>
	expanded_indices expand_index_ranges(std::span<T> dst, std::size_t size, Read read, const Ranges& ranges,
		expansion mode, bool restart, std::uint32_t marker, std::vector<std::uint32_t>* counts = nullptr)
	{
		expanded_indices result;
		// Incomplete primitives generate no indices and must not widen
		// the vertex upload span of the next independent primitive.
		const auto emit = [&](T index)
		{
			if (index < result.minimum) result.minimum = index;
			if (index > result.maximum) result.maximum = index;
			dst[result.written++] = index;
		};
		if (counts)
		{
			counts->clear();
			counts->reserve(ranges.size());
		}
		const bool loop = mode == expansion::line_loop;
		for (const auto& range : ranges)
		{
			if (range.first > size || range.count > size - range.first)
				return {};

			const auto start = result.written;
			std::uint32_t run = 0;
			T anchor{}, previous{}, third{};
			for (std::uint32_t i = 0; i < range.count; ++i)
			{
				const T index = read(range.first + i);
				if (restart && index == marker)
				{
					if (loop && run)
					{
						if (dst.size() - result.written < 2) return {};
						dst[result.written++] = anchor;
						dst[result.written++] = static_cast<T>(-1);
					}
					run = 0;
					continue;
				}

				if (!run) anchor = index;
				if (loop)
				{
					if (result.written == dst.size()) return {};
					emit(index);
				}
				else if (mode == expansion::quads)
				{
					if (run == 1) previous = index;
					if (run == 2) third = index;
					if (run == 3)
					{
						if (dst.size() - result.written < 6) return {};
						emit(anchor);
						emit(previous);
						emit(third);
						dst[result.written++] = third;
						emit(index);
						dst[result.written++] = anchor;
					}
					run = (run + 1) & 3;
					continue;
				}
				else if (run >= 2)
				{
					if (dst.size() - result.written < 3) return {};
					// Cyclic rotations preserve winding. Vulkan fans use
					// the previous rim vertex first or the new one last.
					if (mode == expansion::fan_first)
					{
						emit(previous);
						emit(index);
						emit(anchor);
					}
					else
					{
						emit(anchor);
						emit(previous);
						emit(index);
					}
				}
				previous = index;
				++run;
			}
			if (loop && run)
			{
				if (result.written == dst.size()) return {};
				dst[result.written++] = anchor;
			}
			if (counts) counts->push_back(result.written - start);
		}
		return result;
	}

	// Actual submitted ranges, including instancing. This measures index
	// or vertex references, not unique vertices or GPU execution time.
	struct geometry_work
	{
		std::uint64_t units{}, peak{};
		std::uint32_t draws{};

		void add(std::uint32_t count, std::uint32_t instances = 1)
		{
			const auto n = std::uint64_t{count} * instances;
			++draws;
			units += n;
			if (n > peak) peak = n;
		}
	};

	struct geometry_batch
	{
		std::uint64_t recording{}, units{};
		std::uint32_t draws{}, pass_draws{};
		bool feedback{};

		template<typename Frame>
		void record(Frame& frame, std::uint64_t id, bool changed, const geometry_work& work)
		{
			if (!work.draws) return;
			if (id != recording || !frame.geometry_draws)
			{
				recording = id;
				units = 0;
				draws = 0;
				changed = true;
			}
			if (changed)
			{
				pass_draws = 0;
				++frame.geometry_passes;
			}
			units += work.units;
			draws += work.draws;
			pass_draws += work.draws;
			frame.geometry_units += work.units;
			frame.geometry_draws += work.draws;
			if (work.peak > frame.geometry_peak) frame.geometry_peak = work.peak;
			if (pass_draws > frame.geometry_run) frame.geometry_run = pass_draws;
		}

		// A sustained high-geometry pass can end before draw 2048.
		// Start its first chunk earlier. Units
		// and draws must both come from this command recording.
		template<typename Frame>
		bool front_loaded(const Frame& frame, unsigned dense_frames, unsigned late) const
		{
			return late && dense_frames >= 2 && !frame.dense_splits && !feedback &&
				draws >= 1024 && units >= (320u << 10) && draws < 2048;
		}

		// The usual target-change budget cannot start GPU work during
		// a long pass. Keep the normal two-split policy and reserve a
		// third opportunity for sustained, late, very large recordings.
		// Always recheck the actual recording after texture/DMA flushes.
		template<typename Frame>
		bool ready(const Frame& frame, unsigned dense_frames, unsigned late, unsigned prior = 0) const
		{
			constexpr std::uint64_t large = 4u << 20;
			if (feedback || frame.dense_splits >= 3) return false;
			if (frame.dense_splits == 2)
			{
				// Avoid leaving 6k–14k draws until the flip. Require both
				// a large frame AND fresh work since the last submission.
				return dense_frames >= 2 && late && prior >= 10'240 &&
					frame.geometry_draws >= 8'192 && draws >= 3'072 && units >= (512u << 10);
			}
			if (front_loaded(frame, dense_frames, late)) return true;
			// Space the second submission out on sustained very dense
			// frames. Preserve the early kick and absolute work limit.
			const auto target = frame.dense_splits && dense_frames >= 2 && prior >= 8192
				? (prior >= 12288 ? 4096u : prior / 3) : 2048u;
			if (draws < target && units < large) return false;
			if (draws >= 8192 || units >= 4 * large) return true;
			return late && (dense_frames >= 2 || units >= large);
		}

		bool same_recording(std::uint64_t id) const
		{
			return recording && id == recording;
		}
	};

	// The draw path always binds its pipeline before consulting this cache.
	// Only eliminate duplicate dynamic commands on consecutive draws. The
	// pipeline contains the stencil masks when the Xbox defaults are active.
	template <typename Pipeline>
	class dynamic_state
	{
		struct writes
		{
			bool blend{}, stencil{};
		};

		std::uint64_t m_recording{};
		Pipeline m_pipeline{};
		writes m_valid{};
		float m_color[4]{};
		std::uint8_t m_front{}, m_back{};
		bool m_two_sided{};
		bool m_depth_pending{};

	public:
		void invalidate()
		{
			m_valid = {};
		}

		// Static depth bias and masks are baked into the pipeline. Line
		// width and stencil references are checked separately on each draw.
		// Leave explicit reloads (including scissor and overlays) alone.
		[[nodiscard]] bool needs_full_reload(bool fixed, bool raster, bool depth, bool viewport)
		{
			m_depth_pending |= depth;
			return viewport || (!fixed && (raster || depth));
		}

		// Consume only when a valid draw reaches update_draw_state. An
		// empty/invalid vertex range must not lose the depth bounds change.
		[[nodiscard]] bool take_depth_update(bool full_reload)
		{
			const bool update = full_reload || m_depth_pending;
			m_depth_pending = false;
			return update;
		}

		template <typename Blend, typename DepthStencil>
		[[nodiscard]] writes prepare(std::uint64_t recording, Pipeline pipeline, bool reload, bool static_masks,
			const Blend& blend, const DepthStencil& depth)
		{
			const writes active{ !!blend.enable_mask, !!depth.stencil_test_enabled };
			if (!static_masks || !recording || !pipeline || (!active.blend && !active.stencil))
			{
				invalidate();
				return active;
			}

			const bool reuse = !reload && m_recording == recording && m_pipeline == pipeline;
			writes needed = active;
			if (active.blend)
			{
				// Keep all four bit patterns, including signed zero and NaN payloads.
				const float* color = blend.constant_color.data();
				if (reuse && m_valid.blend && !std::memcmp(m_color, color, sizeof(m_color)))
					needed.blend = false;
				else
					std::memcpy(m_color, color, sizeof(m_color));
			}
			if (active.stencil)
			{
				// Preserve the original face flags and emit both writes if either
				// reference changes in two-sided mode.
				const bool two_sided = depth.two_sided_stencil_test_enabled;
				const auto front = depth.front.func_ref;
				const auto back = two_sided ? depth.back.func_ref : front;
				if (reuse && m_valid.stencil && m_two_sided == two_sided && m_front == front && m_back == back)
					needed.stencil = false;
				else
				{
					m_two_sided = two_sided;
					m_front = front;
					m_back = back;
				}
			}

			m_recording = recording;
			m_pipeline = pipeline;
			m_valid = active;
			return needed;
		}
	};
}
