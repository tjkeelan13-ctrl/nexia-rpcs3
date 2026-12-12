#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace uwp_spu
{
	// Batch the tiny header/payload reads without mapping a potentially large USB cache.
	template <typename Read>
	class reader
	{
		Read m_read;
		std::vector<std::uint8_t> m_buffer;
		std::size_t m_at = 0, m_used = 0;
	public:
		explicit reader(Read read, std::size_t size = 256 * 1024) : m_read(read), m_buffer(size) {}

		bool take(void* dest, std::size_t count)
		{
			auto* out = static_cast<std::uint8_t*>(dest);
			while (count)
			{
				if (m_at == m_used)
				{
					m_at = 0;
					m_used = m_read(m_buffer.data(), m_buffer.size());
					if (!m_used || m_used > m_buffer.size()) return false;
				}
				const auto n = std::min(count, m_used - m_at);
				std::memcpy(out, m_buffer.data() + m_at, n);
				out += n;
				count -= n;
				m_at += n;
			}
			return true;
		}
	};

	inline std::uint32_t function_end(const std::vector<std::uint32_t>& addresses, std::size_t index, std::uint32_t end)
	{
		if (index + 1 < addresses.size() && addresses[index + 1] > addresses[index])
			return std::min(addresses[index + 1], end);
		return end;
	}

	// A worker can be busy with a private batch even when its public queue is empty.
	template <typename Load>
	std::uint32_t least_loaded(std::uint32_t start, std::uint32_t count, Load load)
	{
		std::uint32_t best = start % count;
		auto min_work = load(best);
		for (std::uint32_t i = 1; i < count && min_work; ++i)
		{
			const auto candidate = (start + i) % count;
			const auto work = load(candidate);
			if (work < min_work)
			{
				best = candidate;
				min_work = work;
			}
		}
		return best;
	}

	// Keep at most one waiting item behind a running compile. Leave the rest
	// with the profiler so a newly hot block can still move ahead of cold work.
	template <typename Load>
	std::uint32_t next_worker(std::uint32_t start, std::uint32_t count, Load load)
	{
		if (!count) return 0;
		const auto index = least_loaded(start, count, load);
		return load(index) < 2 ? index : count;
	}
}
