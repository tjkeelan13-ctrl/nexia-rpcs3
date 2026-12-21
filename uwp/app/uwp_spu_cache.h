#pragma once

#include "uwp_compile_work.h"
#include "uwp_spu_objects.h"
#include "uwp_spu_startup_report.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

namespace uwp_spu
{
	// Read one complete SPU word per step using the same CRC-16 recurrence
	// as earlier caches. No aligned loads or host byte order assumptions.
	inline std::uint16_t crc16(const std::uint8_t* data, std::size_t length)
	{
		static constexpr auto table = []()
		{
			std::array<std::array<std::uint16_t, 256>, 4> values{};
			for (unsigned i = 0; i < 256; ++i)
			{
				const unsigned x = i ^ (i >> 4);
				values[0][i] = static_cast<std::uint16_t>((x << 12) ^ (x << 5) ^ x);
			}
			for (unsigned shift = 1; shift < 4; ++shift)
			{
				for (unsigned i = 0; i < 256; ++i)
				{
					const auto prev = values[shift - 1][i];
					values[shift][i] = static_cast<std::uint16_t>((prev << 8) ^ values[0][prev >> 8]);
				}
			}
			return values;
		}();
		std::uint16_t crc = 0xffff;
		while (length >= 4)
		{
			crc = table[3][(crc >> 8) ^ data[0]] ^ table[2][(crc & 255) ^ data[1]]
				^ table[1][data[2]] ^ table[0][data[3]];
			data += 4;
			length -= 4;
		}
		while (length--)
			crc = static_cast<std::uint16_t>((crc << 8) ^ table[0][(crc >> 8) ^ *data++]);
		return crc;
	}

	enum class mode { gameplay, quick, standard };

	inline constexpr const char* name(mode value)
	{
		switch (value)
		{
		case mode::quick: return "Quick";
		case mode::standard: return "Standard";
		default: return "Gameplay";
		}
	}

	inline constexpr mode saved_mode(std::string_view value, bool legacy_standard)
	{
		for (auto option : {mode::gameplay, mode::quick, mode::standard})
			if (value == name(option)) return option;
		return legacy_standard ? mode::standard : mode::gameplay;
	}

	inline std::atomic<mode> selected{mode::gameplay}, last_mode{mode::gameplay};
	inline std::atomic<bool> building{false}, measured{false};
	inline std::atomic<std::uint32_t> built{}, cached{}, elapsed_ms{}, peak{}, active{};
	// Translation sites, counted once while emitting IR, never in the
	// generated machine code. Replaying a cached object still builds IR.
	inline std::atomic<std::uint32_t> blends{}, byte_selectors{}, rotated_selectors{}, short_gets{}, tail_gets{};

	// Nexia has historically saved Automatic as six (the XMB/PPU ceiling).
	// A newly selected manual limit is distinguishable via this preference.
	inline std::atomic<bool> use_llvm_limit{false};

	inline std::uint32_t startup_ms(std::chrono::steady_clock::duration duration)
	{
		return static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
	}

	// A pack can be held twice while parsing. Leave the interpreter its own
	// job budget and keep the normal compiler reserve intact. An unavailable
	// memory sample selects the serial read path.
	inline constexpr bool overlap_pack_read(std::uint64_t usage, std::uint64_t limit,
		std::uint32_t headroom_mb, std::uint32_t job_mb)
	{
		const auto reserve = std::max<std::uint64_t>(1280, headroom_mb) + std::max<std::uint64_t>(128, job_mb);
		return usage && usage < limit && limit - usage >= (reserve << 20) + 2 * object_pack::max_file;
	}

	// The private archive is independent of interpreter generation. Join
	// before sizing compiler workers or allowing access to any object.
	template <typename Read>
	class pack_reader
	{
		using clock = std::chrono::steady_clock;
		Read read;
		clock::duration elapsed{};
		std::thread worker;
		bool pending;

		void run()
		{
			const auto start = clock::now();
			read();
			elapsed = clock::now() - start;
		}

