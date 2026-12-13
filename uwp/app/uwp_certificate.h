#pragma once

#include "uwp_diagnostics.h"
#include "../../rpcs3/Emu/Cell/Modules/cellSsl_loader.h"

namespace uwp_diagnostics
{
	inline void record_certificate(cell_ssl::result status)
	{
		using cell_ssl::result;
		std::uint32_t bit = 0;
		switch (status)
		{
		case result::sized: bit = cert_sized; break;
		case result::copied: bit = cert_copied; break;
		case result::empty: bit = cert_empty; break;
		case result::unavailable: bit = cert_missing; break;
		case result::read_failure: bit = cert_io; break;
		case result::no_buffer: bit = cert_no_buffer; break;
		case result::too_small: bit = cert_short; break;
		case result::invalid_address: bit = cert_address; break;
		}
		flags.fetch_or(bit, std::memory_order_relaxed);
	}
}
