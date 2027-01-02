#include "uwp_heap_guard.h"
#include <array>
#include <cassert>
#include <thread>

int main()
{
	using namespace uwp_heap;
	int origin{};
	assert(!detailed && !release(nullptr, false));
	assert(!guarded_alloc(SIZE_MAX, 0, &origin));
	assert(!guarded_alloc(SIZE_MAX - 64, 4096, &origin));
	assert(!guarded_alloc(1, 24, &origin));
	assert(!guarded_alloc(1, std::size_t{1} << 32, &origin));
	for (unsigned align : {0, 1, 8, 16, 32, 64, 128, 4096})
	{
		for (unsigned size : {1, 7, 16, 33, 512, 8193})
		{
			void* p = guarded_alloc(size, align, &origin);
			assert(p && !(reinterpret_cast<std::uintptr_t>(p) % (align < 16 ? 16 : align)));
			auto* h = static_cast<header*>(p) - 1;
			assert(!h->ticket && h->caller == &origin);
			std::memset(p, 0xcd, size);
			assert(release(p, !align));
			auto& end = static_cast<unsigned char*>(p)[size + c_tail - 1];
			end ^= 1;
			assert(release(p, align != 0));
			end ^= 1;
			h->magic_inv ^= 1;
			assert(release(p, align != 0));
			h->magic_inv ^= 1;
			h->ticket = c_other + 1;
			assert(release(p, align != 0));
			h->ticket = 0;
			assert(!release(p, align != 0));
		}
	}
	for (const auto& slot : s_callers) assert(!slot.caller);
	// Startup allocations can outlive the settings read. Also exercise
	// simultaneous first use of one caller, then free on another thread.
	void* early = guarded_alloc(11, 0, &origin);
	detailed = true;
	assert(!release(early, false));
	std::array<std::thread, 8> workers;
	std::array<void*, 512> blocks{};
	for (unsigned i = 0; i < workers.size(); ++i)
		workers[i] = std::thread([&, i] {
			for (unsigned j = i; j < blocks.size(); j += workers.size())
				blocks[j] = guarded_alloc(37, 64, &origin);
		});
	for (auto& t : workers) t.join();
	auto& tracked = s_callers[find_slot(&origin) - 1];
	assert(tracked.count == 512 && tracked.bytes == 37 * 512);
	for (void* p : blocks) assert(!release(p, true));
	assert(!tracked.count && !tracked.bytes && !s_overflow.count);
	// An exhausted diagnostic table must have bounded lookup, and
	// unlabelled blocks must still balance through cross-mode frees.
	for (auto& slot : s_callers) slot.caller = reinterpret_cast<std::uintptr_t>(&origin);
	void* extra = guarded_alloc(19, 0, &blocks);
	assert(s_overflow.bytes == 19 && s_overflow.count == 1);
	detailed = false;
	assert(!release(extra, false));
	assert(!s_overflow.bytes && !s_overflow.count);
}
