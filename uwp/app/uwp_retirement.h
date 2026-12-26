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

		// Dozen resets upload storage, but keeps descriptor heaps per
		// recording object until its pool is destroyed. Reserve 64 command
		// buffers up front and concentrate light workloads in 16 of them.
		static constexpr std::size_t window = Count < 16 ? Count : 16;
		static constexpr std::size_t reserve = Count < 64 ? Count : 64;
		std::size_t touched = 1, peak_depth = 0, saturated = 0;

		std::size_t next_primary(std::size_t previous)
		{
			// Fence completion can arrive out of order. Even a completed
			// younger slot can still be referenced by a queued presentation.
			// Release only a completed prefix, in original submission order.
			while (depth && !is_pending(order[head]))
				release_oldest();

			order[(head + depth) % Count] = static_cast<std::uint16_t>(previous);
			held[previous / 64] |= std::uint64_t{1} << (previous % 64);
			++depth;
			if (peak_depth < depth) peak_depth = depth;
			if (previous < window) next_hot = (previous + 1) % window;

			// At capacity the only available slot is the oldest of all
			// Count submissions. Its caller still checks and waits for the
			// fence before reset, exactly as for a full fixed-size chain.
			if (depth == Count)
			{
				release_oldest();
				++saturated;
			}

			// If the hot ring is still in flight, prefer the lowest free
			// spare. A sustained 20-buffer backlog should keep circulating
			// 21 buffers rather than eventually filling the whole pool.
			auto current = next_hot;
			if (held[0] & (std::uint64_t{1} << current))
			{
				std::size_t i = 0;
				while (held[i] == UINT64_MAX) ++i; // depth < Count
				current = i * 64 + std::countr_zero(~held[i]);
			}
			if (touched <= current) touched = current + 1;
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
		std::array<std::uint64_t, (Count + 63) / 64> held{};
		std::array<std::uint16_t, Count> order{};
		std::size_t head{}, depth{}, next_hot{};

		bool is_pending(std::size_t slot) const
		{
			return (pending[slot / 64] >> (slot % 64)) & 1;
		}

		void release_oldest()
		{
			const auto slot = order[head];
			held[slot / 64] &= ~(std::uint64_t{1} << (slot % 64));
			head = (head + 1) % Count;
			--depth;
		}
	};
}