	public:
		pack_reader(bool enabled, bool parallel, Read load) : read(load), pending(enabled)
		{
			if (pending && parallel) worker = std::thread([this] { run(); });
		}
		~pack_reader() { if (worker.joinable()) worker.join(); }

		void finish(startup_report& report)
		{
			if (!pending) return;
			const auto start = clock::now();
			if (worker.joinable()) worker.join();
			else run();
			report.pack_wait_ms = startup_ms(clock::now() - start);
			report.pack_ms = startup_ms(elapsed);
			pending = false;
		}
	};

	// Called only while rebuilding a game's saved SPU programs. Leave small
	// batches, cold starts, manual caps and Standard on the original path.
	inline constexpr std::uint32_t startup_workers(mode policy, bool limited, std::size_t saved,
		std::uint32_t normal, std::uint32_t hardware, std::uint64_t usage, std::uint64_t limit,
		std::uint32_t headroom_mb, std::uint32_t job_mb, std::string_view title = {})
	{
		constexpr unsigned target = 8;
		// For the two measured Gameplay caches the full LLVM passes took
		// longer with eight than six workers on an eight-thread Series X.
		if (policy == mode::gameplay && hardware == target &&
			(title == "BCUS98148" || title == "BCUS98372"))
			return normal;
		if (limited || policy == mode::standard || saved < 256 || normal != 6 || hardware < target)
			return normal;

		// Require a working probe and budget for all eight jobs plus another
		// 512 MiB of growth (compiler contexts and retained JIT code). Don't
		// weaken the default safety margin if the user has tuned it down.
		const std::uint64_t reserve_mb = std::max<std::uint64_t>(1280, headroom_mb)
			+ target * std::max<std::uint64_t>(128, job_mb) + 512;
		return usage && usage < limit && (limit - usage) >= (reserve_mb << 20) ? target : normal;
	}

	// The game cannot dispatch SPU code until the startup workers have joined.
	// Build a single final dispatcher per occupied prefix instead of throwing
	// away a partial decision tree every time a worker adds another block.
	class startup_batch
	{
		static constexpr unsigned word_count = (1u << 20) / 64;
		std::vector<std::atomic<std::uint64_t>> dirty;
		static inline thread_local startup_batch* current = nullptr;
		static inline thread_local std::vector<std::uint32_t>* scratch = nullptr;
		const mode policy;
		object_pack* const objects;
		const std::size_t minimum;

	public:
		explicit startup_batch(mode choice, object_pack* pack = nullptr, std::size_t threshold = object_pack::min_words)
			: dirty(choice == mode::standard ? 0 : word_count), policy(choice), objects(pack), minimum(threshold) {}

		static object_pack* archive(std::size_t words = object_pack::min_words)
		{
			return current && current->policy == mode::gameplay && words >= current->minimum ? current->objects : nullptr;
		}

		struct binding
		{
			startup_batch* previous = current;
			std::vector<std::uint32_t>* previous_scratch = scratch;
			std::vector<std::uint32_t> words;
			explicit binding(startup_batch& batch)
			{
				current = batch.dirty.empty() ? nullptr : &batch;
				scratch = current ? &words : nullptr;
			}
			~binding() { scratch = previous_scratch; current = previous; }
			binding(const binding&) = delete;
			binding& operator=(const binding&) = delete;
		};

		// Dispatch batching and pass reuse are independent of LLVM's code quality.
		static bool batched() { return current != nullptr; }
		static bool quick() { return current && current->policy == mode::quick; }

		// The analyzer reserves 10,000 words. A validated replay installs the
		// original compact vector and leaves that scratch buffer on its worker.
		static void borrow_words(std::vector<std::uint32_t>& data, std::vector<std::uint32_t>* dispatch_words = nullptr)
		{
			if (scratch) data.swap(*scratch);
			else if (dispatch_words && dispatch_words->capacity()) data.swap(*dispatch_words);
		}

