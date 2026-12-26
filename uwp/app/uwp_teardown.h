#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string_view>

namespace uwp_teardown
{
	using word = std::uint32_t;
	using stamp = std::uint64_t;
	enum stage : word { idle, scanning, thread_op, destroying, storage, done };
	struct sample
	{
		word phase{}, type{}, family{}, ordinal{}, total{}, age_ms{};
		word peak_type{}, peak_family{}, peak_phase{}, peak_ms{}, elapsed_ms{};
	};

	// Input is the compiler's fixed type spelling from make_typeinfo<T>.
	// No object contents, dynamic labels, addresses or string copies.
	// Family numbers are stable. The secondary key distinguishes individual
	// types in the same family for a given compiler and build.
	constexpr word type_key(std::string_view name) noexcept
	{
		if (name.empty()) return 0;
		word id = 2166136261u;
		for (char c : name) id = (id ^ static_cast<unsigned char>(c)) * 16777619u;
		return id;
	}

	constexpr word family_id(std::string_view name) noexcept
	{
		// Match inner types before generic wrappers such as id_map.
		constexpr std::string_view keys[] = {
			"cell_audio_thread", "vdec_context_reaper", "vdec_context", "video_provider", // 1–4
			"rsx::thread", "rsx::dma_manager", "vk::driver_manager_t", "vk::AsyncTaskScheduler", // 5–8
			"rsx::vblank_thread", "rsx::overlays::display_manager", "ppu_thread", "spu_thread", // 9–12
			"spu_cache", "spu_llvm", "spu_runtime", "jit_module_manager", // 13–16
			"jit_core_allocator", "main_ppu_module", "ppu_function_manager", "ipc_manager", // 17–20
			"id_manager::id_map", "pad_thread", "sysutil_cb_manager", "progress_dialog_server", // 21–24
			"perf_monitor", "disc_change_manager", "hle_locks_t", "lv2_memory_container" // 25–28
		};
		word id = 0;
		for (const auto key : keys)
		{
			++id;
			if (name.find(key) != name.npos) return id;
		}
		return 0;
	}

	namespace detail
	{
		inline stamp now() noexcept
		{
			using namespace std::chrono;
			return static_cast<stamp>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
		}
		inline word ms(stamp n) noexcept { return n / 1000 > UINT32_MAX ? UINT32_MAX : static_cast<word>(n / 1000); }

		// One writer on the main thread. The watchdog never waits for it,
		// including if an object blocks indefinitely or quit is interrupted.
		static_assert(std::atomic<word>::is_always_lock_free && std::atomic<stamp>::is_always_lock_free);
		struct publication
		{
			std::atomic<word> seq{}, phase{}, type{}, family{}, ordinal{}, total{};
			std::atomic<word> peak_type{}, peak_family{}, peak_phase{}, peak_ms{};
			std::atomic<stamp> entered{}, started{};

			void put(const sample& s, stamp since, stamp begin) noexcept
			{
				constexpr auto mo = std::memory_order_relaxed;
				const auto n = seq.load(mo);
				seq.store(n + 1, mo);
				std::atomic_thread_fence(std::memory_order_release);
				phase.store(s.phase, mo);
				type.store(s.type, mo);
				family.store(s.family, mo);
				ordinal.store(s.ordinal, mo);
				total.store(s.total, mo);
				peak_type.store(s.peak_type, mo);
				peak_family.store(s.peak_family, mo);
				peak_phase.store(s.peak_phase, mo);
				peak_ms.store(s.peak_ms, mo);
				entered.store(since, mo);
				started.store(begin, mo);
				seq.store(n + 2, std::memory_order_release);
			}
		};
		inline publication state;
	}

	inline void clear() noexcept { detail::state.put({}, 0, 0); }

	inline sample read() noexcept
	{
		const auto& v = detail::state;
		constexpr auto mo = std::memory_order_relaxed;
		for (unsigned i = 0; i < 3; ++i)
		{
			const auto n = v.seq.load(std::memory_order_acquire);
			if (n & 1) continue;
			sample s{v.phase.load(mo), v.type.load(mo), v.family.load(mo), v.ordinal.load(mo), v.total.load(mo), 0,
				v.peak_type.load(mo), v.peak_family.load(mo), v.peak_phase.load(mo), v.peak_ms.load(mo)};
			const stamp since = v.entered.load(mo), begin = v.started.load(mo);
			std::atomic_thread_fence(std::memory_order_acquire);
			if (n != v.seq.load(mo)) continue;
			if (s.phase == idle) return {};
			const stamp end = s.phase == done ? since : detail::now();
			s.age_ms = detail::ms(end - since);
			s.elapsed_ms = detail::ms(end - begin);
			return s;
		}
		return {};
	}

	// Arm exactly the next clear() in this scope. A nested map being
	// destroyed inside an object cannot displace the outer observation.
	class scope
	{
		inline static thread_local scope* armed{};
		sample current{scanning};
		const stamp begin = detail::now();
		stamp since = begin, longest{};

	public:
		scope() noexcept { armed = this; detail::state.put(current, since, begin); }
		scope(const scope&) = delete;
		scope& operator=(const scope&) = delete;
		~scope() { armed = nullptr; mark(done); }

		static scope* claim(word total) noexcept
		{
			auto* p = armed;
			armed = nullptr;
			if (p) p->current.total = total;
			return p;
		}

		void mark(stage next, word ordinal = 0, std::string_view name = {}) noexcept
		{
			const stamp t = detail::now();
			auto& s = current;
			if ((s.phase == thread_op || s.phase == destroying) && t - since > longest)
			{
				longest = t - since;
				s.peak_phase = s.phase;
				s.peak_type = s.type;
				s.peak_family = s.family;
				s.peak_ms = detail::ms(longest);
			}
			s.phase = next;
			s.ordinal = ordinal;
			s.type = type_key(name);
			s.family = family_id(name);
			since = t;
			detail::state.put(s, since, begin);
		}
	};
}
