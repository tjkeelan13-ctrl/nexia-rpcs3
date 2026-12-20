#pragma once

// NEXIA_LOG_V1. Only locally generated counters and specific bounded timing
// fields cross the wire. No text substitutions, log lines, paths, hashes,
// thread IDs, game IDs, PCs or guest-supplied strings are serialized.
#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace uwp_log_upload
{
	inline constexpr std::size_t columns = 8;
	inline constexpr std::string_view header = "event,elapsed_ms,count,total,peak,first_ms,last_ms,exit\n";

	namespace detail
	{
		using view = std::string_view;
		using number = std::uint64_t;

		// Stable event IDs. Each observation contributes 1 unless the name
		// specifies a measurement or a counter. Gauges are sampled, e.g.
		// evicted_pipelines is cumulative and must not be summed. For
		// session counters 17–23 use the highest value, since some drivers
		// report the same counters twice during shutdown.
		enum event : std::size_t
		{
			records = 0, warnings, errors, fatal, rsx_errors,
			preload_adds = 5, runtime_adds, preload_pipeline_ms, runtime_pipeline_ms,
			retired_pipelines = 9, compile_waits, app_mib, heap_mb, budget_mb, texture_mb,
			live_pipelines = 15, evicted_pipelines, requests, spare_jobs, outstanding,
			skipped_draws = 20, skipped_hud, deswizzles, early_submissions, texture_trims,
			cache_kb = 25, save_ms, stuck_saver_phase_ms, stall_ms, spu_builds, spu_compile_ms,
			mlaa = 31, optimizer_waiters, present_max_us, hitches, sampled_zero_yields,
			queue_claims = 36, helper_claims, deep_claims, promotions, queue_peak, queue_wait_ms,
			sets_reused = 42, sets_changed, rescue_success, rescue_deferred,
			draw_pso_compile_us = 46, draw_pso_load_us, variant_failed_disabled, variant_failed_u16, variant_failed_u32,
			graphics_pso_failed = 51, list_close_failed, list_reset_failed, allocator_reset_failed,
			event_count
		};

		struct sample
		{
			number count{}, total{}, peak{}, first{}, last{};

			void add(number at, number value = 1)
			{
				if (!count || at < first) first = at;
				last = (std::max)(last, at);
				++count;
				total += value;
				peak = (std::max)(peak, value);
			}
		};

		inline bool take(view& s, view prefix)
		{
			if (!s.starts_with(prefix)) return false;
			s.remove_prefix(prefix.size());
			return true;
		}

		inline bool digits(view& s, number& n, number limit, std::size_t width = 0)
		{
			if (s.empty()) return false;
			const auto r = std::from_chars(s.data(), s.data() + s.size(), n);
			const auto used = static_cast<std::size_t>(r.ptr - s.data());
			if (r.ec != std::errc{} || used > 10 || (width && used != width) || n > limit) return false;
			s.remove_prefix(used);
			return true;
		}

		// Fixed precision as emitted by RPCS3. Never scan a free-form string
		// for the next number. Each value must match its surrounding literals.
		inline bool field(view& s, view prefix, number& n, view suffix, unsigned decimals = 0)
		{
			if (!take(s, prefix) || !digits(s, n, decimals ? 86400 : 0xffffffffu)) return false;
			if (decimals)
			{
				number part{};
				if (!take(s, ".") || !digits(s, part, 999, decimals)) return false;
				for (unsigned i = 0; i < decimals; ++i) n *= 10;
				n += part;
			}
			return take(s, suffix);
		}

		struct record
		{
			number at{};
			char severity{};
			bool preload{};
			view message{};
		};

		inline bool parse(view s, record& r)
		{
			if (!take(s, "\xc2\xb7") || s.size() < 17 || view{"!AWESFTUN"}.find(s.front()) == view::npos)
				return false;
			r.severity = s.front();
			s.remove_prefix(1);
			number h{}, m{}, sec{}, us{};
			if (!take(s, " ") || !digits(s, h, 999) || !take(s, ":") || !digits(s, m, 59, 2) ||
				!take(s, ":") || !digits(s, sec, 59, 2) || !take(s, ".") || !digits(s, us, 999999, 6) ||
				!take(s, " ")) return false;
			r.at = ((h * 60 + m) * 60 + sec) * 1000 + us / 1000;
			r.preload = s.starts_with("{RSX Worker ");
			if (s.starts_with("{"))
			{
				const auto end = s.find("} ");
				if (end == view::npos || end > 512) return false;
				s.remove_prefix(end + 2);
			}
			r.message = s;
			return true;
		}

		// Match only the fixed diagnostics below. "RSX Worker" means cache
		// preload. Runtime here includes non-worker setup on the RSX thread.
		// Pipeline timings reflect only calls logged by VKProgramPipeline.
		using bucket = std::array<sample, event_count>;
		// Only match whole messages emitted by the bundled Xbox Dozen
		// patches. Mesa stderr carries no timestamp, so keep these in a
		// single session aggregate with zero time fields. LOG_V1 stores
		// counts only for failures. The driver limits draw timings to the
		// first 200 logged variants across the lifetime of the process.
		inline void measure_driver(view s, bucket& b, std::uint32_t* first = nullptr)
		{
			take(s, "MESA: ");
			if (!take(s, "warning: ")) take(s, "error: ");
			if (!take(s, "dzn: ")) return;
			number tenths{};
			if (s.starts_with("PSO variant made at draw time: "))
			{
				if (!field(s, "PSO variant made at draw time: ", tenths, " ms (", 1)) return;
				if (s == "from the PSO library)") b[draw_pso_load_us].add(0, tenths * 100);
				else if (s == "compiled)" || s == "compiled, not in the PSO library)")
					b[draw_pso_compile_us].add(0, tenths * 100);
				return;
			}
			// %08x always emits eight lowercase hex characters. The
			// failure branch can only report HRESULTs with the high bit set.
			constexpr view failure = " failed: 0x";
			const auto pos = s.find(failure);
			if (pos == view::npos) return;
			const auto operation = s.substr(0, pos);
			s.remove_prefix(pos + failure.size());
			if (s.size() < 8 || s.front() < '8' ||
				s.substr(0, 8).find_first_not_of("0123456789abcdef") != view::npos) return;
			const auto hex = s.substr(0, 8);
			s.remove_prefix(8);
			const auto failed = [&](event kind)
			{
				b[kind].add(0);
				// The incident's existing GPU code can hold a well-known
				// HRESULT. Never accept arbitrary bytes or change LOG_V1.
				if (!first || *first) return;
				if (hex == "80070057") *first = 0x80070057u; // invalid argument
				else if (hex == "8007000e") *first = 0x8007000eu; // allocation
				else if (hex == "887a0005") *first = 0x887a0005u; // removed
				else if (hex == "887a0006") *first = 0x887a0006u; // hung
				else if (hex == "887a0007") *first = 0x887a0007u; // reset
				else if (hex == "887a0001") *first = 0x887a0001u; // invalid call
				else if (hex == "80004005") *first = 0x80004005u; // unspecified
			};
			if (operation == "CreatePipelineState for a pipeline variant")
			{
				if (s == " (strip cut 0)") failed(variant_failed_disabled);
				if (s == " (strip cut 1)") failed(variant_failed_u16);
				if (s == " (strip cut 2)") failed(variant_failed_u32);
			}
			else if (operation == "CreatePipelineState for a graphics pipeline" && s.empty())
				failed(graphics_pso_failed);
			else if (operation == "ID3D12GraphicsCommandList::Close" && s.empty())
				failed(list_close_failed);
			else if (operation == "ID3D12GraphicsCommandList::Reset" &&
				(s == " (list type 0)" || s == " (list type 1)" || s == " (list type 2)" || s == " (list type 3)"))
				failed(list_reset_failed);
			else if (operation == "ID3D12CommandAllocator::Reset" && s.empty())
				failed(allocator_reset_failed);
		}

		inline void measure(const record& r, bucket& b)
		{
			const auto add = [&](event e, number value = 1) { b[e].add(r.at, value); };
			view s = r.message;
			if (r.severity == 'W') add(warnings);
			if (r.severity == 'E') add(errors);
			if (r.severity == 'F') add(fatal);
			if ((r.severity == 'E' || r.severity == 'F') && s.starts_with("RSX: ")) add(rsx_errors);

			number x{}, y{}, z{}, w{};
			if (take(s, "RSX: "))
			{
				if (s.starts_with("Add program (vp id = "))
				{
					if (s.ends_with(")") && s.find(", fp id = ") != view::npos)
						add(r.preload ? preload_adds : runtime_adds);
					return;
				}
				if (s.starts_with("VK: graphics pipeline took "))
				{
					if (field(s, "VK: graphics pipeline took ", x, "s (", 3) && s.ends_with("s total)"))
						add(r.preload ? preload_pipeline_ms : runtime_pipeline_ms, x);
					return;
				}
				if (!take(s, "UWP")) return;
				if (take(s, " pipelines: "))
				{
					number a{}, c{}, d{}, other{};
					if (field(s, "async requests=", x, " ") && field(s, "spare jobs=", y, " ") &&
						field(s, "peak outstanding before dispatch=", z, " ") &&
						field(s, "skipped draws none=", w, " ") && field(s, "even=", a, " ") &&
						field(s, "odd=", c, " ") && field(s, "both=", d, " ") && field(s, "other=", other, "") && s.empty())
					{
						add(requests, x);
						add(spare_jobs, y);
						add(outstanding, z);
						add(skipped_draws, w + a + c + d + other);
					}
				}
				else if (take(s, " VRAM: heap 0: "))
				{
					if (!field(s, "blocks ", w, " MB, ") || !field(s, "used ", x, " MB, ") ||
						!field(s, "budget ", y, " MB | pools MB: ") || x > 65536 || y > 65536) return;
					add(heap_mb, x);
					add(budget_mb, y);
					const auto pos = s.find(" | texture cache ");
					if (pos == view::npos) return;
					s.remove_prefix(pos);
					if (field(s, " | texture cache ", z, " MB (") && z <= 65536) add(texture_mb, z);
					if (const auto from = s.find(", recent sets reused "); from != view::npos)
					{
						auto values = s.substr(from);
						if (field(values, ", recent sets reused ", x, " / ") &&
							field(values, "", y, " changed tables since last report | ") && x <= y)
						{
							add(sets_reused, x);
							add(sets_changed, y);
						}
					}
					const auto end = s.rfind(" | ");
					if (end == view::npos) return;
					s.remove_prefix(end);
					if (field(s, " | ", x, " pipelines (") && field(s, "", y, " evicted)") && s.empty())
					{
						add(live_pipelines, x);
						add(evicted_pipelines, y);
					}
				}
				else if (take(s, " optimizer: "))
				{
					if (field(s, "", x, " waiting, no compiler running, target ") &&
						field(s, "", y, ", retired ") && field(s, "", z, " cold pipelines") && s.empty())
						add(retired_pipelines, z);
				}
				else if (take(s, " HUD: "))
				{
					if (field(s, "candidate draws=", x, " ") && field(s, "skipped for pipeline=", y, " vertex refreshes="))
						add(skipped_hud, y);
				}
				else if (take(s, " texture: "))
				{
					if (field(s, "", x, " large deswizzles, ") && field(s, "", y, " early submissions") && s.empty())
					{
						add(deswizzles, x);
						add(early_submissions, y);
					}
				}
				else if (take(s, " hitches: "))
				{
					if (field(s, "", x, " in 10 s")) add(hitches, x);
				}
				else if (take(s, ": "))
				{
					if (take(s, "gameplay pipeline queue: "))
					{
						number n{}, wait{};
						if (field(s, "", x, " claimed, ") && field(s, "", y, " by helpers, ") &&
							field(s, "", z, " from beyond first 64, ") && field(s, "", w, " normal priority, ") &&
							field(s, "peak ", n, " waiting, ") && field(s, "longest queue wait ", wait, " ms", 1) && s.empty())
						{
							add(queue_claims, x);
							add(helper_claims, y);
							add(deep_claims, z);
							add(promotions, w);
							add(queue_peak, n);
							add(queue_wait_ms, (wait + 5) / 10);
						}
					}
					else if (take(s, "last local pipeline snapshot "))
					{
						const bool saved = take(s, "saved");
						if ((saved || take(s, "deferred")) && field(s, " (", x, " KB)") && s.empty())
							add(saved ? rescue_success : rescue_deferred);
					}
					else if (s.starts_with("video memory at ") && s.find(", trimmed the texture cache on the frame boundary (") != view::npos)
						add(texture_trims);
					else if (take(s, "the pipeline cache saver is stuck "))
					{
						// Measures the entire last phase (e.g. hashing, quota
						// checks and writing), not a synchronous frame stall.
						if ((take(s, "writing the file") || take(s, "renaming the file") ||
							take(s, "checking the snapshot") || take(s, "checking local space") ||
							take(s, "opening the temporary file") || take(s, "closing the file") ||
							take(s, "checking the saved file") || take(s, "getting the cache data") || take(s, "waiting")) &&
							field(s, " (", x, " ms), leaving it to finish in the background") && s.empty())
							add(stuck_saver_phase_ms, x);
					}
					else if (s.starts_with("pipeline cache: loaded "))
					{
						if (field(s, "pipeline cache: loaded ", x, " KB from ") && x <= 1048576) add(cache_kb, x);
					}
					else if (field(s, "saved the pipeline cache (", x, " KB, ") &&
						field(s, "", y, " pipelines made this session) in ") && field(s, "", z, " ms ("))
						add(save_ms, z);
				}
			}
			else if (take(s, "SYS: UWP"))
			{
				if (s.starts_with(": compile waits for memory (")) add(compile_waits);
				else if (take(s, ": app memory "))
				{
					if (field(s, "", x, " GB of ", 3) && field(s, "", y, " GB (", 3) && x <= 65536 && y <= 65536)
						add(app_mib, (x * 1024 + 500) / 1000);
				}
				else if (take(s, " stall: frames resumed after "))
				{
					if (field(s, "", x, "s", 2) && s.empty()) add(stall_ms, x * 10);
				}
				else if (take(s, " optimizer (30 s): "))
				{
					if (field(s, "", x, " queued, ") && field(s, "", y, " optimized, ") &&
						field(s, "", z, " new memory waits, ") && field(s, "", w, " still waiting") && s.empty())
						add(optimizer_waiters, w);
				}
				else if (take(s, " PPU poll timing (30 s): "))
				{
					if (field(s, "", x, " us inside LV2 sleep handoff, ") && field(s, "", y, " deadlines reached in handoff, ") &&
						field(s, "", z, " zero yields sampled (1/16), ") && field(s, "", w, " pending") && s.empty())
						add(sampled_zero_yields, z);
				}
			}
			else if (take(s, "SPU: "))
			{
				if (s.starts_with("Building function 0x")) add(spu_builds);
				else if (take(s, "SPU on-demand compile [0x"))
				{
					const auto end = s.find("] took ");
					if (end == view::npos || end > 8) return;
					s.remove_prefix(end);
					if (field(s, "] took ", x, "s (", 3) && s.ends_with("s total)")) add(spu_compile_ms, x);
				}
			}
			else if (take(s, "ppu_loader: UWP SPU MLAA: "))
			{
				if (s.starts_with("Fast, ")) add(mlaa, 1);
				else if (s.starts_with("Restored, ")) add(mlaa, 2);
				else if (s.starts_with("Skipped, ")) add(mlaa, 3);
				else if (s.starts_with("Mixed, ")) add(mlaa, 4);
			}
			else if (take(s, "UWPPRESENT: "))
			{
				while (take(s, " ")) {}
				if (field(s, "", x, " fps avg, frame interval avg ", 1) && field(s, "", y, " ms max ", 1) &&
					field(s, "", z, " ms, RSX readback handoff ", 1)) add(present_max_us, z * 100);
			}
		}

		template <typename Fn>
		inline void scan(view tail, Fn fn)
		{
			while (!tail.empty())
			{
				const auto end = tail.find('\n');
				if (end == view::npos) break; // Partial last record during play.
				auto line = tail.substr(0, end);
				tail.remove_prefix(end + 1);
				if (line.size() > 8192) continue;
				if (line.ends_with('\r')) line.remove_suffix(1);
				record r;
				if (parse(line, r)) fn(r, tail);
			}
		}
	}

	// Only a verified launch slice of the driver log is eligible.
	// Some Dozen builds already report which state changes passed
	// their internal diagnostics. Read those results only. Never submit
	// an alternate pipeline, or join different failures into one mask.
	inline std::uint32_t first_driver_error(std::string_view driver, std::uint32_t* evidence = nullptr)
	{
		detail::bucket counts{};
		std::uint32_t result{}, accepted{};
		bool tested = false;
		if (evidence) *evidence = 0;
		while (!driver.empty())
		{
			const auto end = driver.find('\n');
			if (end == driver.npos) break;
			auto line = driver.substr(0, end);
			driver.remove_prefix(end + 1);
			if (line.ends_with('\r')) line.remove_suffix(1);
			if (line.size() > 192) continue;
			std::uint32_t current{};
			detail::measure_driver(line, counts, &current);
			if (current)
			{
				if (result) break;
				result = current;
				if (!evidence || line.find("dzn: CreatePipelineState for a ") == line.npos) break;
				continue;
			}
			if (!result) continue;
			detail::take(line, "MESA: ");
			detail::take(line, "error: ");
			if (line.starts_with("dzn: CreatePipelineState ")) break;
			if (!detail::take(line, "dzn:   retry with ")) continue;
			constexpr std::string_view checks[] = {
				"depth-stencil1 as plain depth-stencil", "no flags", "no sample desc",
				"no blend", "no rasterizer", "no depth-stencil state or format",
				"plain ds, no flags/sample/blend", "only root signature, VS, topology",
				"only root signature, VS, PS, topology, RT formats", "strip cut disabled",
				"rasterizer bias/conservative/forced samples/line AA cleared",
				"rasterizer solid/no cull/depth clip", "depth bounds test off",
				"depth and stencil off", "no pixel shader", "no geometry shader"
			};
			for (unsigned i = 0; i < 16; ++i)
			{
				auto suffix = line;
				if (!detail::take(suffix, checks[i]) || !detail::take(suffix, ": 0x") || suffix.size() != 8 ||
					suffix.find_first_not_of("0123456789abcdef") != suffix.npos) continue;
				tested = true;
				if (suffix == "00000000") accepted |= 1u << i;
			}
		}
		if (tested && evidence)
		{
			// Source checkpoint 7, operation 220 or 221. The low 16
			// bits of a valid marker must be nonzero.
			*evidence = (7u << 24) | (accepted ? (220u << 16) | accepted : (221u << 16) | 1u);
		}
		return result;
	}

	// Only inspect bytes written during this one Vulkan call. A variant
	// failure, conflicting HRESULT or incomplete probe is inconclusive.
	// Nothing here requests a second PSO or changes the shader.
	inline bool rejected_pixel_stage(std::string_view interval)
	{
		bool rejected = false, without_pixel = false;
		while (!interval.empty())
		{
			const auto end = interval.find('\n');
			if (end == interval.npos) return false;
			auto line = interval.substr(0, end);
			interval.remove_prefix(end + 1);
			if (line.ends_with('\r')) line.remove_suffix(1);
			detail::take(line, "MESA: ");
			detail::take(line, "error: ");
			if (!detail::take(line, "dzn: ")) continue;
			if (line.starts_with("CreatePipelineState ") || line.find(" failed: 0x") != line.npos)
			{
				if (rejected || line != "CreatePipelineState for a graphics pipeline failed: 0x80070057")
					return false;
				rejected = true;
			}
			else if (line.starts_with("  retry with "))
			{
				if (!rejected) return false;
				if (line == "  retry with no pixel shader: 0x00000000") without_pixel = true;
				if (!line.ends_with(": 0x80070057") && !line.ends_with(": 0x00000000")) return false;
			}
		}
		return rejected && without_pixel;
	}

	// Parse a bounded, current-session tail on the upload worker only. Older
	// observations are aggregated per type. Preserve 60 recent one-second
	// bins so a burst of shader compiles remains visible around a timed test.
	// "first_ms" and "last_ms" are process-relative, elapsed_ms is relative
	// to the first timestamped record in this capture. A retry reuses the CSV.
	inline std::string csv(std::string_view tail, bool exit, std::string_view driver = {})
	{
		using namespace detail;
		constexpr std::size_t seconds = 60;
		static_assert(1 + (seconds + 1) * (draw_pso_compile_us - 1) + (event_count - draw_pso_compile_us) <= 4096);
		sample all;
		auto session = tail;
		scan(tail, [&](const record& r, view rest)
		{
			if (r.message.starts_with("UWPUI: UWP: booting '"))
			{
				session = rest;
				all = {};
			}
			all.add(r.at);
		});
		std::vector<bucket> bins(seconds + 1);
		scan(session, [&](const record& r, view)
		{
			const auto age = (all.last - r.at) / 1000;
			measure(r, bins[age < seconds ? seconds - static_cast<std::size_t>(age) : 0]);
		});
		std::string out(header);
		const auto emit = [&](number code, const sample& a)
		{
			out += std::to_string(code);
			const number elapsed = code < draw_pso_compile_us ? a.first - all.first : 0;
			for (const auto v : {elapsed, a.count, a.total, a.peak, a.first, a.last})
			{
				out += ',';
				out += std::to_string(v);
			}
			out += exit ? ",1\n" : ",0\n";
		};
		emit(records, all);
		for (const auto& bin : bins)
			for (std::size_t i = 1; i < draw_pso_compile_us; ++i)
				if (bin[i].count) emit(i, bin[i]);
		bucket mesa{};
		while (!driver.empty())
		{
			const auto end = driver.find('\n');
			if (end == driver.npos) break;
			auto line = driver.substr(0, end);
			driver.remove_prefix(end + 1);
			if (line.ends_with('\r')) line.remove_suffix(1);
			if (line.size() <= 192) measure_driver(line, mesa);
		}
		for (std::size_t i = draw_pso_compile_us; i < event_count; ++i)
			if (mesa[i].count) emit(i, mesa[i]);
		return out;
	}
}
