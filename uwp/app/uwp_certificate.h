#pragma once

#include "uwp_diagnostics.h"
#include "../../rpcs3/Emu/Cell/Modules/cellSsl_loader.h"

namespace uwp_diagnostics
{
	inline void record_certificate(cell_ssl::result status, std::uint64_t requested = 0)
	{
		using cell_ssl::result;
		std::uint32_t bit = 0;
		switch (status)
		{
		case result::sized: bit = cert_sized; break;
		case result::copied: bit = cert_copied; break;
		case result::empty: bit = cert_empty; break;
		case result::unavailable:
			missing_roots = requested & cell_ssl::known_flags;
			bit = cert_missing;
			break;
		case result::read_failure: bit = cert_io; break;
		case result::no_buffer: bit = cert_no_buffer; break;
		case result::too_small: bit = cert_short; break;
		case result::invalid_address: bit = cert_address; break;
		}
		flags.fetch_or(bit, std::memory_order_relaxed);
	}

	inline bool needs_certificate_repair(std::uint32_t state)
	{
		return (state & cert_missing) && !(state & (cert_copied | cert_sized | fatal | device_lost | memory_error));
	}
}

namespace uwp_firmware
{
	// Before a first launch look for any readable firmware root. After a
	// failed request check that exact selection, including the PS3 remapping.
	template <class Open>
	bool has_certificate(std::uint64_t requested, Open open)
	{
		const bool normal = (requested & (std::uint64_t{1} << (cell_ssl::BaltimoreCert - 1))) != 0;
		for (unsigned i = 1; i <= cell_ssl::cert_count; ++i)
		{
			if (requested && !(requested & (std::uint64_t{1} << (i - 1)))) continue;
			auto file = open(cell_ssl::file_id(i, normal));
			if (!file) continue;
			const auto size = file.size();
			char first{};
			if (size && size <= cell_ssl::bundle_limit && file.read(&first, 1) == 1) return true;
		}
		return false;
	}
}
