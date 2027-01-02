#pragma once

#include "uwp_trophy_files.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <mutex>

namespace uwp_trophy
{
	using word = std::uint32_t;
	using wide = std::uint64_t;

	// Keep the normal per-event pacing, including two full chances for a
	// late poll and the final wait for COMPLETE. Once two *older* events
	// are still queued, another grace period would wait on the same batch.
	// cellSysutilCheckCallback drains a batch, not one entry at a time.
	constexpr wide grace_us(word game, word pending, bool complete)
	{
		const bool measured = game == 2 || game == 3 || game == 4;
		return measured && pending > 2 && !complete ? 0 : 50'000;
	}

	enum class phase : word { idle, opening, header, install, user, sync, callbacks, done };

	inline wide now_ms()
	{
		using namespace std::chrono;
		return static_cast<wide>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
	}

	// Latest registration only. Keep its live stage visible if loading
	// stalls and its frozen result after completion, until the game resets.
	struct observer
	{
		std::mutex gate;
		wide generation{}, since{}, elapsed[3]{};
		word count{}, peak{};
		verification files{};
		wide check_ms{};
		phase stage{};
		bool failed{};

		void reset()
		{
			std::lock_guard lock(gate);
			++generation;
			count = 0;
			stage = phase::idle;
		}

		wide begin(wide now = now_ms())
		{
			std::lock_guard lock(gate);
			since = now;
			elapsed[0] = elapsed[1] = elapsed[2] = 0;
			count = (std::min)(count + 1, 15u);
			peak = 0;
			files = {};
			check_ms = 0;
			stage = phase::opening;
			failed = false;
			return ++generation;
		}

		unsigned bucket() const
		{
			return stage == phase::install ? 0 : stage == phase::callbacks ? 1 : 2;
		}

		void advance(wide id, phase next, wide now = now_ms())
		{
			std::lock_guard lock(gate);
			if (generation != id || failed || stage == phase::done) return;
			if (now >= since) elapsed[bucket()] += now - since;
			since = now;
			if (next == phase::idle) failed = true;
			else stage = next;
		}

		void backlog(wide id, word queued)
		{
			std::lock_guard lock(gate);
			if (generation == id) peak = (std::max)(peak, queued);
		}

		void verified(wide id, verification value, wide now = now_ms())
		{
			std::lock_guard lock(gate);
			if (generation != id || failed || stage != phase::install) return;
			files = value;
			check_ms = now >= since ? now - since : 0;
		}

		std::array<word, 2> read(wide now = now_ms(), std::array<word, 2>* detail = nullptr)
		{
			std::lock_guard lock(gate);
			if (detail) *detail = {};
			if (stage == phase::idle) return {};
			const auto ms = [&](unsigned i, wide limit = 65535)
			{
				const bool live = !failed && stage != phase::done && bucket() == i && now >= since;
				return static_cast<word>((std::min)(elapsed[i] + (live ? now - since : 0), limit));
			};
			if (detail && (files.reason != result::unchecked || ms(0) == 65535))
			{
				(*detail)[0] = ms(0, UINT32_MAX);
				(*detail)[1] = static_cast<word>(files.reason) | ((std::min)(files.matched, 4095u) << 4)
					| (static_cast<word>((std::min)(check_ms, wide{65535})) << 16);
			}
			return {ms(0) | (ms(1) << 16), ms(2) | ((std::min)(peak, 255u) << 16)
				| (static_cast<word>(stage) << 24) | (word{failed} << 27) | (count << 28)};
		}
	};

	inline observer stats;

	struct registration
	{
		const wide id = stats.begin();
		word peak{};
		void enter(phase stage) const { stats.advance(id, stage); }
		void queued(word n)
		{
			if (n > peak) stats.backlog(id, peak = n);
		}
		~registration() { enter(phase::idle); } // freeze the stage on any early return
	};
}
