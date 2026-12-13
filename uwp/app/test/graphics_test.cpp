#include "uwp_graphics.h"
#include <cassert>

int main()
{
	using namespace uwp_graphics;
	static_assert(direct_copy(true, true, false, 1280, 720, 1280, 720, 0, 0, 1280, 720));
	static_assert(direct_copy(true, true, false, 1920, 1080, 1920, 1080, 0, 0, 1920, 1080));
	static_assert(!direct_copy(false, true, false, 1280, 720, 1280, 720, 0, 0, 1280, 720));
	static_assert(!direct_copy(true, false, false, 1280, 720, 1280, 720, 0, 0, 1280, 720));
	static_assert(!direct_copy(true, true, true, 1280, 720, 1280, 720, 0, 0, 1280, 720));
	static_assert(!direct_copy(true, true, false, 1280, 720, 1920, 1080, 0, 0, 1920, 1080));
	static_assert(!direct_copy(true, true, false, 1280, 720, 1280, 720, 1, 0, 1280, 720));
	static_assert(!direct_copy(true, true, false, 1280, 720, 1280, 720, 0, 0, 1280, 719));
	static_assert(!direct_copy(true, true, false, 0, 0, 0, 0, 0, 0, 0, 0));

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
}
