#include "uwp_graphics.h"
#include <cassert>
#include <vector>

int main()
{
	using namespace uwp_graphics;
	struct overlay { word type_index; std::atomic<bool> visible; word status_flags; };
	overlay message{3, false, 0}, cursor{7, false, 0}, dialog{9, false, 0};
	std::vector<overlay*> views;
	const auto composite = [&] { return needs_compositor(views, 3, 7, 1u); };
	assert(!composite());
	views = {&message, &cursor};
	assert(!composite());
	for (auto* item : views)
	{
		item->visible = true;
		assert(composite());
		item->visible = false;
		item->status_flags = 1;
		assert(composite());
		item->status_flags = 0;
		assert(!composite());
	}
	views.push_back(&dialog);
	assert(composite());
	static_assert(direct_copy(true, true, false, 1280, 720, 1280, 720, 0, 0, 1280, 720));
	static_assert(direct_copy(true, true, false, 1920, 1080, 1920, 1080, 0, 0, 1920, 1080));
	static_assert(!direct_copy(false, true, false, 1280, 720, 1280, 720, 0, 0, 1280, 720));
	static_assert(!direct_copy(true, false, false, 1280, 720, 1280, 720, 0, 0, 1280, 720));
	static_assert(!direct_copy(true, true, true, 1280, 720, 1280, 720, 0, 0, 1280, 720));
	static_assert(!direct_copy(true, true, false, 1280, 720, 1920, 1080, 0, 0, 1920, 1080));
	static_assert(!direct_copy(true, true, false, 1280, 720, 1280, 720, 1, 0, 1280, 720));
	static_assert(!direct_copy(true, true, false, 1280, 720, 1280, 720, 0, 0, 1280, 719));
	static_assert(!direct_copy(true, true, false, 0, 0, 0, 0, 0, 0, 0, 0));

	// Include an unaligned start, a non-vector tail and every byte value.
	for (const unsigned count : {0u, 1u, 7u, 257u, 1280u * 720u, 1920u * 1080u})
	{
		std::vector<std::uint8_t> src(4 * count + 2), dst(src.size(), 0x67);
		for (unsigned i = 0; i < 4 * count; ++i) src[i + 1] = (i * 31 + i / 4) % 256;
		copy_rgba_as_bgra(dst.data() + 1, src.data() + 1, count);
		assert(dst.front() == 0x67 && dst.back() == 0x67);
		for (unsigned i = 1; i <= 4 * count; i += 4)
		{
			assert(dst[i] == src[i + 2] && dst[i + 1] == src[i + 1]);
			assert(dst[i + 2] == src[i] && dst[i + 3] == src[i + 3]);
		}
	}
	scheduler s;
	unsigned reads = 0;
	auto draw = [&](unsigned count, us then)
	{
		while (count--) s.drew([&] { ++reads; return then; });
	};
	draw(500, 0);
	assert(!s.at_target_change(20'000) && reads == 0 && s.current.draws == 500);
	s.next_frame(false, true);
	assert(!s.active() && !s.current.draws);
	s.next_frame(true, true);
	draw(95, 1);
	assert(!s.at_target_change(10'000));
	s.submitted(); // existing mid-frame submission consumed all 95
	draw(96, 20'001);
	assert(!s.at_target_change(20'000) && !s.at_target_change(24'000));
	assert(s.at_target_change(24'001) && !s.at_target_change(28'002));
	draw(200, 25'000);
	assert(s.at_target_change(31'000));
	draw(200, 32'000);
	assert(!s.at_target_change(42'000) && reads == 3 && s.current.batches == 2);
	assert(!s.at_label_wait(10'000));
	s.current.direct = true;
	for (unsigned i = 1; i <= 8; ++i)
	{
		s.next_frame(true, false);
		assert(s.active() == (i < 8) && !s.current.batches && !s.current.direct && !s.pending);
	}
	draw(31, 0);
	assert(!s.at_label_wait(1000));
	draw(1, 0);
	assert(!s.at_label_wait(999) && s.at_label_wait(1000));
	assert(s.current.overlapped && s.current.batches == 1 && !s.pending && reads == 3);
	draw(500, 0);
	assert(!s.at_label_wait(90'000));
	s.next_frame(true, true);
	draw(99, 1);
	assert(s.at_label_wait(1500));
	draw(96, 2);
	assert(s.at_target_change(4002) && s.current.batches == 2);

	// A small batch is eligible only after a prolonged non-flip wait;
	// never submit an empty batch or exceed the existing per-frame cap.
	s.next_frame(true, false);
	assert(!s.at_label_wait(90'000));
	draw(1, 0);
	assert(!s.at_label_wait(14'999));
	assert(s.at_label_wait(15'000));
	assert(s.current.overlapped && s.current.batches == 1 && !s.pending);
	draw(1, 0);
	assert(!s.at_label_wait(120'000));
}
