#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace uwp_rsx
{
	// LBP1 uses three 256 x 128 fluid grids. Their physical layout is unknown.
	// Correlate recent color bindings and blits with completed SPU GETs.
	// A match is evidence of a shared range, not proof of its purpose.
	struct input_trace
	{
		using word = std::uint32_t;
		struct target
		{
			word base{}, bytes{}, width{}, height{}, pitch{}, format{}, binds{};
			bool blit{};
			std::atomic<word> last{}, reads{}, zero_samples{}, uniform_samples{};
			std::atomic<word> protected_binds{}, queued{}, tiled{};
			std::atomic<word> spu_faults{}, ppu_faults{}, other_faults{};
		};

		// One RSX writer publishes immutable range metadata. SPU readers
		// touch only atomic counters and a few words in their own local store.
		std::array<target, 64> targets{};
		std::array<std::atomic<std::uint8_t>, 65536> pages{};
		std::atomic<bool> enabled{};
		bool sync_inputs{};
		std::atomic<word> serial{};
		word dropped{};

		// Called before launching any render or guest workers.
		void begin(std::string_view title, bool classic = false)
		{
			enabled = false;
			sync_inputs = false;
			if (title != "BCUS98148") return;
			sync_inputs = !classic;
			serial = dropped = 0;
			for (auto& page : pages) page.store(0, std::memory_order_relaxed);
			for (auto& t : targets)
			{
				t.binds = 0;
				t.last = t.reads = t.zero_samples = t.uniform_samples = 0;
				t.protected_binds = t.queued = t.tiled = 0;
				t.spu_faults = t.ppu_faults = t.other_faults = 0;
			}
			enabled = true;
		}

		void bind(word base, word w, word h, word pitch, word bpp, word format, bool blit)
		{
			if (!enabled.load(std::memory_order_relaxed)) return;
			const word now = serial.load(std::memory_order_relaxed) + 1;
			serial.store(now, std::memory_order_relaxed);
			if (!base || w < 64 || h < 48 || w > 1024 || h > 512 || !bpp || bpp > 16 ||
				pitch < w * bpp || pitch > 16384 || w * h > 256 * 1024) return;
			const word bytes = pitch * (h - 1) + w * bpp;
			if (bytes > 1024 * 1024 || base > 0xffffffffu - (bytes - 1)) return;

			// Reserve half the entries for grid-sized buffers and packed layers.
			const bool grid = w % 256 == 0 && h % 128 == 0;
			const unsigned start = grid ? 0 : 32;
			for (unsigned i = start; i < start + 32; ++i)
			{
				auto& t = targets[i];
				if (!t.binds)
				{
					t.base = base;
					t.width = w;
					t.height = h;
					t.pitch = pitch;
					t.bytes = bytes;
					t.format = format;
					t.blit = blit;
				}
				else if (t.base != base || t.width != w || t.height != h || t.pitch != pitch ||
					t.bytes != bytes || t.format != format || t.blit != blit) continue;
				++t.binds;
				t.last.store(now, std::memory_order_relaxed);
				for (word page = base >> 16; page <= ((base + bytes - 1) >> 16); ++page)
					pages[page].store(static_cast<std::uint8_t>(i + 1), std::memory_order_release);
				return;
			}
			++dropped;
		}

		// Only the two tightly packed color layouts seen in the US disc trace.
		// The binding's sample count, scale and exact storage range are checked
		// separately, before the cache locks the surface. Never force a copy.
		bool writeback(word base, word w, word h, word pitch, word bpp, word format)
		{
			if (!enabled.load(std::memory_order_relaxed) || !sync_inputs ||
				!((w == 256 && h == 128) || (w == 512 && h == 256)) ||
				bpp != 4 || format != 8 || pitch != 4 * w || base < 0xc0000000u ||
				base > 0xd0000000u - pitch * h) return false;
			if (auto* t = color_range(base, pitch * h, pitch); t && t->base == base && t->bytes == pitch * h)
				t->protected_binds.fetch_add(1, std::memory_order_relaxed);
			return true;
		}

		// Count commands recorded for actual framebuffer downloads separately
		// from bindings and SPU reads. A later blit or alias may supersede a
		// mapping. Never use this best-effort lookup to decide what to protect.
		target* color_range(word addr, word size, word pitch)
		{
			const auto id = pages[addr >> 16].load(std::memory_order_acquire);
			if (!id || !size) return nullptr;
			auto& t = targets[id - 1];
			const word offset = addr - t.base;
			if (t.blit || pitch != t.pitch || offset >= t.bytes || size > t.bytes - offset) return nullptr;
			return &t;
		}

		void download(word addr, word size, word pitch, bool tiled)
		{
			if (!enabled.load(std::memory_order_relaxed)) return;
			if (auto* t = color_range(addr, size, pitch))
			{
				t->queued.fetch_add(1, std::memory_order_relaxed);
				if (tiled) t->tiled.fetch_add(1, std::memory_order_relaxed);
			}
		}

		// Inline LLVM GETs bypass the C++ transfer callback. Classify the
		// first protected read, without touching faulting memory or logging
		// from the exception handler. Repeated reads may no longer fault.
		void read_fault(word addr, bool spu, bool ppu)
		{
			const auto id = pages[addr >> 16].load(std::memory_order_acquire);
			if (!id) return;
			auto& t = targets[id - 1];
			if (t.blit || addr - t.base >= t.bytes || !t.protected_binds.load(std::memory_order_relaxed)) return;
			(spu ? t.spu_faults : ppu ? t.ppu_faults : t.other_faults).fetch_add(1, std::memory_order_relaxed);
		}

		void get(word addr, word size, const std::uint8_t* local)
		{
			if (size < 128 || !enabled.load(std::memory_order_relaxed)) return;
			const auto id = pages[addr >> 16].load(std::memory_order_acquire);
			if (!id) return;
			auto& t = targets[id - 1];
			const word offset = addr - t.base;
			if (offset >= t.bytes || size > t.bytes - offset ||
				serial.load(std::memory_order_relaxed) - t.last.load(std::memory_order_relaxed) > 64) return;

			// Don't access guest RAM again or retain any of its contents.
			word a, b, c, d;
			std::memcpy(&a, local, 4);
			std::memcpy(&b, local + (size / 3 & ~3u), 4);
			std::memcpy(&c, local + (size * 2 / 3 & ~3u), 4);
			std::memcpy(&d, local + size - 4, 4);
			t.reads.fetch_add(1, std::memory_order_relaxed);
			if (!(a | b | c | d)) t.zero_samples.fetch_add(1, std::memory_order_relaxed);
			else if (a == b && b == c && c == d) t.uniform_samples.fetch_add(1, std::memory_order_relaxed);
		}
	};

	inline input_trace inputs;
}