		// Live discovery also reserves at least 10,000 words. The runtime
		// takes ownership of that vector for the entire game. Retain only
		// the instructions and recycle its empty buffer on this SPU thread
		// before publishing anything. Avoid copying already dense programs.
		static void compact_live(std::vector<std::uint32_t>& data, std::vector<std::uint32_t>& dispatch_words)
		{
			if (scratch || data.capacity() < 1024 || data.size() > data.capacity() / 2) return;
			std::vector<std::uint32_t> compact(data);
			data.swap(compact);
			compact.clear();
			dispatch_words.swap(compact);
		}

		static void recycle_words(std::vector<std::uint32_t>& data)
		{
			if (!scratch) return;
			data.clear();
			data.swap(*scratch);
		}

		static bool defer(std::uint32_t instruction)
		{
			if (!current) return false;
			const auto slot = instruction >> 12;
			current->dirty[slot / 64].fetch_or(std::uint64_t{1} << (slot % 64), std::memory_order_relaxed);
			return true;
		}

		// Snapshot each occupied prefix once after all compilers have joined.
		// Independent prefixes can then be finalized on separate workers.
		std::vector<std::uint32_t> keys() const
		{
			std::vector<std::uint32_t> result;
			for (unsigned i = 0; i < dirty.size(); ++i)
			{
				auto bits = dirty[i].load(std::memory_order_relaxed);
				for (; bits; bits &= bits - 1)
					result.push_back((i * 64 + std::countr_zero(bits)) << 12);
			}
			return result;
		}

		// Called after join, with all function pointers installed.
		template <typename Build>
		bool flush(Build build)
		{
			for (unsigned i = 0; i < dirty.size(); ++i)
			{
				auto bits = dirty[i].load(std::memory_order_relaxed);
				for (; bits; bits &= bits - 1)
				{
					const auto slot = i * 64 + std::countr_zero(bits);
					if (!build(slot << 12)) return false;
				}
			}
			return true;
		}
	};

	// After DSE, a single returning block cannot contain a loop. Without
	// PHIs its SSA uses run strictly forward. If every chain ends at a
	// store, an observable tail call or the return, ADCE has no dead chain
	// or control flow to remove. Reject anything else, including self-loops.
	template <typename Function, typename ObservableTail>
	bool complete_straight_line(const Function& function, ObservableTail observable_tail)
	{
		if (function.size() != 1) return false;
		const auto& block = function.front();
		using instruction = std::remove_cvref_t<decltype(block.back())>;
		if (block.empty() || block.back().getOpcode() != instruction::Ret) return false;
		for (const auto& value : block)
		{
			const auto op = value.getOpcode();
			if (op == instruction::PHI) return false;
			if (value.use_empty() && op != instruction::Store && op != instruction::Ret && !observable_tail(value))
				return false;
		}
		return true;
	}

	// The two store passes can only erase a store in the presence of
	// another writer to that register, or sink a store from a block with
	// several targets. Avoid building both dominator trees when neither
	// is possible. Leave all barrier and reachability decisions to LLVM.
	template <std::size_t RegisterCount, typename Blocks>
	bool may_move_stores(const Blocks& blocks)
	{
		if (blocks.size() < 2) return false;
		std::array<bool, RegisterCount> seen{};
		for (const auto& entry : blocks)
		{
			const auto& block = entry.second;
			for (std::size_t reg = 0; reg < RegisterCount; ++reg)
			{
				if (!block.store[reg]) continue;
				if (seen[reg] || !block.bb || block.bb->targets.size() > 1) return true;
				seen[reg] = true;
			}
		}
		return false;
	}

	// The first LLVM store pass can erase stores but never adds any. Cache
	// candidate blocks in the same order as the original scan. Always test
	// the live store pointer because an earlier iteration may have erased it.
	template <typename Block, std::size_t RegisterCount>
	class store_writers
	{
		std::array<std::vector<Block*>, RegisterCount> writers;
	public:
		template <typename Blocks>
		const std::vector<Block*>& get(std::size_t reg, const Blocks& blocks)
		{
			auto& list = writers[reg];
			// Called only for a register that has at least one live writer.
			if (list.empty())
			{
				for (const auto& entry : blocks)
					if (entry.second->store[reg]) list.push_back(entry.second);
			}
			return list;
		}
	};

