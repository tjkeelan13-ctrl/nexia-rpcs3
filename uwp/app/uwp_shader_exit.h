#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>

namespace uwp_shader_exit
{
	using word = std::uint32_t;
	using wide = std::uint64_t;
	enum flag : word
	{
		blocked = 1u << 27, write_failed = 1u << 28, memory_stop = 1u << 29,
		snapshot_failed = 1u << 30, complete = 1u << 31
	};

	struct summary
	{
		wide avoided_bytes{}, saved_bytes{};
		word saved_banks{}, failures{};
		wide snapshot_ms{}, quota_ms{}, commit_ms{};
	};

	// One publication after the last attempted pack. A shutdown sample
	// must never mix the byte counts from one session with another's time.
	class report
	{
		static_assert(std::atomic<wide>::is_always_lock_free);
		std::atomic<wide> value{};
		std::atomic<word> phase_times{};
		static constexpr word kib(wide bytes)
		{
			return static_cast<word>((std::min)(bytes / 1024 + (bytes % 1024 != 0), wide{65535}));
		}

	public:
		void reset() noexcept { value.store(0, std::memory_order_release); }

		void publish(summary s, wide ms) noexcept
		{
			const word sizes = kib(s.avoided_bytes) | (kib(s.saved_bytes) << 16);
			const word status = complete | (s.failures & 0x78000000u) |
				((std::min)(s.saved_banks, word{7}) << 24) | static_cast<word>((std::min)(ms, wide{0xffffff}));
			const auto commits = s.commit_ms / 8 + (s.commit_ms % 8 != 0);
			phase_times.store(static_cast<word>((std::min)(s.snapshot_ms, wide{1023}) |
				((std::min)(s.quota_ms, wide{1023}) << 10) | ((std::min)(commits, wide{4095}) << 20)),
				std::memory_order_relaxed);
			value.store(sizes | (wide{status} << 32), std::memory_order_release);
		}

		// Only one completed pass per renderer. Reset hides the last
		// breakdown until this session publishes its own completed status.
		word phases() const noexcept
		{
			return value.load(std::memory_order_acquire) ? phase_times.load(std::memory_order_relaxed) : 0;
		}

		std::array<word, 2> read() const noexcept
		{
			const auto sample = value.load(std::memory_order_relaxed);
			return {static_cast<word>(sample), static_cast<word>(sample >> 32)};
		}
	};

	inline report stats;
}
