#pragma once

#include <atomic>
#include <cstdint>
#include <string_view>

namespace uwp_rsx
{
	// A guest can append more glyphs before a queued protection takes
	// effect. Watch small single-level masks from the first bind. Other
	// formats need evidence of a rewrite at the same address.
	struct texture_upload_watch
	{
		enum class reason { ordinary, mask, rewrite };
		static constexpr reason classify(bool sampled_2d, unsigned levels, unsigned width, unsigned height,
			std::uint64_t bytes, bool mask, bool rewritten)
		{
			// buffered_section::reset hashes uploads smaller than one page.
			if (!sampled_2d || levels != 1 || !width || !height || width > 1024 || height > 1024 ||
				bytes < 4096 || bytes > (1u << 20))
				return reason::ordinary;
			if (mask) return reason::mask;
			return rewritten ? reason::rewrite : reason::ordinary;
		}

		// Only the synchronous region.protect call on this thread gets
		// the hint. Nested calls restore their caller's classification.
		static inline thread_local reason current{};
		const reason previous = current;
		explicit texture_upload_watch(reason value) { current = value; }
		texture_upload_watch(const texture_upload_watch&) = delete;
		texture_upload_watch& operator=(const texture_upload_watch&) = delete;
		~texture_upload_watch() { current = previous; }
	};

	struct texture_protection
	{
		enum class mode { inactive, selective, all };
		std::atomic<mode> policy{};
		std::atomic<unsigned> immediate{}, conflicts{}, masks{}, rewrites{};

		void begin(std::string_view title)
		{
			immediate = 0;
			conflicts = 0;
			masks = 0;
			rewrites = 0;
			// Retain the existing full protection for the LBP2 import prompt.
			policy = title == "BCUS98372" ? mode::all : mode::selective;
		}

		bool end() { return policy.exchange(mode::inactive) != mode::inactive; }

		// Called under the RSX memory manager's queue lock. An older pending
		// protection on the same pages must take effect before this one.
		template<typename Find, typename Flush, typename Protect>
		bool try_read_only(Find find_conflict, Flush flush_prefix, Protect protect)
		{
			const auto active = policy.load(std::memory_order_relaxed);
			const auto hint = texture_upload_watch::current;
			if (active == mode::inactive ||
				(active == mode::selective && hint == texture_upload_watch::reason::ordinary))
				return false;
			if (const auto count = find_conflict())
			{
				flush_prefix(count);
				conflicts.fetch_add(1, std::memory_order_relaxed);
			}
			protect();
			immediate.fetch_add(1, std::memory_order_relaxed);
			if (hint == texture_upload_watch::reason::mask) masks.fetch_add(1, std::memory_order_relaxed);
			if (hint == texture_upload_watch::reason::rewrite) rewrites.fetch_add(1, std::memory_order_relaxed);
			return true;
		}
	};

	inline texture_protection texture_watches;
}
