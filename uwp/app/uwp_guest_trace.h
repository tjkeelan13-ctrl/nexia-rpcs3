#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace uwp_guest_trace
{
	using us = std::uint64_t;
	using word = std::uint32_t;

	// Opt-in by starting the existing 30-second test, not by a game-specific
	// setting. Completion buckets contain only elapsed host times and counts.
	// No guest memory, addresses, names, PCM or other personal data.
	enum stage : unsigned
	{
		spu_reservation, spu_getllar, ppu_event, ppu_park, timer_late,
		audio_writer, audio_partial, audio_ring, registration_full,
		event_delivery, scheduler_barrier, timer_request, timer_dispatch, stages
	};
	inline constexpr std::array<const char*, stages> names{
		"spu_reservation", "spu_getllar", "ppu_event", "ppu_park", "timer_late",
		"audio_writer", "audio_partial", "audio_ring", "registration_full",
		"event_delivery", "scheduler_barrier", "timer_request", "timer_dispatch"
	};

	struct measurement
	{
		us count{}, total{}, peak{}, severe{};
	};

	struct bucket
	{
		std::atomic<us> count{}, total{}, peak{}, severe{};
		void add(us elapsed)
		{
			count.fetch_add(1, std::memory_order_relaxed);
			total.fetch_add(elapsed, std::memory_order_relaxed);
			auto old = peak.load(std::memory_order_relaxed);
			while (old < elapsed && !peak.compare_exchange_weak(old, elapsed, std::memory_order_relaxed)) {}
			if (elapsed >= 30'000) severe.fetch_add(1, std::memory_order_relaxed);
		}
		measurement take()
		{
			return {count.exchange(0), total.exchange(0), peak.exchange(0), severe.exchange(0)};
		}
	};

	inline std::atomic<word> epoch{};
	alignas(64) inline std::array<bucket, stages> buckets;
	inline word current() { return epoch.load(std::memory_order_acquire); }
	inline bool active() { return (current() & 1u) != 0; }
	// The trace's local log may include the SPU worker index and its last
	// saved code offset. Never put them in the CSV or the upload payload.
	// The JIT may have saved the PC earlier, and queued DMA may complete on
	// a later instruction. This identifies a writer context, not a job ID.
	struct writer_site
	{
		word value{};
		static constexpr writer_site make(word worker, word pc)
		{
			if (worker >= 255 || (pc & ~0x3fffcu)) return {};
			return {((worker + 1) << 16) | (pc >> 2)};
		}
		constexpr word worker() const { return (value >> 16) - 1; }
		constexpr word pc() const { return (value & 0xffffu) << 2; }
	};

	// One RSX waiter, potentially several concurrent overlapping SPU PUTs.
	// Only the first timestamp's CAS winner publishes. The RSX never waits
	// for attribution. Missing, late or mismatched samples stay unknown.
	alignas(64) inline std::atomic<us> writer_sample{};
	template<class Site>
	inline void publish_writer(us now, Site site)
	{
		const word generation = current();
		if (!(generation & 1u)) return;
		const auto value = site().value;
		writer_sample.store((now << 32) | (us{generation & 255u} << 24) | value, std::memory_order_relaxed);
	}
	inline writer_site take_writer(word stamp, word generation)
	{
		if (!(generation & 1u)) return {};
		const us sample = writer_sample.exchange(0, std::memory_order_relaxed);
		if ((sample >> 32) != stamp || ((sample >> 24) & 255u) != (generation & 255u)) return {};
		return {static_cast<word>(sample & 0x00ffffffu)};
	}
	inline void stop()
	{
		auto e = current();
		if (e & 1u) epoch.store(e + 1, std::memory_order_release);
	}
	inline auto drain()
	{
		std::array<measurement, stages> data{};
		for (unsigned i = 0; i < stages; ++i) data[i] = buckets[i].take();
		return data;
	}
	inline void start()
	{
		stop();
		drain();
		writer_sample.store(0, std::memory_order_relaxed);
		epoch.fetch_add(1, std::memory_order_release);
	}
	inline void record(stage which, word generation, us elapsed)
	{
		// Ignore waits spanning a pause or a new test. Most sub-ms
		// waits are routine; avoid bouncing shared counters for each.
		if (!(generation & 1u) || current() != generation) return;
		if (elapsed < 1000 && which != registration_full) return;
		buckets[which].add(elapsed);
	}
	// Ticket contains only a trace generation and a modulo-2^32 host
	// timestamp. It is consumed once after actual guest event delivery.
	inline us make_ticket(word generation, us now)
	{
		return (generation & 1u) ? (us{generation} << 32) | static_cast<word>(now) : 0;
	}
	inline void finish_ticket(stage which, us ticket, us now)
	{
		if (!ticket) return;
		const auto age = static_cast<word>(now) - static_cast<word>(ticket);
		// Ignore a stale ticket rather than treating timestamp wrap as a stall.
		if (age <= 60'000'000) record(which, static_cast<word>(ticket >> 32), age);
	}

	// Caller serializes access with the existing LV2 scheduler mutex.
	struct gate_observer
	{
		word generation{};
		us since{};
		bool blocked{};
		void observe(word next, us now, bool waiting)
		{
			if (!(next & 1u) || generation != next)
			{
				generation = next;
				blocked = false;
			}
			if (!(next & 1u)) return;
			if (waiting && !blocked) { since = now; blocked = true; }
			else if (!waiting && blocked)
			{
				if (now >= since) record(scheduler_barrier, next, now - since);
				blocked = false;
			}
		}
	};

	template<class Clock>
	struct span
	{
		stage which;
		Clock clock;
		word generation = current();
		us started{};
		span(stage s, Clock c) : which(s), clock(c)
		{
			if (generation & 1u) started = clock();
		}
		~span()
		{
			if ((generation & 1u) && current() == generation)
			{
				const auto now = clock();
				if (now >= started) record(which, generation, now - started);
			}
		}
		span(const span&) = delete;
		span& operator=(const span&) = delete;
	};

	struct cpu_sample
	{
		us sampled_at{}, interval{}, ppu_time{}, spu_time{};
		word ppu_ready{}, ppu_wait{}, spu_ready{}, spu_wait{}, ppu_valid{}, spu_valid{};
	};
	// Local CSV and paired V2. Draw counts describe the submission that produced
	// the image. Pipeline completions are observed later on the copy thread.
	struct render_sample
	{
		us submit_gap{}, idle{}, gpu_wait{}, gpu_submit{}, fifo{}, jump{};
		word file_read_max{}, draws{}, batches{}, skipped_draws{}, pipeline_requests{}, spare_jobs{};
		bool pacing_enabled{};
	};
	struct frame
	{
		us at{}, duration{}, sync{}, label_before{}, label_after{}, fence{}, copy{};
		us empty{}, partial{}, mixed{}, pcm_empty{}, pcm_errors{}, ring_lost{}, host_missing{}, queue_us{}, queue_samples{};
		word compilers{}, new_spu{}, new_pipelines{};
		cpu_sample cpu{};
		std::array<measurement, stages> waits{};
		writer_site writer{};
		us observed{};
		render_sample render{};
	};

	struct writer_report
	{
		struct group
		{
			writer_site site{};
			us count{}, total{}, peak{}, slow{};
		};
		std::array<group, 32> sites{};
		us observed{}, frames{}, unknown{}, overflow{};

		// One sample per frame: the longest wait before a first overlapping
		// write. An overlapping write need not satisfy the semaphore.
		void add(const frame& f)
		{
			if (!f.observed) return;
			observed += f.observed;
			++frames;
			if (!f.writer.value) { ++unknown; return; }
			for (auto& g : sites)
			{
				if (g.count && g.site.value != f.writer.value) continue;
				g.site = f.writer;
				++g.count;
				g.total += f.label_before;
				g.peak = std::max(g.peak, f.label_before);
				g.slow += f.duration > 50'000;
				return;
			}
			++overflow;
		}
	};

	struct recorder
	{
		static constexpr unsigned capacity = 4096;
		std::vector<frame> rows;
		std::array<measurement, stages> totals{};
		cpu_sample cpu{};
		bool capturing{}, truncated{}, saved{}, failed{};
		void begin()
		{
			rows.clear();
			rows.reserve(capacity);
			totals = {};
			cpu = {};
			capturing = true;
			truncated = saved = failed = false;
		}
		void add(frame f)
		{
			if (!capturing) return;
			f.cpu = cpu;
			f.waits = drain();
			for (unsigned i = 0; i < stages; ++i)
			{
				auto& t = totals[i];
				const auto& m = f.waits[i];
				t.count += m.count;
				t.total += m.total;
				t.peak = std::max(t.peak, m.peak);
				t.severe += m.severe;
			}
			if (rows.size() == capacity)
			{
				truncated = true;
				return;
			}
			rows.push_back(f);
		}
	};

	// Keep V1 for pre-upgrade queued tests. V2 matches the local numeric
	// file exactly, including rendering counts. Writer IDs remain local.
	enum class csv_format { paired_v1, local };
	inline std::string csv(const std::vector<frame>& frames, bool truncated, csv_format format = csv_format::paired_v1)
	{
		std::string out;
		out.reserve(frames.size() * (format == csv_format::local ? 375 : 300));
		out = "active_time_us,frame_us,sync_us,label_before_us,label_after_us,fence_us,copy_us,empty,partial,mixed,pcm_empty,pcm_errors,ring_lost,host_missing_us,queue_mean_us,queue_observations,compilers,new_spu,new_pipelines,cpu_sample_at_us,cpu_sample_us,ppu_cpu_us,spu_cpu_us,ppu_ready,ppu_wait,spu_ready,spu_wait,ppu_cpu_valid,spu_cpu_valid,truncated";
		for (const char* name : names)
		{
			for (const char* suffix : {"_count", "_total_us", "_max_us", "_over30ms"})
			{
				out += ',';
				out += name;
				out += suffix;
			}
		}
		if (format == csv_format::local)
			out += ",submit_gap_us,rsx_idle_us,gpu_wait_us,gpu_submit_us,fifo_us,jump_us,file_read_max_us,"
				"draws,batches,skipped_draws,pipeline_requests,spare_jobs,pacing_enabled";
		out += '\n';
		for (const auto& f : frames)
		{
			out += std::to_string(f.at);
			auto field = [&](us value) { out += ','; out += std::to_string(value); };
			for (us v : {f.duration, f.sync, f.label_before, f.label_after, f.fence, f.copy,
				f.empty, f.partial, f.mixed, f.pcm_empty, f.pcm_errors, f.ring_lost, f.host_missing,
				f.queue_us, f.queue_samples, us{f.compilers}, us{f.new_spu}, us{f.new_pipelines}, f.cpu.sampled_at, f.cpu.interval,
				f.cpu.ppu_time, f.cpu.spu_time, us{f.cpu.ppu_ready}, us{f.cpu.ppu_wait},
				us{f.cpu.spu_ready}, us{f.cpu.spu_wait}, us{f.cpu.ppu_valid}, us{f.cpu.spu_valid}, us{truncated}})
				field(v);
			for (const auto& m : f.waits)
			{
				field(m.count);
				field(m.total);
				field(m.peak);
				field(m.severe);
			}
			if (format == csv_format::local)
			{
				const auto& r = f.render;
				for (us v : {r.submit_gap, r.idle, r.gpu_wait, r.gpu_submit, r.fifo, r.jump,
					us{r.file_read_max}, us{r.draws}, us{r.batches}, us{r.skipped_draws},
					us{r.pipeline_requests}, us{r.spare_jobs}, us{r.pacing_enabled}})
					field(v);
			}
			out += '\n';
		}
		return out;
	}
}
