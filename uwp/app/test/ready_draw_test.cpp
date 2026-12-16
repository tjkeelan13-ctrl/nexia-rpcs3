#include "uwp_ready_draw.h"
#include <cassert>
#include <map>

int main()
{
	using uwp_work::ready_draw;
	int yields = 0, checks = 0;
	std::map<int,int> live;
	int* result = nullptr;
	const auto lookup = [&]() -> int*
	{
		++checks;
		auto i = live.find(100);
		return i == live.end() ? nullptr : &i->second;
	};
	const auto give_up = [&] { ++yields; };
	ready_draw{}.retry(result, lookup, give_up);
	assert(!result && yields == 1 && !checks);
	ready_draw{}.retry(result, lookup, [&]
	{
		++yields;
		live[101] = 42;
		++ready_draw::published;
	});
	assert(!result && yields == 2 && checks == 1);
	ready_draw{}.retry(result, lookup, [&]
	{
		++yields;
		std::thread compiler([&] { live[100] = 29; ++ready_draw::published; });
		compiler.join();
	});
	assert(result && *result == 29 && yields == 3 && checks == 2 && ready_draw::recovered == 1);
	ready_draw{}.retry(result, lookup, give_up);
	assert(yields == 3 && checks == 2);
	result = nullptr;
	ready_draw before_trim;
	++ready_draw::published;
	live.clear();
	before_trim.retry(result, lookup, give_up);
	assert(!result && yields == 4 && checks == 3 && ready_draw::recovered == 1);
}
