#pragma once

#include <cstdint>
#include <cstring>

namespace uwp_draw
{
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

	public:
		void invalidate()
		{
			m_valid = {};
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
