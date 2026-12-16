#pragma once

#include <atomic>
#include <cstdint>
#include <thread>

namespace uwp_work
{
	// A publication is only a hint to retry the real lookup. Never retain a
	// raw pipeline across retirement or try to match just a shader pair.
	struct ready_draw
	{
		inline static std::atomic<std::uint32_t> published{}, recovered{};
		const std::uint32_t before = published.load(std::memory_order_relaxed);

		template <typename Program, typename Lookup, typename Yield>
		void retry(Program*& result, Lookup lookup, Yield handoff) const
		{
			if (result) return;
			handoff();
			if (published.load(std::memory_order_acquire) == before) return;
			result = lookup();
			if (result) recovered.fetch_add(1, std::memory_order_relaxed);
		}
	};
}
