#include "../uwp_scanout.h"

#include <cassert>
#include <limits>

int main()
{
	using stats = uwp_rsx::scanout_stats;
	static_assert(stats::tiled_default("BCUS98372"));
	static_assert(!stats::tiled_default("BCUS98148") && !stats::tiled_default(""));
	stats report;
	report.begin("BCUS98148");
	assert(!report.record(1280, 720, 5120) && !report.width.load());
	report.begin("BCUS98372");
	assert(report.record(1280, 720, 5120));
	assert(report.width == 1280 && report.height == 720 && report.pitch == 5120);
	report.pitch_rejected = 3;
	report.begin("BCUS98372");
	assert(!report.pitch_rejected.load() && !report.width.load());
	report.begin("");
	assert(!report.record(1280, 720, 5120));

	constexpr unsigned local = 0xc0000000u, bytes = 5120 * 720;
	constexpr auto reject = [](unsigned pitch, bool swizzled, bool supported, unsigned address)
	{
		return stats::reject_pitch(1280, 720, 5120, pitch, swizzled, supported, address, local, bytes);
	};
	static_assert(reject(5376, false, true, local));
	static_assert(!reject(5120, false, true, local));
	static_assert(!reject(0, false, true, local));
	static_assert(!reject(5376, true, true, local));
	static_assert(!reject(5376, false, false, local));
	static_assert(!reject(5376, false, true, local - 4));
	static_assert(!reject(5376, false, true, local + 4));
	static_assert(!stats::reject_pitch(1280, 1, 5120, 5376, false, true, local, local, bytes));
	static_assert(!stats::reject_pitch(1280, 720, 5116, 5120, false, true, local, local, bytes));
	static_assert(!stats::reject_pitch(1280, 720, 5120, 5376, false, true, 0xfffff000u, local, 0xffffffffu));

	// A padded Vulkan row can end exactly at the last active pixel.
	constexpr unsigned offset = 256, span = 5376 * 719 + 5120;
	static_assert(stats::map_bytes(1280, 720, 5120, 0, 5120, bytes, bytes) == bytes);
	static_assert(stats::map_bytes(1280, 720, 5120, offset, 5376, span, span + offset) == span);
	static_assert(!stats::map_bytes(1280, 720, 5120, offset, 5376, span - 1, span + offset));
	static_assert(!stats::map_bytes(1280, 720, 5120, offset, 5376, span, span + offset - 1));
	static_assert(!stats::map_bytes(1280, 720, 5120, 0, 5116, bytes, bytes));
	static_assert(!stats::map_bytes(1280, 720, 5116, 0, 5120, bytes, bytes));
	static_assert(!stats::map_bytes(1280, 720, 5120, 1, 5120, bytes, bytes + 1));
	static_assert(!stats::map_bytes(1280, 0, 5120, 0, 5120, bytes, bytes));
	constexpr auto largest = std::numeric_limits<std::uint64_t>::max();
	static_assert(!stats::map_bytes(1280, 720, 5120, 0, largest - 3, largest, largest));
	static_assert(!stats::map_bytes(1280, 720, 5120, largest - 3, 5120, largest, largest));
}
