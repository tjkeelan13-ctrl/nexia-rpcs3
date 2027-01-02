#pragma once

#include <atomic>
#include <cstdint>
#include <thread>

namespace uwp_work
{
	// A cold scene can issue hundreds of draws against the same pending
	// program. Hand off early, then sample instead of yielding on every
	// draw. This only gates the voluntary yield, never the publication check.
	inline constexpr bool yield_on_miss(bool automatic_scene, bool hud, std::uint32_t skipped)
	{
		return !automatic_scene || hud || skipped < 2 || (skipped & 31u) == 0;
	}

	// Many new materials can share one vertex stage. If another worker
	// owns it, prepare this draw's fragment stage before waiting. Each
	// call releases its own lock, even when both stages use the same stripe.
	template <typename Shader, typename Module>
	bool compile_draw_stages(Shader& vertex, Shader& fragment, Module (&modules)[2])
	{
		const bool attempted = vertex.try_compile_once(modules[0]);
		if (attempted && !modules[0]) return false;
		modules[1] = fragment.compile_once();
		if (!modules[1]) return false;
		if (!attempted) modules[0] = vertex.compile_once();
		return modules[0] != Module{};
	}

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