	struct compile_job
	{
		compile_job()
		{
			const auto count = ++active;
			auto prev = peak.load();
			while (prev < count && !peak.compare_exchange_weak(prev, count)) {}
		}
		~compile_job() { --active; }
	};

	// Registration is counted before the work is made visible. A canceled
	// pending batch can be cleared by shutdown before the last worker leaves.
	struct optimizer_job
	{
		const std::uint32_t session = startup_generation();

		static void release_one(std::atomic<std::uint32_t>& gauge)
		{
			auto n = gauge.load(std::memory_order_relaxed);
			while (n && !gauge.compare_exchange_weak(n, n - 1, std::memory_order_relaxed)) {}
		}

		optimizer_job()
		{
			release_one(live_pending);
			live_active.fetch_add(1, std::memory_order_relaxed);
		}
		~optimizer_job()
		{
			if (startup_generation() == session) release_one(live_active);
		}
		optimizer_job(const optimizer_job&) = delete;
		optimizer_job& operator=(const optimizer_job&) = delete;
	};

	// Batch the tiny header/payload reads without mapping a potentially large USB cache.
	template <typename Read>
	class reader
	{
		Read m_read;
		std::vector<std::uint8_t> m_buffer;
		std::size_t m_at = 0, m_used = 0;
	public:
		explicit reader(Read read, std::size_t size = 256 * 1024) : m_read(read), m_buffer(size) {}

		bool take(void* dest, std::size_t count)
		{
			auto* out = static_cast<std::uint8_t*>(dest);
			while (count)
			{
				if (m_at == m_used)
				{
					m_at = 0;
					m_used = m_read(m_buffer.data(), m_buffer.size());
					if (!m_used || m_used > m_buffer.size()) return false;
				}
				const auto n = std::min(count, m_used - m_at);
				std::memcpy(out, m_buffer.data() + m_at, n);
				out += n;
				count -= n;
				m_at += n;
			}
			return true;
		}
	};

	inline std::uint32_t function_end(const std::vector<std::uint32_t>& addresses, std::size_t index, std::uint32_t end)
	{
		if (index + 1 < addresses.size() && addresses[index + 1] > addresses[index])
			return std::min(addresses[index + 1], end);
		return end;
	}

	// Size-first ordering retains the original largest-first scheduling and
	// lexicographic ordering within each size. Equal programs have equal sizes,
	// so one sort is enough to place all duplicates together.
	template <typename Programs>
	void order_cached_programs(Programs& programs)
	{
		std::sort(programs.begin(), programs.end(), [](const auto& lhs, const auto& rhs)
		{
			if (lhs.data.size() != rhs.data.size()) return lhs.data.size() > rhs.data.size();
			return lhs < rhs;
		});
		programs.erase(std::unique(programs.begin(), programs.end()), programs.end());
	}

	// Saved programs are sorted largest first. Use otherwise empty slots
	// down to one word, excluding a tied size if it would overflow the
	// record budget. The pack gives the former >=32-word tier first claim
	// on space. Leave speculative starts and very large caches alone.
	template <typename Programs>
	std::size_t replay_threshold(const Programs& programs)
	{
		if (programs.empty()) return object_pack::min_words;
		if (programs.size() <= object_pack::max_records) return 1;
		const auto cutoff = programs[object_pack::max_records].data.size();
		return cutoff >= object_pack::min_words ? object_pack::min_words : cutoff + 1;
	}

	// The drained precompile queue is a linked list. Index its immutable sections
	// once, before launching workers, rather than walking it for every function.
	template <typename Section>
	class section_index
	{
		struct entry { std::size_t end; const Section* section; };
		std::vector<entry> entries;
	public:
		struct location { const Section* section = nullptr; std::size_t index = 0; };

