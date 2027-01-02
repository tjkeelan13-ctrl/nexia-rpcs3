#pragma once
#include "uwp_continuity.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <functional>
#include <string_view>

namespace uwp_audio
{
	using u32_t = std::uint32_t;
	using u64_t = std::uint64_t;
	inline constexpr u32_t default_ms = 100;

	// MIX intervals vary during recovery. Subtracting a nominal period
	// from the most recent timestamp would move an already consumed tag
	// whenever a later block was early or late. Keep one full 32-slot
	// port of committed guest timestamps under the existing audio mutex.
	struct tag_history
	{
		static constexpr u32_t capacity = 32;
		std::array<u64_t, capacity> stamps{};
		u64_t latest{};
		u32_t valid{};

		void clear() { valid = 0; }

		void commit(u64_t tag, u64_t guest_time)
		{
			if (tag != latest + 1 || !tag) clear();
			stamps[tag % capacity] = guest_time;
			latest = tag;
			valid = std::min(valid + 1, capacity);
		}

		const u64_t* find(u64_t tag) const
		{
			if (tag > latest || latest - tag >= valid) return nullptr;
			return &stamps[tag % capacity];
		}
	};

	// The mixer lock protects the target for the entire block. Keep sample
	// steps monotonic on fades in either direction, including a reversal.
	inline constexpr float gain_step(float current, float target)
	{
		return (target - current) / 624.0f;
	}

	inline constexpr float next_gain(float current, float target, float step)
	{
		const float next = current + step;
		if (next == current) return target;
		return step > 0.f ? std::min(target, next) : std::max(target, next);
	}

	template<typename Touched>
	inline bool front_written(unsigned count, bool settled, Touched touched)
	{
		// The initial settle period still protects channel-at-a-time writers.
		// Once settled, require a fresh marker in this period.
		if (!settled) return false;
		for (unsigned i = 0; i < count; ++i)
		{
			if (touched(i)) return true;
		}
		return false;
	}

	// A non-finite value in one guest channel must not poison an entire
	// combined speaker, especially when another port is playing over it.
	inline float finite_sample(float sample)
	{
		return std::isfinite(sample) ? sample : 0.f;
	}

	// The PS3 may request no downmix or Type B even when the configured
	// sink has only two channels. Keep fronts at unity, put center in
	// both speakers and fold side/rear on the corresponding side. Do not
	// add bass effects to full-range speakers or reprocess Type A.
	inline float stereo_fold(float front, float center, float side, float rear)
	{
		const float add = center * 0.70710678f + (side + rear) * 0.5f;
		return front + std::clamp(add, std::min(0.f, -1.f - front), std::max(0.f, 1.f - front));
	}

	// XAudio2 uses ascending speaker bits. A quad + LFE buffer arrives
	// from AudioBackend as FL FR BL BR LFE, so put LFE before BL BR.
	inline void order_quad_lfe(float* samples, u32_t frames)
	{
		for (u32_t i = 0; i < frames; ++i, samples += 5)
		{
			const float bass = samples[4];
			samples[4] = samples[3];
			samples[3] = samples[2];
			samples[2] = bass;
		}
	}

	inline constexpr u32_t speaker_mask(unsigned channels)
	{
		switch (channels)
		{
		case 3: return 0x00b; // stereo + LFE
		case 4: return 0x033; // quad
		case 5: return 0x03b; // quad + LFE
		case 6: return 0x60f; // 5.1 with side speakers
		case 8: return 0x63f; // 7.1
		default: return 0;   // standard mono or stereo format
		}
	}

	// With two ports a newly silent stream must not stall music on the
	// other port for four blocks. Give it half a block past the normal
	// deadline, or mix now if the next output callback is already at risk.
	inline constexpr u64_t partial_deadline(u64_t period, u64_t queued_us)
	{
		return queued_us <= 10'000 ? period : period + period / 2;
	}

	// A moving tag means a producer may still be filling this exact block.
	// Keep the old four-period grace where possible, but after a scheduling
	// stall give a newly observed write up to two fresh periods. Never
	// restart the deadline or spend the device's last two callbacks.
	struct partial_write_guard
	{
		static constexpr u64_t floor = 26'000;
		bool checked{};
		u64_t until{};

