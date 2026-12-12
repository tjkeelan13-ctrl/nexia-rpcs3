#pragma once

#include "uwp_diagnostics.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <deque>

namespace uwp_diagnostics
{
	using number = std::uint32_t;
	enum class event : number { none, stall, recovery, failure, interrupted, previous, test };
	struct observation
	{
		number frame{}, main{}, overlay{}, present{}, built{}, loaded{}, gated{}, busy{}, pending{};
		progress work{};
	};
	// One sample per ten seconds, plus the most recent instant. All clocks are relative to game start.
	using sample = std::array<number, 19>;
	struct detector
	{
		observation last{};
		number frame_at{}, progress_at{}, main_at{}, overlay_at{}, present_at{}, sampled_at{};
		bool stalled{}, failed{}, seen_present{};
		std::deque<sample> history;
		sample current{};

		explicit detector(observation baseline = {}) : last(baseline) {}

		event tick(number now, const observation& o, bool hold, bool crashed)
		{
			const bool frame = last.frame != o.frame;
			const bool advanced = last.built != o.built || last.loaded != o.loaded ||
				last.work.pdone != o.work.pdone || last.work.ptotal != o.work.ptotal ||
				last.work.fdone != o.work.fdone || last.work.ftotal != o.work.ftotal;
			if (frame || hold) frame_at = now;
			if (advanced || hold) progress_at = now;
			if (last.main != o.main || hold) main_at = now;
			if (last.overlay != o.overlay || hold) overlay_at = now;
			if (last.present != o.present) seen_present = true;
			if (last.present != o.present || hold) present_at = now;
			last = o;
			current = {now, o.frame, now - frame_at, now - progress_at, now - main_at, now - overlay_at,
				now - present_at, o.work.used_mib, o.work.limit_mib, o.built, o.loaded, o.gated, o.busy,
				o.work.pdone, o.work.ptotal, o.work.fdone, o.work.ftotal, o.pending, number(hold)};
			if (history.empty() || now - sampled_at >= 10)
			{
				sampled_at = now;
				history.push_back(current);
				if (history.size() > 12) history.pop_front();
			}
			if (failed) return event::none;
			if (crashed)
			{
				failed = true;
				return event::failure;
			}
			if (hold) return event::none;
			// Long loading screens are common. Continued compilation suppresses a no-frame alert.
			// The compositor also presents once a second while the game's last image is held.
			const bool frozen = (now - frame_at >= 90 && now - progress_at >= 90) ||
				(seen_present && now - present_at >= 90 && now - frame_at < 5);
			if (frozen && !stalled)
			{
				stalled = true;
				return event::stall;
			}
			if (stalled && !frozen && frame && (!seen_present || now - present_at < 5))
			{
				stalled = false;
				return event::recovery;
			}
			return event::none;
		}
	};

	inline number classify(std::string_view s)
	{
		const auto has = [s](std::string_view term) { return s.find(term) != s.npos; };
		number bits = 0;
		if (has("GPU device was lost") || has("DEVICE_LOST") || has("DEVICE_REMOVED")) bits |= device_lost;
		if (has("OUT_OF_") || has("out of memory") || has("Out of memory") || has("out of video") ||
			has("bad_alloc") || has("allocation failed")) bits |= memory_error;
		if (has("PPU") || has("LLVM") || has("ppu_initialize")) bits |= ppu;
		if (has("RSX") || has("Vulkan") || has("VK_")) bits |= graphics;
		if (has("SPU")) bits |= spu;
		if (has("Stopping emulator took too long")) bits |= stop_timeout;
		if (has("UWP stall: no new frame")) bits |= frame_gap;
		if (has("UWP stall: frames resumed")) bits |= resumed;
		if (has("Failed to load module")) bits |= link_error;
		return bits;
	}

	inline bool hex_string(std::string_view s, std::size_t n)
	{
		return s.size() == n && s.find_first_not_of("0123456789abcdef") == s.npos;
	}

	inline std::string encode(event kind, std::string_view id, std::string_view version, number bits, number gpu, const detector& d)
	{
		std::string result = std::to_string(number(kind)) + "|" + std::string(id) + "|" + std::string(version)
			+ "|" + std::to_string(bits) + "|" + std::to_string(gpu) + "|";
		const auto append = [&](const sample& values)
		{
			for (number v : values)
			{
				result += std::to_string(v);
				result += ',';
			}
			result.back() = ';';
		};
		for (const auto& s : d.history)
			if (s[0] != d.current[0]) append(s);
		append(d.current);
		result.pop_back();
		return result;
	}

	// Revalidate files from LocalState before upload. An arbitrary log or malformed checkpoint
	// must never become a request body, even if copied over the queue by hand.
	inline bool valid(std::string_view s)
	{
		if (s.size() > 4096 || s.size() < 40 || s[0] < '1' || s[0] > '6' || s[1] != '|' ||
			!hex_string(s.substr(2, 32), 32) || s[34] != '|') return false;
		s.remove_prefix(35);
		const auto take = [&s](char sep, number max)
		{
			number v{};
			const auto end = s.data() + s.size();
			auto r = std::from_chars(s.data(), end, v);
			if (r.ec != std::errc{} || v > max || (r.ptr - s.data() > 1 && s.front() == '0')) return false;
			if (!sep) return r.ptr == end;
			if (r.ptr == end || *r.ptr != sep) return false;
			s.remove_prefix(r.ptr + 1 - s.data());
			return true;
		};
		for (int i = 0; i < 4; ++i) if (!take(i == 3 ? '|' : '.', 65535)) return false;
		if (!take('|', 4095) || !take('|', UINT32_MAX)) return false;
		for (int i = 0; i < 13; ++i)
		{
			for (int j = 0; j < 18; ++j) if (!take(',', UINT32_MAX)) return false;
			if (s.size() == 1) return take(0, 1);
			if (!take(';', 1)) return false;
		}
		return false;
	}
}