		template <typename Sections>
		explicit section_index(const Sections& sections)
		{
			std::size_t end = 0;
			for (const auto& section : sections)
			{
				if (section.funcs.empty()) continue;
				end += section.funcs.size();
				entries.push_back({end, &section});
			}
		}

		location find(std::size_t index) const
		{
			const auto it = std::upper_bound(entries.begin(), entries.end(), index,
				[](std::size_t i, const entry& item) { return i < item.end; });
			if (it == entries.end()) return {};
			const auto start = it == entries.begin() ? 0 : (it - 1)->end;
			return {it->section, index - start};
		}
	};

	// Only the scheduler owns the vector. The profiler updates atomic counters
	// in a node-based map whose entries stay alive until scheduler shutdown.
	// Keep stable pointers so a burst requires no hash lookups on each scan.
	template <typename Item, typename Counter>
	class hot_queue
	{
		struct entry
		{
			Item* item;
			const Counter* samples;
			std::uint64_t previous{}, last_delta{};
		};
		std::vector<entry> pending;
		unsigned turn{};
	public:
		bool empty() const { return pending.empty(); }
		std::size_t size() const { return pending.size(); }
		void push(Item* item, const Counter& samples) { pending.push_back({item, &samples, samples.load()}); }

		Item* take(bool prioritize_live = false)
		{
			if (pending.empty()) return nullptr;
			std::size_t best = 0;
			std::uint64_t high = 0, recent_high = 0;
			// The profiler's counts last the whole game. During a large
			// transition prefer code sampled on the last two dispatches,
			// before older one-shot work. Keep every fourth pick on the
			// original cumulative rule, and keep all unsampled work queued.
			const bool recent_first = prioritize_live && ++turn % 4;
			for (std::size_t i = 0; i < pending.size(); ++i)
			{
				auto& candidate = pending[i];
				const std::uint64_t score = candidate.samples->load();
				const std::uint64_t gain = score >= candidate.previous ? score - candidate.previous : 0;
				const std::uint64_t recent = recent_first ? gain + candidate.last_delta : 0;
				candidate.previous = score;
				candidate.last_delta = gain;
				if (recent > recent_high || (recent == recent_high && score > high))
				{
					recent_high = recent;
					high = score;
					best = i;
				}
			}
			auto* item = pending[best].item;
			pending[best] = pending.back();
			pending.pop_back();
			return item;
		}
	};

	// Predict how many jobs can actually enter the compile gate. Keep the
	// first waiter even when completely blocked, so memory relief can run.
	// The real gate still checks every job against fresh measurements.
	inline constexpr std::uint32_t runtime_workers(std::uint32_t configured, std::uint64_t used,
		std::uint64_t cap, std::uint32_t reserve_mib, std::uint32_t job_mib)
	{
		if (configured < 2 || !used || !cap) return configured;
		const std::uint64_t floor = std::uint64_t{reserve_mib} << 20;
		if (used >= cap || cap - used <= floor) return 1;
		if (!job_mib) return configured;
		const auto slots = 1 + (cap - used - floor - 1) / (std::uint64_t{job_mib} << 20);
		return slots < configured ? static_cast<std::uint32_t>(slots) : configured;
	}

	using uwp_work::least_loaded;

	// A memory probe can narrow the dispatch prefix while an optimizer
	// outside it is still running. Count that job even when the CPU budget
	// permits the entire new prefix. Leave the next hot block in the
	// profiler until there is room instead of parking it at the memory gate.
	template <typename Load>
	bool defer_idle_worker(std::uint32_t available, std::uint32_t slots,
		std::uint32_t limit, std::uint32_t workers, Load load)
	{
		return available < slots && limit < workers && uwp_work::optimizer_full(limit, workers, load);
	}

	// Leave waiting work in the profiler. The next free worker can take the
	// hottest block even if another worker is busy with a long compile.
	template <typename Load>
	std::uint32_t next_worker(std::uint32_t start, std::uint32_t count, Load load)
	{
		if (!count) return 0;
		const auto index = least_loaded(start, count, load);
		return load(index) == 0 ? index : count;
	}
}
