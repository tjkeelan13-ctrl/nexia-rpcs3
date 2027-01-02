// Heap guard for the Xbox test builds: the console has no page heap or debugger, and an
// intermittent heap corruption shows up ~1.5 s after launch. Every operator new block gets a
// header and a trailing canary; operator delete checks both and, if either was overwritten,
// writes the details and a stack (exe-relative offsets) to LocalState/heap_guard.log, then
// fails fast so a crash dump is taken at the culprit's free instead of somewhere later.

#include <windows.h>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <cstdint>
#include <new>
#include <exception>
#include "uwp_diagnostics.h"
#include "uwp_heap_guard.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace
{
	using namespace uwp_heap;
	static_assert(MEMORY_ALLOCATION_ALIGNMENT >= 16);

	constinit std::atomic<HANDLE> s_log{nullptr};
	static_assert(std::atomic<HANDLE>::is_always_lock_free);
	static_assert(uwp_diagnostics::counter::is_always_lock_free);

	void write_log(const char* text)
	{
		if (const HANDLE log = s_log.load(); log && log != INVALID_HANDLE_VALUE)
		{
			DWORD written;
			WriteFile(log, text, static_cast<DWORD>(std::strlen(text)), &written, nullptr);
			FlushFileBuffers(log);
		}
		OutputDebugStringA(text);
	}

	std::uintptr_t rva(const void* p)
	{
		return reinterpret_cast<std::uintptr_t>(p) - reinterpret_cast<std::uintptr_t>(&__ImageBase);
	}

	[[noreturn]] void report(const char* what, header* h, void* user)
	{
		char buf[2048];
		int n = std::snprintf(buf, sizeof(buf), "heap guard: %s: block %p (user %p), size 0x%zx, allocated from exe+0x%llx, freed from exe+0x%llx\n",
			what, static_cast<void*>(h), user, h->size, static_cast<unsigned long long>(rva(h->caller)),
			static_cast<unsigned long long>(rva(__builtin_return_address(0))));

		// Bytes around the block: header and the start of the user data, then the tail.
		const auto* b = reinterpret_cast<const unsigned char*>(h);
		n += std::snprintf(buf + n, sizeof(buf) - n, "  head:");
		for (int i = 0; i < 64 && n < 1200; i++)
			n += std::snprintf(buf + n, sizeof(buf) - n, " %02x", b[i]);
		if (h->magic == c_magic_live && h->magic_inv == ~c_magic_live && h->size < (1ull << 40))
		{
			const auto* t = static_cast<const unsigned char*>(user) + h->size;
			n += std::snprintf(buf + n, sizeof(buf) - n, "\n  tail:");
			for (int i = -16; i < static_cast<int>(c_tail) && n < 1900; i++)
				n += std::snprintf(buf + n, sizeof(buf) - n, " %02x", t[i]);
		}
		n += std::snprintf(buf + n, sizeof(buf) - n, "\n  stack:");
		void* frames[32];
		const USHORT count = RtlCaptureStackBackTrace(0, 32, frames, nullptr);
		for (USHORT i = 0; i < count && n < 2000; i++)
			n += std::snprintf(buf + n, sizeof(buf) - n, " %llx", static_cast<unsigned long long>(rva(frames[i])));
		std::snprintf(buf + n, sizeof(buf) - n, "\n");
		write_log(buf);
		__fastfail(50); // FAST_FAIL_HEAP_METADATA_CORRUPTION
	}

	void guarded_free(void* p, bool aligned)
	{
		if (const char* error = uwp_heap::release(p, aligned))
			report(error, static_cast<header*>(p) - 1, p);
	}

	void* alloc_or_throw(std::size_t size, std::size_t align, void* caller)
	{
		if (size == 0)
			size = 1;
		for (;;)
		{
			if (void* p = guarded_alloc(size, align, caller))
				return p;
			std::new_handler handler = std::get_new_handler();
			if (!handler)
			{
				char buf[160];
				std::snprintf(buf, sizeof(buf), "heap guard: out of memory: new of %llu bytes (align %llu) from exe+%llx\n",
					static_cast<unsigned long long>(size), static_cast<unsigned long long>(align), static_cast<unsigned long long>(rva(caller)));
				write_log(buf);
				__fastfail(7); // FAST_FAIL_FATAL_APP_EXIT: out of memory, built without exceptions
			}
			handler();
		}
	}
}

