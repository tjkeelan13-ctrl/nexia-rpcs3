#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace uwp_rsx
{
	// The simulation grid and the GPU boundary bitmap can differ in size.
	// Correlate color bindings with guest reads and RSX transfers.
	// A match is evidence of a shared range, not proof of its purpose.
	struct input_trace
	{
		using word = std::uint32_t;
		struct target
		{
			word base{}, bytes{}, width{}, height{}, pitch{}, format{}, binds{};
			bool blit{};
			std::atomic<word> last{}, reads{}, zero_samples{}, uniform_samples{};
			std::atomic<word> candidates{}, protected_binds{}, queued{}, tiled{};
			std::atomic<word> spu_faults{}, ppu_faults{}, other_faults{};
			std::atomic<word> flushed{}, transfer_reads{};
		};

		// One RSX writer publishes immutable range metadata. SPU readers
		// touch only atomic counters and a few words in their own local store.
		std::array<target, 64> targets{};
		std::array<std::atomic<std::uint8_t>, 65536> pages{};
		std::atomic<bool> enabled{};
		std::atomic<word> serial{};
		std::atomic<word> copies_to_main{}, matched_copies{};
		word dropped{};
		// Separate counters for the monitor. RSX-only producer fields below
		// must never be sampled from a running guest on another thread.
		std::atomic<word> near_matches{}, alternate_formats{}, mapped_high{}, renewals{}, missed{}, retagged{}, overflow{};
		std::atomic<word> profile{};

		// RSX-thread totals, consumed after shutdown. Keep these independent
		// of the finite range trace and overlapping blit ownership.
		struct producer_stats
		{
			word binds{}, aliases{}, rearms{}, lookups{}, inline_ready{}, unavailable{}, skipped{};
			std::uint64_t max_inline_us{};

			void lookup(bool missed, bool ready, std::uint64_t elapsed)
			{
				++lookups;
				if (!ready) ++unavailable;
				else if (missed)
				{
					++inline_ready;
					if (elapsed > max_inline_us) max_inline_us = elapsed;
				}
			}
		} producer{};

		// Called before launching any render or guest workers.
		void begin(std::string_view title, word settings = 0)
		{
			enabled = false;
			producer = {};
			profile = settings;
			near_matches = alternate_formats = mapped_high = renewals = missed = retagged = overflow = 0;
			if (title != "BCUS98148") return;
			serial = dropped = 0;
			copies_to_main = matched_copies = 0;
			for (auto& page : pages) page.store(0, std::memory_order_relaxed);
			for (auto& t : targets)
			{
				t.binds = 0;
				t.last = t.reads = t.zero_samples = t.uniform_samples = 0;
				t.candidates = t.protected_binds = t.queued = t.tiled = 0;
				t.spu_faults = t.ppu_faults = t.other_faults = 0;
				t.flushed = t.transfer_reads = 0;
			}
			enabled = true;
		}

		void bind(word base, word w, word h, word pitch, word bpp, word format, bool blit)
		{
			if (!enabled.load(std::memory_order_relaxed)) return;
			const bool small = !blit && w == 128 && h == 72 && bpp == 4 && base >= 0x10000u && base < 0xc0000000u;
			if (small)
			{
				near_matches.fetch_add(1, std::memory_order_relaxed);
				if (format != 8 || pitch != 512)
					alternate_formats.fetch_add(1, std::memory_order_relaxed);
			}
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
				if (small && format == 8 && pitch == 512)
					t.candidates.fetch_add(1, std::memory_order_relaxed);
				t.last.store(now, std::memory_order_release);
				for (word page = base >> 16; page <= ((base + bytes - 1) >> 16); ++page)
					pages[page].store(static_cast<std::uint8_t>(i + 1), std::memory_order_release);
				return;
			}
			++dropped;
			if (small) overflow.fetch_add(1, std::memory_order_relaxed);
		}

		// Keep the fast page lookup for SPU transfers. Two adjacent 36 KiB
		// surfaces can share a 64 KiB page. If the newest binding on that
		// page misses the requested byte, use the most recent covering
		// range. Read immutable fields only after publication via last.
		target* owner(word addr)
		{
			const auto id = pages[addr >> 16].load(std::memory_order_acquire);
			if (!id) return nullptr;
			auto& head = targets[id - 1];
			if (addr - head.base < head.bytes) return &head;
			// Compare publication stamps directly. An RSX rebind can race
			// the scan and be newer than an earlier snapshot of serial.
			word latest = 0;
			target* result = nullptr;
			for (auto& t : targets)
			{
				const word bound = t.last.load(std::memory_order_acquire);
				if (!bound || addr - t.base >= t.bytes ||
					(result && static_cast<std::int32_t>(bound - latest) <= 0)) continue;
				latest = bound;
				result = &t;
			}
			return result;
		}

		// The two small shared color surfaces are rendered directly into
		// mapped main memory. .73's larger local targets showed no guest
		// read faults. Leave them on the ordinary GPU path. Sample count,
		// native scale and storage range are checked by the renderer.
		static constexpr bool shared_input(word base, word w, word h, word pitch, word bpp, word format)
		{
			return w == 128 && h == 72 && pitch == 512 && bpp == 4 && format == 8 &&
				base >= 0x10000u && base <= 0x40000000u - 512 * 72;
		}

		// The guest may change its color mask without rebinding. Only the
		// real attachment slots protected in this pass can produce an input.
		template <std::size_t N>
		static constexpr bool writes_input(const std::array<bool, N>& writable,
			const std::array<std::uint8_t, N>& slots, word count)
		{
			for (word i = 0; i < count; ++i)
				if (writable[slots[i]]) return true;
			return false;
		}

		// Keep the tested .74 range. Accept relocated buffers only when both
		// ends round-trip through consecutive RSX IO mappings. A 36 KiB
		// surface crosses at most one 1 MiB page boundary.
		template <class Map>
		static bool relocated(const Map& map, word base, word w, word h, word pitch, word bpp, word format)
		{
			constexpr word tail = 512 * 72 - 1;
			if (base < 0x40000000u - tail || base >= 0xc0000000u - tail ||
				!shared_input(0x10000u, w, h, pitch, bpp, format)) return false;
			const word io = map.io[base >> 20];
			if (io & 0xfffffu) return false;
			const word start = io | (base & 0xfffffu);
			if (start > 0xffffffffu - tail) return false;
			const word last_io = map.io[(base + tail) >> 20];
			return last_io == ((start + tail) & 0xfff00000u) &&
				map.get_addr(start) == base && map.get_addr(start + tail) == base + tail;
		}

		bool writeback(word base, word w, word h, word pitch, word bpp, word format, bool mapped = false)
		{
			if (!enabled.load(std::memory_order_relaxed)) return false;
			// X8R8G8B8 variants are diagnostic candidates only. No extra
			// protection, readback or synchronous compilation for them.
			if (!shared_input(base, w, h, pitch, bpp, format) &&
				!(mapped && base >= 0x40000000u - (512 * 72 - 1) && base <= 0xc0000000u - 512 * 72 &&
					shared_input(0x10000u, w, h, pitch, bpp, format)))
			{
				if ((format == 4 || format == 5) && shared_input(base, w, h, pitch, bpp, 8))
					++producer.aliases;
				return false;
			}
			if (mapped) mapped_high.fetch_add(1, std::memory_order_relaxed);
			++producer.binds;
			if (auto* t = color_range(base, pitch * h, pitch); t && t->base == base && t->bytes == pitch * h)
				t->protected_binds.fetch_add(1, std::memory_order_relaxed);
			return true;
		}

		// Count commands recorded for actual framebuffer downloads separately
		// from bindings and SPU reads. A later blit or alias may supersede a
		// mapping. Never use this best-effort lookup to decide what to protect.
		target* color_range(word addr, word size, word pitch)
		{
			auto* t = owner(addr);
			if (!t || !size || t->blit || pitch != t->pitch || size > t->bytes - (addr - t->base)) return nullptr;
			return t;
		}

		void complete(word addr, word size, word pitch)
		{
			if (!enabled.load(std::memory_order_relaxed)) return;
			if (auto* t = color_range(addr, size, pitch))
				t->flushed.fetch_add(1, std::memory_order_relaxed);
		}

		// Count the independent NV0039 path, which can stage GPU inputs in
		// main memory without a direct SPU read from the original surface.
		void transfer(word source, word size, word dest)
		{
			if (!enabled.load(std::memory_order_relaxed) || source < 0xc0000000u || source >= 0xd0000000u ||
				dest < 0x10000u || dest >= 0x40000000u || !size || size > 0x100000u) return;
			copies_to_main.fetch_add(1, std::memory_order_relaxed);
			if (auto* t = owner(source); t && size <= t->bytes - (source - t->base))
			{
				t->transfer_reads.fetch_add(1, std::memory_order_relaxed);
				matched_copies.fetch_add(1, std::memory_order_relaxed);
			}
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
			auto* t = owner(addr);
			if (!t || t->blit || !t->protected_binds.load(std::memory_order_relaxed)) return;
			(spu ? t->spu_faults : ppu ? t->ppu_faults : t->other_faults).fetch_add(1, std::memory_order_relaxed);
		}

		void get(word addr, word size, const std::uint8_t* local)
		{
			if (size < 128 || !enabled.load(std::memory_order_relaxed)) return;
			auto* bound = owner(addr);
			if (!bound) return;
			auto& t = *bound;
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
