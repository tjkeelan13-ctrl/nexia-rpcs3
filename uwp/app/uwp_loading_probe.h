#pragma once

#include "uwp_guest_progress.h"
#include <algorithm>
#include <atomic>
#include <iterator>
#include <cstdint>
#include <array>
#include <span>

namespace uwp_loading_probe
{
	using word = std::uint32_t;
	using instant = std::uint64_t;
	using sample = std::array<word, 3>;
	using detail = std::array<word, 16>;

	// Guest socket operation timings, including scheduler waits. A poll
	// timeout can be normal idle time. Never inspect addresses or payloads.
	enum class net_op { connect, receive, send, wait };
	struct network_window
	{
		std::atomic<instant> received{}, sent{};
		// Keep the result and elapsed time of the same connect together.
		// Only a numeric guest status is retained, never an endpoint.
		std::atomic<word> slow_connect{};
		void connected(instant ms, std::int32_t result, bool waited)
		{
			if (ms < 100) return;
			const auto duration = static_cast<word>((std::min)(ms, instant{65535}));
			const auto error = result < 0 ? (std::min)(0u - static_cast<word>(result), 16383u) : 0u;
			const word sample = (duration << 16) | (word{waited} << 15) | (word{result < 0} << 14) | error;
			auto old = slow_connect.load(std::memory_order_relaxed);
			while (old < sample && !slow_connect.compare_exchange_weak(old, sample, std::memory_order_relaxed)) {}
		}

		word connection(bool consume)
		{
			return consume ? slow_connect.exchange(0, std::memory_order_relaxed) :
				slow_connect.load(std::memory_order_relaxed);
		}
		std::atomic<word> connecting{}, receiving{}, sending{}, waiting{}, expired{}, slow{}, empty{}, failed{};

		void observe(net_op op, instant duration_ms, std::int32_t result, bool would_block = false)
		{
			const auto order = std::memory_order_relaxed;
			auto& peak = op == net_op::wait ? waiting : op == net_op::receive ? receiving :
				op == net_op::connect ? connecting : sending;
			const word duration = static_cast<word>((std::min)(duration_ms, instant{65535}));
			auto old = peak.load(order);
			while (duration > old && !peak.compare_exchange_weak(old, duration, order)) {}
			if (op == net_op::wait)
			{
				if (!result) expired.fetch_add(1, order);
				return;
			}
			if (duration >= 100) slow.fetch_add(1, order);
			if (would_block) empty.fetch_add(1, order);
			else if (result < 0) failed.fetch_add(1, order);
			else if (result > 0 && op != net_op::connect)
				(op == net_op::receive ? received : sent).fetch_add(static_cast<word>(result), order);
		}

		std::array<word, 4> snapshot(bool consume)
		{
			const auto read = [consume](auto& field)
			{
				return consume ? field.exchange(0, std::memory_order_relaxed) : field.load(std::memory_order_relaxed);
			};
			const auto kib = [&](auto& field)
			{
				const auto bytes = read(field);
				return static_cast<word>((std::min)(bytes / 1024 + (bytes % 1024 != 0), instant{65535}));
			};
			const auto count = [&](auto& field) { return (std::min)(255u, read(field)); };
			return {kib(received) | (kib(sent) << 16), read(receiving) | (read(sending) << 16),
				read(connecting) | (read(waiting) << 16),
				count(expired) | (count(slow) << 8) | (count(empty) << 16) | (count(failed) << 24)};
		}
	};
	inline network_window network;

	// A one-second comparison misses a draw disappearing for one flip.
	// Look for an A-B-A luma change at the same locations. Keep only
	// two tiny grids locally and report counts, never sample values.
	struct flash_probe
	{
		enum event : word { none, checked, reversal, with_skip };
		std::array<std::uint8_t, 12 * 8> older{}, prior{};
		instant last{};
		word session{}, w{}, h{}, history{};
		bool prior_skip{};

		event sample(word epoch, instant now, word width, word height, std::span<const std::uint8_t> bgra, bool skipped)
		{
			if (width < 12 || height < 8 || width > 8192 || height > 8192 ||
				bgra.size() != instant{width} * height * 4)
			{
				history = 0;
				return none;
			}
			if (session != epoch || width != w || height != h || now < last || now - last > 125)
				history = 0;
			session = epoch;
			last = now;
			w = width;
			h = height;
			unsigned changed = 0;
			for (unsigned y = 0; y < 8; ++y)
			for (unsigned x = 0; x < 12; ++x)
			{
				const auto offset = 4u * (((2*y + 1)*height / 16) * width + (2*x + 1)*width / 24);
				const auto i = y * 12 + x;
				const int c = (bgra[offset] + 2*bgra[offset+1] + bgra[offset+2]) / 4;
				const int a = older[i], b = prior[i];
				changed += (b >= a + 40 || b + 40 <= a) && c <= a + 12 && c + 12 >= a;
				older[i] = prior[i];
				prior[i] = static_cast<std::uint8_t>(c);
			}
			const auto result = changed < 4 ? checked : prior_skip ? with_skip : reversal;
			prior_skip = skipped;
			if (history < 2) { ++history; return none; }
			return result;
		}
	};

