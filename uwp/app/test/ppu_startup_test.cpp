#include "uwp_ppu_startup.h"
#include "uwp_xmb.h"

#include <array>
#include <cassert>
#include <thread>

struct capture
{
	unsigned calls{};
	std::array<std::uint64_t, 8> sample{};
	template <typename... Args>
	void notice(const char*, Args... values)
	{
		sample = {values...};
		++calls;
	}
};

int main()
{
	using namespace uwp_ppu;
	static_assert(cost(0, 100) == 0 && cost(128, 0) == 192 && cost(128, 1) == 192);
	static_assert(cost(128, 12) > cost(128, 1));
	static_assert(!release_batch(0) && !release_batch(63) && release_batch(64) && release_batch(128));

	struct job { bool resolver; std::uint64_t estimate; };
	const job input[] = {{false, cost(128, 1)}, {false, cost(128, 12)}, {true, cost(8, 1)}, {false, cost(128, 1)}};
	std::array jobs{&input[0], &input[1], &input[2], &input[3]};
	uwp_xmb::order_ppu_jobs(jobs, [](auto x) { return x->resolver; }, [](auto x) { return x->estimate; });
	assert(jobs[0] == &input[2] && jobs[1] == &input[1] && jobs[2] == &input[0] && jobs[3] == &input[3]);

	capture boot, exit_log;
	begin();
	current = {0, 2'000, 3'000, 4'000, 10, 12, 5, 8000};
	std::thread other([] { current.hits = 999; });
	other.join();
	finish(boot, 18'999);
	const std::array<std::uint64_t, 8> expected{18, 2, 3, 4, 10, 12, 5, 8};
	assert(boot.calls == 1 && boot.sample == expected);
	std::thread stop([&] { report(exit_log); });
	stop.join();
	report(exit_log);
	assert(exit_log.calls == 1 && exit_log.sample == expected);

	// New or cancelled launches cannot replay another game's boot totals.
	finish(boot, 123'000);
	begin();
	report(exit_log);
	assert(exit_log.calls == 1 && !current.total && !current.hits && !current.misses);
}