		bool wait(u64_t now, u64_t last, u64_t period, u64_t queued, bool pressure, bool polling_single = false)
		{
			// A first changed tag can still be in the middle of a write.
			// Preserve one recheck even with a shallow single-port ring.
			if (polling_single && !checked && (pressure || queued <= floor + 500))
			{
				checked = true;
				until = 0;
				return true;
			}
			if (pressure || queued <= floor + 500)
			{
				checked = true;
				until = 0;
				return false;
			}
			if (!checked)
			{
				checked = true;
				const u64_t elapsed = now >= last ? now - last : 0;
				const u64_t remaining = elapsed < 4 * period ? 4 * period - elapsed : 0;
				const u64_t limit = std::min<u64_t>(24'000, std::max(remaining, 2 * period));
				until = now + std::min(limit, queued - floor);
			}
			return now < until;
		}
	};

	// The host ring is single-producer. When a complete guest block cannot
	// fit, briefly wait for the device to free space before mixing/advancing.
	// Do not keep a stalled or disconnected device from progressing forever.
	struct output_admission
	{
		static constexpr u64_t max_hold = 20'000;
		bool blocked{};
		u64_t until{};
		bool wait(u64_t now, bool room, bool operational)
		{
			if (room || !operational)
			{
				blocked = false;
				until = 0;
				return false;
			}
			if (!blocked)
			{
				blocked = true;
				until = now + max_hold;
			}
			return now < until;
		}
	};

	// Observe only the count of very quiet PS3 mixes. A full host queue
	// can still contain silence. No samples are stored or sent.
	inline bool quiet_mix(const float* samples, u32_t count)
	{
		for (u32_t i = 0; i < count; ++i)
			if (samples[i] > 0.0001f || samples[i] < -0.0001f) return false;
		return true;
	}

	// The mixer and its port tests use the same per-scan state. The hint
	// only applies to one polling writer and never authorizes a mix.
	struct polling_lookahead
	{
		bool enabled{}, last_pair{};
		unsigned successors{};

		// The tag reader already checked slot +1 under the port lock.
		// Count a contiguous lead, never a mask population. A write to
		// the far end of a ring can belong to a late producer.
		template<class Written>
		void scan(unsigned blocks, bool wrapping, Written written)
		{
			successors = 1;
			for (unsigned i = 2; i < blocks && i <= 4; ++i)
			{
				if (!written(i)) break;
				++successors;
			}
			last_pair = !wrapping && successors == 1;
		}
	};

	// Inspect the last surround and front-right marks without advancing
	// the tag reader. A never-used slot is initialized with positive zeros.
	template<typename Sample>
	inline bool slot_written(const Sample* data, u32_t count, u32_t channels, bool tagged)
	{
		const auto written = [tagged](float value)
		{
			return value != 0.f || (tagged && !std::signbit(value));
		};
		if ((channels != 2 && channels != 8) || count < channels) return false;
		return written(data[count - 1]) || (channels == 8 && written(data[count - channels + 1]));
	}

	// All six stereo tags are in the right channel. A left-only signal,
	// or a short burst between two marks, can leave every tag untouched.
	// Only inspect a block the mixer is already about to clear as empty.
	template<typename Sample>
	inline bool unmarked_samples(const Sample* samples, u32_t count)
	{
		for (u32_t i = 0; i < count; ++i)
		{
			const float value = samples[i];
			if (value != 0.f && std::isfinite(value)) return true;
		}
		return false;
	}

	// XAudio owns submitted storage until OnBufferEnd, even across callbacks.
	// No allocation, waiting, logging or I/O on the audio thread.
	struct slot_pool
	{
		static constexpr unsigned count = 4;
		std::array<std::atomic<bool>, count> taken{};
		unsigned next = 0;
		unsigned claim()
		{
			for (unsigned i = 0; i < count; ++i)
			{
				const unsigned index = (next + i) % count;
				if (!taken[index].exchange(true, std::memory_order_acquire))
				{
					next = (index + 1) % count;
					return index;
				}
			}
			return count;
		}
		static void release(void* context)
		{
			if (context) static_cast<std::atomic<bool>*>(context)->store(false, std::memory_order_release);
		}
		void reset()
		{
			for (auto& slot : taken) slot.store(false, std::memory_order_relaxed);
			next = 0;
		}
	};

