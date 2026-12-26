#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>

namespace uwp_protected_park
{
	using word = std::uint32_t;
	using us = std::uint64_t;
	enum class path : word { ordinary, reactive, preventive, probe };

	// Allow for a ~90 ms scheduling slip and a 10 ms callback. Multi-port
	// mixing preserves the guest media clock, so even a higher configured
	// target does not imply a deeper queue. Require a live audible writer.
	// Single-port polling also needs an observed late return or wake.
	inline constexpr bool eligible(us queued, bool audible, bool multi, bool stressed_poll, bool full)
	{
		return queued < 100'000 && audible && !full && (multi || stressed_poll);
	}

	// inFamous can miss the regular mixer wake even with more than
	// 100 ms buffered. Protect the sleep once a lone polling writer has
	// supplied a continuous audible run, never for a tag recheck.
	inline constexpr bool regular_stream(bool infamous, word port, word run, bool full)
	{
		return infamous && port && !(port & (port - 1)) && run >= 4 && !full;
	}

	struct observations
	{
		std::atomic<us> parks{};
		std::atomic<word> worst{};

		void record(path kind, us slip, us queued)
		{
			if (kind == path::preventive)
				parks.fetch_add(1 + (us{slip >= 2'000} << 32), std::memory_order_relaxed);
			if (slip < 2'000) return;

			// Keep the depth and wait type from the same wake as the peak.
			const auto late = static_cast<word>((std::min)(slip / 10, us{65535}));
			const auto depth = static_cast<word>((std::min)(queued / 100, us{16383}));
			const word event = (late << 16) | (static_cast<word>(kind) << 14) | depth;
			auto old = worst.load(std::memory_order_relaxed);
			while (late > (old >> 16) && !worst.compare_exchange_weak(old, event, std::memory_order_relaxed)) {}
		}

		std::array<word, 2> read(bool consume)
		{
			const auto get = [consume](auto& value)
			{
				return consume ? value.exchange(0, std::memory_order_relaxed) : value.load(std::memory_order_relaxed);
			};
			const us pair = get(parks);
			const auto count = [](word value) { return (std::min)(value, 65535u); };
			return {count(static_cast<word>(pair)) | (count(static_cast<word>(pair >> 32)) << 16), get(worst)};
		}
	};
	inline observations stats;

	// Keep the deadline count and the successful subset in one exchange.
	// Refill is measured in mixer time, not audio device playback time.
	struct recovery_observations
	{
		std::atomic<us> deadlines{};
		std::atomic<word> wrapped{}, refund_us{};
		std::atomic<word> event_covered{}, softened{};

		std::atomic<word> steady_us{}, phrase_matches{};

		std::atomic<word> group_probes{}, group_rescues{}, single_probes{}, single_rescues{};

		std::atomic<word> burst_limits{}, burst_gaps{};

		std::atomic<us> regular_waits{};
		std::atomic<word> reserve_us{}, uncovered{};

		std::atomic<word> ring_returns{}, ring_covered{}, lead_limits{}, lead_gaps{};

		std::array<word, 2> recovery19(bool consume)
		{
			const auto count = [consume](auto& value)
			{
				const word n = consume ? value.exchange(0, std::memory_order_relaxed) : value.load(std::memory_order_relaxed);
				return (std::min)(n, 65535u);
			};
			return {count(ring_returns) | (count(ring_covered) << 16),
				count(lead_limits) | (count(lead_gaps) << 16)};
		}

		std::atomic<word> funded_waits{}, funded_returns{}, tagged_ends{}, covered_ends{};

		// Count changes at commit only. Repeated tag reads before the
		// same deadline must not appear as multiple interventions.
		std::atomic<word> paced32{}, gaps32{};
		std::array<std::atomic<word>, 4> tracks32{}, causes32{};
		std::array<word, 3> recovery32(bool consume)
		{
			const auto read = [consume](auto& value, word cap)
			{
				const auto n = consume ? value.exchange(0, std::memory_order_relaxed) : value.load(std::memory_order_relaxed);
				return (std::min)(n, cap);
			};
			std::array<word, 3> result{read(paced32, 65535) | (read(gaps32, 65535) << 16)};
			for (unsigned i = 0; i < 4; ++i)
			{
				result[1] |= read(tracks32[i], 255) << (8 * i);
				result[2] |= read(causes32[i], 255) << (8 * i);
			}
			return result;
		}

		// Count decisions on committed slots, never on the mixer's
		// repeated tag scans. Keep the two counters in one snapshot.
		std::atomic<us> batch_totals{};
		void batch(bool paced, bool gap)
		{
			if (paced || gap)
				batch_totals.fetch_add(us{paced} | (us{gap} << 32), std::memory_order_relaxed);
		}

		word recovery27(bool consume)
		{
			const auto value = consume ? batch_totals.exchange(0, std::memory_order_relaxed) :
				batch_totals.load(std::memory_order_relaxed);
			if (!value) return 0;
			return 0xc7000000u | (std::min)(static_cast<word>(value), 4095u) |
				((std::min)(static_cast<word>(value >> 32), 4095u) << 12);
		}

		std::array<word, 2> recovery20(bool consume)
		{
			const auto count = [consume](auto& value)
			{
				const word n = consume ? value.exchange(0, std::memory_order_relaxed) : value.load(std::memory_order_relaxed);
				return (std::min)(n, 65535u);
			};
			return {count(funded_waits) | (count(funded_returns) << 16),
				count(tagged_ends) | (count(covered_ends) << 16)};
		}

		void regular(us slip)
		{
			regular_waits.fetch_add(1 + (us{slip >= 2'000} << 32), std::memory_order_relaxed);
		}

		// Count a whole-mix silence only inside a previously audible
		// interruption. Intentional zero writes do not start an episode.
		std::array<word, 2> recovery18(bool consume)
		{
			const auto get = [consume](auto& value)
			{
				return consume ? value.exchange(0, std::memory_order_relaxed) : value.load(std::memory_order_relaxed);
			};
			const auto pack = [](word low, word high)
			{
				return (std::min)(low, 65535u) | ((std::min)(high, 65535u) << 16);
			};
			const auto waits = get(regular_waits);
			return {pack(static_cast<word>(waits), static_cast<word>(waits >> 32)),
				pack(get(reserve_us) / 10, get(uncovered))};
		}

		// Count actual limited commits and distinct gap onsets within
		// their next four commits. A gap can land in the next window.
		word recovery17(bool consume)
		{
			const auto count = [consume](auto& value)
			{
				const word n = consume ? value.exchange(0, std::memory_order_relaxed) : value.load(std::memory_order_relaxed);
				return (std::min)(n, 65535u);
			};
			return count(burst_limits) | (count(burst_gaps) << 16);
		}

		word recovery16(bool consume)
		{
			const auto get = [consume](auto& value)
			{
				const auto n = consume ? value.exchange(0, std::memory_order_relaxed) : value.load(std::memory_order_relaxed);
				return (std::min)(n, 255u);
			};
			return get(group_probes) | (get(group_rescues) << 8) |
				(get(single_probes) << 16) | (get(single_rescues) << 24);
		}

		word recovery15(bool consume)
		{
			const auto get = [consume](auto& value)
			{
				return consume ? value.exchange(0, std::memory_order_relaxed) : value.load(std::memory_order_relaxed);
			};
			return (std::min)(get(steady_us) / 10, 65535u) | ((std::min)(get(phrase_matches), 65535u) << 16);
		}

		word recovery14(bool consume)
		{
			const auto count = [consume](auto& value)
			{
				const word n = consume ? value.exchange(0, std::memory_order_relaxed) : value.load(std::memory_order_relaxed);
				return (std::min)(n, 65535u);
			};
			return count(event_covered) | (count(softened) << 16);
		}

		void limited(bool recovered)
		{
			deadlines.fetch_add(1 + (us{recovered} << 32), std::memory_order_relaxed);
		}

		std::array<word, 2> read(bool consume)
		{
			const auto get = [consume](auto& value)
			{
				return consume ? value.exchange(0, std::memory_order_relaxed) : value.load(std::memory_order_relaxed);
			};
			const auto pack = [](word low, word high)
			{
				return (std::min)(low, 65535u) | ((std::min)(high, 65535u) << 16);
			};
			const us counts = get(deadlines);
			return {pack(static_cast<word>(counts), static_cast<word>(counts >> 32)),
				pack(get(wrapped), get(refund_us) / 10)};
		}
	};
	inline recovery_observations audio_detail;

	// Source transitions on the mix thread. A port is not a named track.
	// A quiet write can be intentional, even after an audible run.
	struct source_transitions
	{
		word prior{}, quiet1{}, quiet2{}, quiet3{}, watch{};

		void commit(word active, word starts, word missing, word sound, bool changed,
			bool full, bool wrapping, bool ahead, us depth, recovery_observations& out)
		{
			sound &= active & ~missing;
			const word before = prior & ~starts;
			const word lost = before & active & missing;
			const word quiet = active & ~starts & ~missing & ~sound;
			const auto increment = [](auto& n) { n.fetch_add(1, std::memory_order_relaxed); };
			if (lost && sound) increment(out.tracks32[0]);
			if (quiet3 & quiet) increment(out.tracks32[sound ? 1 : 2]);
			if (before & ~active) increment(out.tracks32[3]);
			quiet3 = quiet2 & quiet;
			quiet2 = quiet1 & quiet;
			quiet1 = before & quiet;
			prior = sound;

			if (starts) watch = 0;
			if (lost)
			{
				if (watch) increment(out.gaps32);
				if (full) increment(out.causes32[0]);
				if (wrapping) increment(out.causes32[1]);
				if (ahead) increment(out.causes32[2]);
				if (depth < 40'000) increment(out.causes32[3]);
			}
			if (changed && sound && !missing)
			{
				increment(out.paced32);
				watch = 2;
			}
			else watch = watch && sound && !missing ? watch - 1 : 0;
		}
	};
}
