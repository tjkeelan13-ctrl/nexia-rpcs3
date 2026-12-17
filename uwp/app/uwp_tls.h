#pragma once

#include <string_view>

namespace uwp_tls
{
	// Xbox apps use the bundled CA roots for HTTPS requests to GitHub and the patch service.
	inline std::string_view roots()
	{
#include "uwp_telemetry_roots.inc"
		return {s_telemetry_roots, sizeof(s_telemetry_roots) - 1};
	}
}
