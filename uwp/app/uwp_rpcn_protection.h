#pragma once

#include <string>
#include <string_view>

namespace uwp_rpcn_protection
{
	// Local Xbox user only. Use the account worker for these synchronous
	// calls. Both buffers are binary, nonempty and limited to 32 KiB.
	// Failure leaves the caller's destination unchanged.
	bool seal(std::string_view plaintext, std::string& protected_bytes);
	bool open(std::string_view protected_bytes, std::string& plaintext);
}
