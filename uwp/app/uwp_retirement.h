#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <cstddef>

namespace uwp_vk
{
	// Only the thread recording into the primary pool owns these bits. A GPU
	// completion on another thread never removes work from the recorder's list.
	template <std::size_t Count>
	struct retirement
	{
		std::array<std::uint64_t, (Count + 63) / 64> pending{};

		void advance(std::size_t previous, std::size_t current)
		{
			pending[previous / 64] |= std::uint64_t{1} << (previous % 64);
			// The caller resets the new current buffer, including after wrap.
			pending[current / 64] &= ~(std::uint64_t{1} << (current % 64));
		}

		template <typename Retire>
		void visit(Retire retire)
		{
			for (std::size_t i = 0; i < pending.size(); ++i)
			{
				for (auto bits = pending[i]; bits; bits &= bits - 1)
				{
					if (retire(i * 64 + std::countr_zero(bits)))
						pending[i] &= ~(bits & -bits);
				}
			}
		}
	};
}