	// Counters are lifetime totals. The monitor takes differences, so a
	// session reset never races the XAudio callback or a mixer reconfiguration.
	struct stats
	{
		std::atomic<u64_t> requested_us{}, missing_us{};
		std::atomic<u32_t> short_callbacks{}, empty_blocks{}, partial_blocks{}, mixed_blocks{}, rejected{};
		// Local stage diagnostics: rejected PCM is not a successful mix.
		std::atomic<u32_t> ring_rejected{}, ring_holds{}, callback_lock_misses{}, engine_glitches{}, engine_queries{};
		std::atomic<u32_t> grace_blocks{}, recovered_blocks{}, quiet_blocks{};
		std::atomic<u32_t> bridged{}, fades{}, front_mix{}, delayed_periods{};
		std::atomic<u32_t> shallow{}, interrupted{}, catchup{};
		std::atomic<u32_t> unmarked{}, accelerated{};
		std::atomic<u32_t> inserted{}, guarded{}, rescued{}, queue_full{};
		std::atomic<u32_t> extended{}, returned{}, advanced{}, partial_quiet{};
		// The frame sampler drains these peaks, unlike the totals above.
		std::atomic<u32_t> empty_peak{}, quiet_peak{}, hold_peak{}, partial_peak{};
		std::atomic<u32_t> period_peak{}, oversleep_peak{}, advance_peak{}, send_peak{}, tag_peak{};
		std::atomic<u32_t> long_sleeps{}, long_sends{};
		std::atomic<u64_t> delay_us{};
		std::atomic<u32_t> target_ms{}, partial_covered{}, starvation_skips{}, direct_blocks{}, queue_samples{};
		std::atomic<u64_t> queue_us{};
		std::atomic<u32_t> media_ticks{}, multi_ticks{}, media_limited{}, center_blocks{};
		std::atomic<u32_t> primary_sound{}, other_sound{}, other_written{}, other_muted{};
		// Per-port block counts only. No samples or guest identifiers.
		std::atomic<u32_t> surround_ports{}, side_sound{}, bass_sound{}, bass_only{}, muted_sound{};
		std::atomic<u32_t> front_active{}, center_active{}, stereo_difference{};
		std::atomic<u32_t> tag_hits{}, tag_corrections{}, repeat_blocks{};
		std::atomic<u32_t> tag_correction_peak{}, repeat_peak{};
		std::atomic<u32_t> phrase_repeats{}, phrase_lag{};
		std::atomic<u32_t> first_loops{}, other_loops{}, port_lag{}, queue_peak{};
		std::atomic<u32_t> gap_loops{}, late_wakes{}, very_late_wakes{}, wake_loss{}, protected_waits{};
		std::atomic<u32_t> pressure_ticks{}, paced_ticks{}, writing_checks{}, no_successor{};
		std::atomic<u32_t> pcm_ready{}, pcm_taken{}, pcm_errors{}, pcm_empty{};
		std::atomic<bool> stretching{}, recovery{};
		void output(u32_t requested, u32_t supplied, u32_t rate)
		{
			if (!rate) return;
			requested_us.fetch_add(1'000'000ull * requested / rate, std::memory_order_relaxed);
			if (supplied >= requested) return;
			missing_us.fetch_add(1'000'000ull * (requested - supplied) / rate, std::memory_order_relaxed);
			short_callbacks.fetch_add(1, std::memory_order_relaxed);
		}
	};
	inline stats totals;

	inline void record_peak(std::atomic<u32_t>& peak, u32_t n)
	{
		auto prev = peak.load(std::memory_order_relaxed);
		while (prev < n && !peak.compare_exchange_weak(prev, n, std::memory_order_relaxed)) {}
	}

