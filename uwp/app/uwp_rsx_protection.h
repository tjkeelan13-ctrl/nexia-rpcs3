#pragma once

#include <atomic>
#include <string_view>

namespace uwp_rsx
{
	// For LBP2's missing letters on the import prompt, try installing
	// protection immediately so the next write invalidates the old view.
	struct texture_protection
	{
		std::atomic<bool> enabled{};
		std::atomic<unsigned> immediate{}, conflicts{};

		void begin(std::string_view title)
		{
			immediate = 0;
			conflicts = 0;
			enabled = title == "BCUS98372";
		}

		// Called under the RSX memory manager's queue lock. An older pending
		// protection on the same pages must take effect before this one.
		template<typename Find, typename Flush, typename Protect>
		bool try_read_only(Find find_conflict, Flush flush_prefix, Protect protect)
		{
			if (!enabled.load(std::memory_order_relaxed)) return false;
			if (const auto count = find_conflict())
			{
				flush_prefix(count);
				conflicts.fetch_add(1, std::memory_order_relaxed);
			}
			protect();
			immediate.fetch_add(1, std::memory_order_relaxed);
			return true;
		}
	};

	inline texture_protection texture_watches;
}
