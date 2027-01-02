#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace uwp_heap
{
	// Shared with the D3D12 and address-space profilers. Read on startup
	// after some static allocations are already live.
	inline constinit std::atomic<bool> detailed{false};
#ifndef _WIN64
	static_assert(alignof(std::max_align_t) >= 16);
#endif
	constexpr std::uint64_t c_magic_live = 0x4b4f4c4c414d4e57ull; // "WNMALLOK"
	constexpr std::uint64_t c_magic_dead = 0x44414544474e5557ull;
	constexpr unsigned char c_canary = 0xA5;
	constexpr std::size_t c_tail = 16;

	struct alignas(16) header
	{
		std::size_t size;
		void* caller;
		void* raw;       // what malloc returned
		std::uint32_t align; // 0 for plain new
		std::uint32_t ticket; // 0 before profiling, 1..c_slots tracked, c_other overflow
		std::uint64_t magic;
		std::uint64_t magic_inv;
	};
	static_assert(sizeof(header) == 48);

	// Live operator new bytes per caller (open addressing, never removed), for memory logs.
	struct caller_slot
	{
		std::atomic<std::uintptr_t> caller{0};
		std::atomic<std::int64_t> bytes{0};
		std::atomic<std::int64_t> count{0};
	};
	constexpr std::size_t c_slots = 16384;
	constexpr std::uint32_t c_other = c_slots + 1;
	inline constinit caller_slot s_callers[c_slots];
	inline constinit caller_slot s_overflow;

	inline std::uint32_t find_slot(void* caller_ptr)
	{
		// Limit lookup time even when a long session fills the table.
		const std::uintptr_t caller = reinterpret_cast<std::uintptr_t>(caller_ptr);
		if (!caller) return c_other;
		std::size_t i = (caller * 0x9E3779B97F4A7C15ull) >> 50;
		for (std::size_t n = 0; n < 32; n++, i = (i + 1) % c_slots)
		{
			std::uintptr_t cur = s_callers[i].caller.load(std::memory_order_relaxed);
			if (cur == 0 && s_callers[i].caller.compare_exchange_strong(cur, caller, std::memory_order_relaxed))
				return static_cast<std::uint32_t>(i + 1);
			if (cur == caller)
				return static_cast<std::uint32_t>(i + 1);
		}
		return c_other;
	}

	inline void account(std::uint32_t ticket, std::int64_t size, std::int64_t count)
	{
		auto& slot = ticket == c_other ? s_overflow : s_callers[ticket - 1];
		slot.bytes.fetch_add(size, std::memory_order_relaxed);
		slot.count.fetch_add(count, std::memory_order_relaxed);
	}

	inline void* guarded_alloc(std::size_t size, std::size_t align, void* caller)
	{
		const std::size_t a = align > 16 ? align : 16;
		// The Win64 CRT returns 16-byte aligned storage. Only over-aligned
		// blocks need padding, and the header is a multiple of 16 bytes.
		if ((align & (align - 1)) || align > UINT32_MAX) return nullptr;
		const std::size_t overhead = sizeof(header) + c_tail + (a - 16);
		if (size > SIZE_MAX - overhead) return nullptr;
		void* raw = std::malloc(size + overhead);
		if (!raw)
			return nullptr;
		const std::uintptr_t user_addr = (reinterpret_cast<std::uintptr_t>(raw) + sizeof(header) + a - 1) & ~(a - 1);
		auto* user = reinterpret_cast<unsigned char*>(user_addr);
		auto* h = reinterpret_cast<header*>(user) - 1;
		h->size = size;
		h->caller = caller;
		h->raw = raw;
		h->align = static_cast<std::uint32_t>(align); // 0 only for plain new (aligned new may ask for <= 16)
		h->ticket = detailed.load(std::memory_order_relaxed) ? find_slot(caller) : 0;
		h->magic = c_magic_live;
		h->magic_inv = ~c_magic_live;
		std::memset(user + size, c_canary, c_tail);
		if (h->ticket) account(h->ticket, static_cast<std::int64_t>(size), 1);
		return user;
	}

	inline const char* release(void* p, bool aligned)
	{
		if (!p)
			return nullptr;
		auto* h = static_cast<header*>(p) - 1;
		if (h->magic == c_magic_dead && h->magic_inv == ~c_magic_dead)
			return "double delete";
		if (h->magic != c_magic_live || h->magic_inv != ~c_magic_live)
			return "header overwritten (or memory not from operator new)";
		if (h->ticket > c_other)
			return "heap ticket overwritten";
		if (aligned != (h->align != 0))
			return aligned ? "plain new freed by aligned delete" : "aligned new freed by plain delete";
		const auto* tail = static_cast<const unsigned char*>(p) + h->size;
		for (std::size_t i = 0; i < c_tail; i++)
		{
			if (tail[i] != c_canary)
				return "block overrun";
		}
		h->magic = c_magic_dead;
		h->magic_inv = ~c_magic_dead;
		if (h->ticket) account(h->ticket, -static_cast<std::int64_t>(h->size), -1);
		std::free(h->raw);
		return nullptr;
	}
}