// Live operator new bytes and blocks, and the callers holding the most (exe-relative addresses).
extern "C" void uwp_heap_guard_summary(char* buf, std::size_t size, unsigned top)
{
	struct entry { std::uintptr_t caller; std::int64_t bytes, count; };
	entry best[16]{};
	top = top > 16 ? 16 : top;
	const auto overflow = s_overflow.bytes.load(std::memory_order_relaxed);
	auto total = overflow;
	auto blocks = s_overflow.count.load(std::memory_order_relaxed);
	for (auto& slot : s_callers)
	{
		const std::uintptr_t caller = slot.caller.load(std::memory_order_relaxed);
		const std::int64_t bytes = slot.bytes.load(std::memory_order_relaxed);
		const auto count = slot.count.load(std::memory_order_relaxed);
		total += bytes;
		blocks += count;
		if (!caller || top == 0 || bytes <= best[top - 1].bytes)
			continue;
		unsigned i = top - 1;
		for (; i > 0 && best[i - 1].bytes < bytes; i--)
			best[i] = best[i - 1];
		best[i] = {caller, bytes, count};
	}
	int n = std::snprintf(buf, size, "profiled new live %lld MB in %lld blocks (%lld MB other); top callers:",
		static_cast<long long>(total >> 20), static_cast<long long>(blocks), static_cast<long long>(overflow >> 20));
	for (unsigned i = 0; i < top && best[i].caller && n > 0 && static_cast<std::size_t>(n) < size; i++)
		n += std::snprintf(buf + n, size - n, " exe+0x%llx %lld MB/%lld", static_cast<unsigned long long>(rva(reinterpret_cast<void*>(best[i].caller))),
			static_cast<long long>(best[i].bytes >> 20), static_cast<long long>(best[i].count));
}

namespace
{
	// Preserve any runtime handler. No formatting, allocation or stack
	// walking between a termination request and its recovery marker.
	std::terminate_handler previous_terminate{};
	template <std::size_t N>
	void mark(std::uint32_t category, const char (&line)[N]) noexcept
	{
		std::uint32_t unset = 0;
		if (!uwp_diagnostics::native_failure.compare_exchange_strong(unset, category)) return;
		const HANDLE log = s_log.load();
		if (log && log != INVALID_HANDLE_VALUE)
		{
			DWORD written;
			WriteFile(log, line, static_cast<DWORD>(N - 1), &written, nullptr);
		}
		uwp_diagnostics::wake_fatal_monitor();
	}

	[[noreturn]] void record_terminate() noexcept
	{
		mark(5, "native fault: terminate\n");
		if (previous_terminate && previous_terminate != record_terminate) previous_terminate();
		std::abort();
	}
}

extern "C" void uwp_heap_guard_open_log(const wchar_t* path)
{
	s_log = CreateFile2(path, GENERIC_WRITE, FILE_SHARE_READ, CREATE_ALWAYS, nullptr);
	previous_terminate = std::get_terminate();
	std::set_terminate(record_terminate);
}

// Best effort on the faulting thread. One fixed write to the already-open
// file, with no allocation, exception parameters, addresses or stack data.
extern "C" void uwp_record_native_fault(const EXCEPTION_RECORD* record) noexcept
{
	switch (record->ExceptionCode)
	{
	case EXCEPTION_ACCESS_VIOLATION:
	case EXCEPTION_IN_PAGE_ERROR:
		if (record->NumberParameters && record->ExceptionInformation[0] == 8)
			mark(2, "native fault: execution\n");
		else
			mark(1, "native fault: access\n");
		break;
	case EXCEPTION_ILLEGAL_INSTRUCTION:
	case EXCEPTION_PRIV_INSTRUCTION:
		mark(2, "native fault: execution\n");
		break;
	case EXCEPTION_STACK_OVERFLOW:
		mark(3, "native fault: stack\n");
		break;
	default:
		mark(4, "native fault: other\n");
		break;
	}
}

#define RA __builtin_return_address(0)
void* operator new(std::size_t size) { return alloc_or_throw(size, 0, RA); }
void* operator new[](std::size_t size) { return alloc_or_throw(size, 0, RA); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
	return guarded_alloc(size ? size : 1, 0, RA);
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
	return guarded_alloc(size ? size : 1, 0, RA);
}
void operator delete(void* p) noexcept { guarded_free(p, false); }
void operator delete[](void* p) noexcept { guarded_free(p, false); }
void operator delete(void* p, const std::nothrow_t&) noexcept { guarded_free(p, false); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { guarded_free(p, false); }
void operator delete(void* p, std::size_t) noexcept { guarded_free(p, false); }
void operator delete[](void* p, std::size_t) noexcept { guarded_free(p, false); }

// Over-aligned allocations are guarded the same way; a mismatched new/delete pair is reported.
void* operator new(std::size_t size, std::align_val_t al) { return alloc_or_throw(size, static_cast<std::size_t>(al), RA); }
void* operator new[](std::size_t size, std::align_val_t al) { return alloc_or_throw(size, static_cast<std::size_t>(al), RA); }
void* operator new(std::size_t size, std::align_val_t al, const std::nothrow_t&) noexcept
{
	return guarded_alloc(size ? size : 1, static_cast<std::size_t>(al), RA);
}
void* operator new[](std::size_t size, std::align_val_t al, const std::nothrow_t&) noexcept
{
	return guarded_alloc(size ? size : 1, static_cast<std::size_t>(al), RA);
}
void operator delete(void* p, std::align_val_t) noexcept { guarded_free(p, true); }
void operator delete[](void* p, std::align_val_t) noexcept { guarded_free(p, true); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { guarded_free(p, true); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { guarded_free(p, true); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { guarded_free(p, true); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { guarded_free(p, true); }
