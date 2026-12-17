#pragma once

#include <array>
#include <cstdint>

namespace uwp_rsx
{
	// RSX thread only. Reads can unlock a surface between any two draws,
	// so keep recording writes for the lifetime of the selected attachment.
	struct input_writes
	{
		std::uint32_t selected{};

		void reset() { selected = 0; }
		void track(std::uint8_t index) { selected |= 1u << index; }

		std::uint32_t mask(const std::array<bool, 4>& writes) const
		{
			if (!selected) return 0;
			std::uint32_t actual = 0;
			for (unsigned i = 0; i < writes.size(); ++i)
				if (writes[i]) actual |= 1u << i;
			return actual & selected;
		}

		// Called under the texture cache lock. The RSX can finish another
		// draw after on_unlock() but before the post-draw protection pass.
		// on_lock() advances the timestamp used by has_flushable_data().
		// Preserve only a real write newer than the previous unlock.
		template <typename Surface, typename Protect, typename Clock>
		static void relock(Surface& surface, Protect protect, Clock next_tag)
		{
			const auto unlocked = surface.texture_cache_metadata.timestamp;
			const bool written = unlocked && !surface.is_locked() && surface.last_use_tag > unlocked;
			protect();
			if (written) surface.on_write_fast(next_tag());
		}
	};
}
