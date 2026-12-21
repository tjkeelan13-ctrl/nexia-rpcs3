#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace uwp_iso
{
	// Owned by a single read-only image handle that excludes writers.
	// Directory parsing and game streaming both issue reads by byte offset.
	class read_ahead
	{
		using offset_t = std::uint64_t;
		static constexpr unsigned capacity = 64 * 1024;
		std::array<unsigned char, capacity> bytes;
		std::mutex mutex;
		const offset_t length;
		offset_t first{}, next{};
		unsigned valid{}, stride{};

	public:
		explicit read_ahead(offset_t size) : length(size) {}

		// On any miss, contention or failed speculation, leave the output
		// untouched and let the caller run its original exact-size read.
		template <class Read>
		bool serve(offset_t offset, void* out, unsigned count, Read read)
		{
			if (!count || count > capacity / 4 || offset >= length || count > length - offset)
				return false;
			std::unique_lock lock(mutex, std::try_to_lock);
			if (!lock) return false;

			const bool adjacent = next && offset == next;
			next = offset + count;
			if (!adjacent || stride != count) stride = 0;
			if (count <= valid && offset >= first && offset - first <= valid - count)
			{
				std::memcpy(out, bytes.data() + (offset - first), count);
				return true;
			}
			if (!adjacent) return false;

			// Grow only after a complete window of adjacent same-sized
			// requests. Short bursts and directory probes keep their original
			// budget. Reuse the same buffer and issue just one host request.
			unsigned target = std::clamp(count * 8, 4096u, capacity);
			if (stride >= 2048 && offset >= first && offset - first == valid)
				target = (std::min)(capacity, valid * 2);
			const auto amount = static_cast<unsigned>((std::min)(length - offset, offset_t{target}));
			if (amount == count) return false;
			valid = 0;
			if (!read(bytes.data(), amount))
			{
				next = 0;
				return false;
			}
			first = offset;
			valid = amount;
			stride = count;
			std::memcpy(out, bytes.data(), count);
			return true;
		}
	};
}
