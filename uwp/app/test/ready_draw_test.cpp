#include "uwp_ready_draw.h"
#include <cassert>
#include <chrono>
#include <map>
#include <mutex>
#include <vector>

namespace
{
	struct stage
	{
		std::mutex& stripe;
		std::vector<char>& order;
		char name;
		int result;
		std::atomic<bool>* done = nullptr;

		int compile()
		{
			order.push_back(name);
			if (done) done->store(true);
			return result;
		}

		int compile_once()
		{
			std::lock_guard guard(stripe);
			return compile();
		}

		bool try_compile_once(int& module)
		{
			std::unique_lock guard(stripe, std::try_to_lock);
			if (!guard) return false;
			module = compile();
			return true;
		}
	};

	void stage_order()
	{
		std::mutex first, second;
		std::vector<char> order;
		int modules[2] = {-1, -1};
		stage vertex{first, order, 'V', 12}, fragment{first, order, 'F', 34};
		// Two different shaders can hash to the same non-recursive mutex.
		assert(uwp_work::compile_draw_stages(vertex, fragment, modules));
		assert((order == std::vector<char>{'V', 'F'}));
		assert(modules[0] == 12 && modules[1] == 34);

		// A failed attempt cannot publish a pair or start a second stage.
		order.clear();
		vertex.result = 0;
		assert(!uwp_work::compile_draw_stages(vertex, fragment, modules));
		assert((order == std::vector<char>{'V'}));
		assert(!modules[0]);
		order.clear();
		vertex.result = 12;
		fragment.result = 0;
		assert(!uwp_work::compile_draw_stages(vertex, fragment, modules));
		assert((order == std::vector<char>{'V', 'F'}));
		assert(modules[0] == 12 && !modules[1]);

		// Hold the vertex lock until the independent stage has made progress.
		order.clear();
		vertex.result = 56;
		std::atomic<bool> done{};
		stage independent{second, order, 'F', 78, &done};
		std::unique_lock busy(first);
		std::thread worker([&] { assert(uwp_work::compile_draw_stages(vertex, independent, modules)); });
		const auto timeout = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!done.load() && std::chrono::steady_clock::now() < timeout) std::this_thread::yield();
		busy.unlock();
		worker.join();
		assert((order == std::vector<char>{'F', 'V'}));
		assert(modules[0] == 56 && modules[1] == 78);

		// A failed fragment should not block on the occupied vertex stripe.
		order.clear();
		independent.result = 0;
		busy.lock();
		std::thread rejected([&] { assert(!uwp_work::compile_draw_stages(vertex, independent, modules)); });
		rejected.join();
		busy.unlock();
		assert((order == std::vector<char>{'F'}));
	}
}

int main()
{
	stage_order();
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

	static_assert(uwp_work::yield_on_miss(false, false, 27));
	static_assert(uwp_work::yield_on_miss(true, true, 27));
	static_assert(uwp_work::yield_on_miss(true, false, 0));
	static_assert(uwp_work::yield_on_miss(true, false, 1));
	static_assert(!uwp_work::yield_on_miss(true, false, 2));
	static_assert(uwp_work::yield_on_miss(true, false, 32));
	unsigned handoffs = 0;
	for (unsigned i = 0; i < 128; ++i)
		handoffs += uwp_work::yield_on_miss(true, false, i);
	assert(handoffs == 5);
	ready_draw no_yield;
	live[100] = 61;
	++ready_draw::published;
	no_yield.retry(result, lookup, [&]
	{
		if (uwp_work::yield_on_miss(true, false, 27)) ++yields;
	});
	assert(result && *result == 61 && yields == 4 && checks == 4 && ready_draw::recovered == 2);
}