	inline void record_delay(std::atomic<u32_t>& peak, u64_t elapsed, std::atomic<u32_t>* long_count = nullptr)
	{
		record_peak(peak, static_cast<u32_t>(std::min<u64_t>(elapsed, UINT32_MAX)));
		if (long_count && elapsed >= 30'000) long_count->fetch_add(1, std::memory_order_relaxed);
	}

	// Compare fully supplied, audible MIXes before host conversion.
	// Keep one transient block and a bounded signature history only on
	// the mixer thread. A match may be intentional (e.g. a music loop).
	// Never suppress or replace the samples or publish their signatures.
	struct mix_comparison
	{
		std::array<float, 256 * 8> previous{};
		u32_t size{}, mask{}, run{};
		static constexpr u32_t span = 8, max_lag = 375; // 2 s at 48 kHz
		static constexpr u32_t capacity = span + max_lag;
		std::array<std::size_t, capacity> signatures{};
		u32_t next{}, used{}, distinct{};

		void reset()
		{
			if (size) std::fill_n(previous.data(), size, 0.f);
			if (used) signatures.fill(0);
			next = used = distinct = 0;
			size = mask = run = 0;
		}

		std::size_t back(u32_t distance) const
		{
			return signatures[(next + capacity - 1 - distance) % capacity];
		}

		void phrase(std::size_t key, stats& out)
		{
			// Track the longest suffix of different blocks, capped at eight.
			// Constant tones and shorter cycles don't qualify as a phrase.
			u32_t prior = 0;
			while (prior < distinct && prior + 1 < span && back(prior) != key) ++prior;
			distinct = prior + 1;
			signatures[next] = key;
			next = (next + 1) % capacity;
			used = std::min(used + 1, capacity);
			if (distinct < span) return;

			// Count this block once at its nearest matching period, even
			// if several earlier repetitions are still in the window.
			for (u32_t lag = span; lag + span <= used; ++lag)
			{
				if (back(lag) != key) continue;
				u32_t i = 1;
				while (i < span && back(i) == back(lag + i)) ++i;
				if (i != span) continue;
				out.phrase_repeats.fetch_add(1, std::memory_order_relaxed);
				record_peak(out.phrase_lag, lag);
				break;
			}
		}

		void observe(const float* samples, u32_t count, u32_t supplied, stats& out)
		{
			if (!samples || !supplied || !count || count > previous.size())
			{
				reset();
				return;
			}
			const auto bytes = count * sizeof(float);
			if (size != count || mask != supplied) reset();
			if (size && !std::memcmp(previous.data(), samples, bytes))
			{
				phrase(back(0), out);
				if (run != UINT32_MAX) ++run;
				out.repeat_blocks.fetch_add(1, std::memory_order_relaxed);
				record_peak(out.repeat_peak, run);
				return;
			}
			const std::string_view block{reinterpret_cast<const char*>(samples), bytes};
			phrase(std::hash<std::string_view>{}(block), out);
			std::memcpy(previous.data(), samples, bytes);
			size = count;
			mask = supplied;
			run = 0;
		}
	};

	// Loading audio can return with a gain change after a whole-ring
	// gap. Keep only local slope directions from the front channels.
	// Eight distinct, consecutive blocks must match. This is diagnostic
	// only. Never suppress PCM based on a match, including music loops.
	struct phrase_probe
	{
		static constexpr u32_t span = 8, limit = 1500, capacity = span + limit;
		std::array<std::uint16_t, capacity> keys{};
		std::array<u32_t, 512> last{};
		u32_t cursor{}, ports{};

		void reset()
		{
			if (cursor) last.fill(0);
			cursor = ports = 0;
		}

		bool observe(const float* pcm, u32_t frames, u32_t channels, u32_t active)
		{
			if (cursor == UINT32_MAX || ports != active) reset();
			ports = active;
			u32_t key = 0;
			if (pcm && active && frames == 256 && channels >= 2 && channels <= 8)
			{
				for (unsigned i = 0; i < 256; i += 16)
				{
					const auto* a = pcm + i * channels;
					const auto* b = a + 8 * channels;
					key = (key << 1) | u32_t{a[0] + a[1] > b[0] + b[1]};
				}
			}
			if (key == 65535u) key = 0;
			keys[cursor++ % capacity] = static_cast<std::uint16_t>(key);
			if (!key) return false;
			auto& index = last[(key ^ (key >> 9)) & 511u];
			const u32_t prior = index;
			index = cursor;
			if (prior < span || cursor - prior < span || cursor - prior > limit) return false;
			for (unsigned i = 1; i <= span; ++i)
			{
				const auto value = keys[(cursor - i) % capacity];
				if (!value || value != keys[(prior - i) % capacity]) return false;
				for (unsigned j = 1; j < i; ++j)
					if (value == keys[(cursor - j) % capacity]) return false;
			}
			return true;
		}
	};

	// One changing voice may loop under unrelated music. Sample a few
	// already scaled front channels on the mixing thread, before summing.
	// No PCM, signatures, channel indices or guest identifiers leave it.
	struct port_key
	{
		u32_t key = 2166136261u;
		void sample(u32_t frame, float left, float right)
		{
			if (frame & 15u) return;
			u32_t a{}, b{};
			std::memcpy(&a, &left, sizeof(a));
			std::memcpy(&b, &right, sizeof(b));
			key = (((key ^ a) * 16777619u) ^ b) * 16777619u;
		}
	};

	struct port_history
	{
		static constexpr u32_t span = 8, max_lag = 750, capacity = span + max_lag;
		std::array<u32_t, capacity> keys{};
		// Direct lookup gives a fixed cost even at maximum port count.
		std::array<u32_t, 512> last{};
		u32_t cursor{}, active{}, last_gap{};

		void reset()
		{
			if (cursor) last.fill(0);
			cursor = active = last_gap = 0;
		}

		void observe(u32_t key, bool supplied, bool sound, bool other, stats& out)
		{
			if (cursor == UINT32_MAX) reset();
			if (!supplied)
			{
				// Preserve the bounded, local signature history across a
				// hole, but break the phrase. A restarted port still resets.
				keys[cursor % capacity] = 0;
				last_gap = ++cursor;
				active = 0;
				return;
			}
			keys[cursor % capacity] = sound ? key : 0;
			++cursor;
			if (!sound) { active = 0; return; }
			active = (std::min)(active + 1, span);
			auto& slot = last[(key ^ (key >> 16)) & 511u];
			const auto prior = slot;
			slot = cursor;
			const auto lag = cursor - prior;
			if (active < span || prior < span || lag < span || lag > max_lag) return;
			for (u32_t i = 1; i <= span; ++i)
			{
				const auto value = keys[(cursor - i) % capacity];
				if (!value || value != keys[(prior - i) % capacity]) return;
				for (u32_t j = 1; j < i; ++j)
					if (value == keys[(cursor - j) % capacity]) return;
			}
			if (prior < last_gap)
			{
				out.gap_loops.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			(other ? out.other_loops : out.first_loops).fetch_add(1, std::memory_order_relaxed);
			record_peak(out.port_lag, lag);
		}
	};

	// One writer on the mixer thread. Preserve streaks that cross frames.
	struct run_length
	{
		u32_t length{};
		void record(bool matches, std::atomic<u32_t>& peak)
		{
			if (!matches) { length = 0; return; }
			if (length != UINT32_MAX) ++length;
			record_peak(peak, length);
		}
	};

	// Fade a truncated quantum to zero and the next one back in over 1 ms.
	// The normal, complete callback goes through unchanged. Avoid holding a
	// nonzero constant voltage for a long dropout or inventing new speech.
	struct edges
	{
		bool resume = false;
		uwp_continuity::output_meter meter;
		template<class Sample>
		void finish(std::uint8_t* data, std::uint8_t* last, unsigned channels, unsigned rate,
			unsigned frames, unsigned filled)
		{
			const unsigned stride = channels * sizeof(Sample);
			const unsigned fade = std::max(1u, rate / 1000u);
			auto scale = [=](auto* dst, const auto* src, float gain)
			{
				for (unsigned ch = 0; ch < channels; ++ch)
				{
					Sample v;
					std::memcpy(&v, src + ch * sizeof(Sample), sizeof(v));
					v = static_cast<Sample>(v * gain);
					std::memcpy(dst + ch * sizeof(Sample), &v, sizeof(v));
				}
			};
			if (resume && filled)
			{
				const unsigned n = std::min(fade, filled);
				for (unsigned i = 0; i < n; ++i)
					scale(data + i * stride, data + i * stride, float(i + 1) / n);
			}
			if (filled) std::memcpy(last, data + (filled - 1) * stride, stride);
			resume = filled < frames;
			if (!resume) return;
			const unsigned n = std::min(fade, frames - filled);
			for (unsigned i = 0; i < n; ++i)
				scale(data + (filled + i) * stride, last, float(n - 1 - i) / n);
			std::memset(data + (filled + n) * stride, 0, (frames - filled - n) * stride);
			std::memset(last, 0, stride);
		}
	};

	// A missing guest block padded by the mixer never reaches the
	// callback's short-read path. Use the same 1 ms ramp at that boundary
	// in the mixer's private PCM, before downmix. Keep only one frame.
	struct mixer_edges
	{
		edges ramp{};
		std::array<float, 8> tail{};
		bool live{};

		void supplied(float* pcm, unsigned channels, unsigned rate, unsigned frames)
		{
			if (!frames || !channels || channels > tail.size()) { *this = {}; return; }
			ramp.finish<float>(reinterpret_cast<std::uint8_t*>(pcm), reinterpret_cast<std::uint8_t*>(tail.data()),
				channels, rate, frames, frames);
			live = false;
			for (unsigned i = 0; i < channels; ++i)
			{
				if (!std::isfinite(tail[i])) tail[i] = 0.f;
				live |= tail[i] != 0.f;
			}
		}

		bool missing(float* pcm, unsigned channels, unsigned rate, unsigned frames)
		{
			if (!live || !frames || !channels || channels > tail.size()) return false;
			ramp.finish<float>(reinterpret_cast<std::uint8_t*>(pcm), reinterpret_cast<std::uint8_t*>(tail.data()),
				channels, rate, frames, 0);
			live = false;
			return true;
		}
	};
}
