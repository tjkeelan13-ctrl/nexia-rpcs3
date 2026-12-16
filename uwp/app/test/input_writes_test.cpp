#include "uwp_input_writes.h"

#include <cassert>

namespace
{
	// Match render_target_descriptor's on_lock/on_unlock timestamps
	// and the predicate used by cached_texture_section::should_flush().
	struct target
	{
		struct
		{
			std::uint64_t timestamp{};
			bool locked{};
		} texture_cache_metadata;
		std::uint64_t last_use_tag{};

		bool is_locked() const { return texture_cache_metadata.locked; }
		void on_write_fast(std::uint64_t tag) { last_use_tag = tag; }
		bool has_flushable_data() const
		{
			assert(is_locked());
			return texture_cache_metadata.timestamp < last_use_tag;
		}
	};
}

int main()
{
	uwp_rsx::input_writes state;
	const std::array<bool, 4> depth_only{};
	const std::array<bool, 4> full_clear{true, true, true, true};
	const std::array<bool, 4> first{true, false, false, false};
	const std::array<bool, 4> third{false, false, true, false};
	assert(!state.mask(full_clear));

	std::uint64_t clock = 0;
	const auto next = [&] { return ++clock; };
	target input;
	const auto lock = [&] { input.texture_cache_metadata = {next(), true}; };
	const auto read = [&] { input.texture_cache_metadata = {next(), false}; };
	const auto relock = [&] { state.relock(input, lock, next); };
	const auto draw = [&](const auto& writes)
	{
		if (state.mask(writes) & 4) input.on_write_fast(next());
	};

	// Only an actual color write to this attachment can publish data.
	lock();
	state.track(2);
	draw(depth_only);
	draw(first);
	assert(!input.has_flushable_data());
	draw(third);
	assert(input.has_flushable_data());

	// Re-lock before the next draw. A completed read by itself must not
	// force another download if a depth-only pass follows.
	read();
	relock();
	assert(!input.has_flushable_data());
	draw(depth_only);
	assert(!input.has_flushable_data());
	draw(third);
	assert(input.has_flushable_data());

	// The next draw can also occur BEFORE post-draw reprotection.
	// A newer lock timestamp must not hide that real GPU write.
	read();
	draw(third);
	draw(first);
	relock();
	assert(input.has_flushable_data());
	read();
	draw(full_clear);
	relock();
	assert(input.has_flushable_data());
	read();
	draw(first);
	relock();
	assert(!input.has_flushable_data());

	// Several attachments, including aliases. Repeated writes count
	// independently of bind order until the framebuffer changes.
	state.track(3);
	state.track(0);
	state.track(1);
	state.track(0);
	assert(state.mask(first) == 1);
	assert(state.mask(full_clear) == 15);
	assert(state.mask(full_clear) == 15);
	state.reset();
	assert(!state.mask(full_clear));

	// A surface with no previous lock has no guest-read history.
	input.texture_cache_metadata = {};
	relock();
	assert(!input.has_flushable_data());
}
