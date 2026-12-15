#pragma once

#include <atomic>
#include <cstdint>
#include <string_view>

namespace uwp_rsx
{
	// Counts are local to the stall log. Never acquire a driver or queue
	// lock to find out which thread is blocked during a frame gap.
	inline std::atomic<unsigned> dma_waits{}, readback_waits{}, queue_submits{}, shell_copies{}, shell_presents{};
	struct activity
	{
		std::atomic<unsigned>& counter;
		explicit activity(std::atomic<unsigned>& value) : counter(value) { counter.fetch_add(1, std::memory_order_relaxed); }
		activity(const activity&) = delete;
		~activity() { counter.fetch_sub(1, std::memory_order_relaxed); }
	};

	// Owned by one texture cache. Only opt in the verified title ID and the
	// single-sample, native-resolution fallback. No changes to saved settings.
	struct reflection_sampling
	{
		bool enabled{};
		std::uint32_t feedback{}, expanded{}, cubes{}, unnormalized{};

		void begin(std::string_view title, bool single_sample, unsigned scale)
		{
			*this = {};
			enabled = title == "BCUS98148" && single_sample && scale == 100;
		}

		// A single-sample view cannot expose the RSX sample grid to a custom
		// resolve. Rebuild it with the existing nearest transfer, which also
		// keeps an attachment being written out of the texture descriptor.
		// Restrict expansion to complete pixels and bounded color images.
		bool copy_color(bool bound, unsigned samples, unsigned spp, unsigned bpp,
			unsigned x, unsigned y, unsigned w, unsigned h) const
		{
			if (!enabled || samples != 1 || !w || !h || !bpp || bpp > 4 ||
				std::uint64_t(w) * h > (16u << 20) / bpp)
				return false;
			if (spp == 1) return bound;
			if (spp != 2 && spp != 4) return false;
			return ((x | w) & 1u) == 0 && (spp == 2 || ((y | h) & 1u) == 0);
		}
	};

	// Keep large scene uploads in separate command lists. This counts bytes
	// since the last actual queue submission, independent of frame boundaries.
	struct blit_batch
	{
		static constexpr std::uint64_t limit = 16u << 20;
		std::uint64_t bytes{};
		unsigned splits{};
		bool enabled{};

		void begin(std::string_view title)
		{
			*this = {};
			enabled = title == "BCUS98372";
		}

		bool record(unsigned width, unsigned height, unsigned bpp, bool safe)
		{
			if (!enabled) return false;
			bytes += std::uint64_t(width) * height * bpp;
			if (!safe || bytes < limit) return false;
			++splits;
			return true;
		}

		void submitted() { bytes = 0; }
	};

	// Retry the very same transfer. A timeout never authorizes a host read
	// or a command buffer reset. Four 2 s windows fit inside the 10 s
	// renderer deadline. Real driver errors are terminal on the first call.
	inline constexpr unsigned dma_attempts = 4;
	template<typename Result, typename Wait, typename Report>
	Result await_dma(Result timeout, Wait wait, Report report)
	{
		for (unsigned n = 1; ; ++n)
		{
			const auto result = wait();
			if (n > 1 || result != Result{}) report(n, result);
			if (result != timeout || n == dma_attempts) return result;
		}
	}
}
