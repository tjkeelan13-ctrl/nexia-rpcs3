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

		// Dozen retains per-command-buffer descriptor heaps across resets.
		// Reuse the same 64 buffers in ordinary scenes, keeping the rest
		// available for bursts without introducing an earlier fence wait.
		std::size_t next_primary(std::size_t previous)
		{
			// trim() may finish out of order. Only recycle a completed prefix:
			// a queued presentation can still refer to a younger, finished slot.
			while (depth && !is_pending(order[head]))
				release_oldest();

			order[(head + depth) % Count] = static_cast<std::uint16_t>(previous);
			++depth;
			if (previous < window)
			{
				++hot;
				next_hot = (previous + 1) % window;
			}
			else
			{
				next_spare = previous + 1 == Count ? window : previous + 1;
			}

			// Both sub-rings are FIFO. At saturation the slot made available
			// here is the oldest of all Count submissions. The caller still
			// checks its fence and resets it through the normal wait path.
			if (depth == Count)
				release_oldest();

			if (depth == hot)
				next_spare = window;
			const auto current = hot < window ? next_hot : next_spare;
			advance(previous, current);
			return current;
		}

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

	private:
		static_assert(Count > 1 && Count - 1 <= UINT16_MAX);
		static constexpr std::size_t window = Count < 64 ? Count : 64;
		std::array<std::uint16_t, Count> order{};
		std::size_t head{}, depth{}, hot{}, next_hot{}, next_spare{window};

		bool is_pending(std::size_t slot) const
		{
			return (pending[slot / 64] >> (slot % 64)) & 1;
		}

		void release_oldest()
		{
			if (order[head] < window)
				--hot;
			head = (head + 1) % Count;
			--depth;
		}
	};
}