	// Animated loading screens can keep flipping at 30 Hz indefinitely.
	// At most once per second, compare a sparse grid of luminance values
	// against the previous frame sampled. Only the category is reported.
	struct picture_probe
	{
		enum change : word { none, still, local, broad };
		std::array<std::uint8_t, 24 * 14> prior{};
		instant last{};
		word session{}, w{}, h{};

		change sample(word epoch, instant now, word width, word height, std::span<const std::uint8_t> bgra)
		{
			if (width < 24 || height < 14 || width > 8192 || height > 8192 ||
				bgra.size() != instant{width} * height * 4) return none;
			const bool same = session == epoch && width == w && height == h && now >= last;
			if (same && now - last < 1000) return none;
			const bool compare = same && now - last <= 2500;
			last = now;
			session = epoch;
			w = width;
			h = height;
			unsigned changed = 0;
			for (unsigned y = 0; y < 14; ++y)
			for (unsigned x = 0; x < 24; ++x)
			{
				const auto offset = 4u * (((2*y + 1)*height / 28) * width + (2*x + 1)*width / 48);
				const int luma = (bgra[offset] + 2*bgra[offset+1] + bgra[offset+2]) / 4;
				auto& saved = prior[24*y + x];
				changed += luma > saved + 12 || saved > luma + 12;
				saved = static_cast<std::uint8_t>(luma);
			}
			return !compare ? none : !changed ? still : changed < 34 ? local : broad;
		}
	};

	// Keep the first five minutes at 1 Hz, then continue at most once
	// every two seconds so later animated level loads remain observable.
	inline std::atomic<word> pending{};
	inline std::atomic<instant> extra{};
	static_assert(std::atomic<instant>::is_always_lock_free);
	inline std::atomic<instant> started{};

	inline void begin(instant now)
	{
		pending.store(0, std::memory_order_relaxed);
		extra.store(0, std::memory_order_relaxed);
		started.store(now, std::memory_order_release);
	}

	inline bool due(instant now, instant& next)
	{
		const auto start = started.load(std::memory_order_acquire);
		if (now < next || now < start) return false;
		next = now + (now - start < 300'000 ? 1'000 : 2'000);
		return true;
	}

	inline bool np_call(std::string_view function)
	{
		// Offline trophy and other NP calls aren't evidence of networking.
		if (function.starts_with('_')) function.remove_prefix(1);
		return function.starts_with("sceNp");
	}

	inline void observe(uwp_guest_progress::sample& blocked, std::string_view function)
	{
		if (!np_call(function)) ++uwp_guest_progress::group(blocked, function);
	}

	// One producer and one frame reader. Each set is drained independently.
	// Detail holds 4 bits per count. Each successful observation increments
	// a subset once, so capping its denominator also bounds every subset.
	// Only the separate try-lock miss count can advance without a sample.
	inline void add(instant bits, unsigned shift)
	{
		constexpr auto order = std::memory_order_relaxed;
		auto n = extra.load(order);
		while (((n >> shift) & 15u) < 15u && !extra.compare_exchange_weak(n, n + bits, order)) {}
	}

	inline void busy()
	{
		add(instant{1} << 36, 36);
	}

	inline void publish(const uwp_guest_progress::sample& blocked)
	{
		constexpr auto order = std::memory_order_relaxed;
		const auto bits = 1u | (blocked.ppu_file ? 1u << 10 : 0u) | (blocked.ppu_net ? 1u << 20 : 0u);
		auto n = pending.load(order);
		while ((n & 1023u) < 1023u && !pending.compare_exchange_weak(n, n + bits, order)) {}

		const bool flags[] = {true, !!blocked.ppu_sync, !!blocked.ppu_event, !!blocked.ppu_timer,
			!!blocked.ppu_media, !!blocked.ppu_gpu, !!blocked.ppu_other, blocked.ppu_wait && !blocked.ppu_ready,
			blocked.spu_wait && !blocked.spu_ready, false, !!blocked.ppu_file, !!blocked.ppu_net,
			!!blocked.ppu_ready, !!blocked.spu_ready, !!(blocked.motion & uwp_guest_progress::ppu_changed),
			!!(blocked.motion & uwp_guest_progress::spu_changed)};
		instant mask = 0;
		static_assert(std::size(flags) == detail{}.size());
		for (unsigned i = 0; i < std::size(flags); ++i) mask |= instant{flags[i]} << (4 * i);
		add(mask, 0);
	}

	inline detail take_detail()
	{
		constexpr auto order = std::memory_order_relaxed;
		if (!extra.load(order)) return {};
		const auto n = extra.exchange(0, order);
		detail out{};
		for (unsigned i = 0; i < out.size(); ++i) out[i] = (n >> (4 * i)) & 15u;
		return out;
	}

	// Samples, samples with a file/save wait, samples with a network wait.
	// More than one condition can occur in a sample. No names or IDs leave.
	inline sample take()
	{
		if (!pending.load(std::memory_order_relaxed)) return {};
		const auto n = pending.exchange(0, std::memory_order_relaxed);
		return {n & 1023u, (n >> 10) & 1023u, (n >> 20) & 1023u};
	}
}
