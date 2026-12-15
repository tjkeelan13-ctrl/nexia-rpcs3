#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace uwp_rpcn_recovery
{
	inline constexpr std::size_t min_passphrase = 12;
	inline constexpr std::size_t max_passphrase = 64;
	inline constexpr std::size_t max_plaintext = 2048;
	inline constexpr std::size_t max_encrypted = max_plaintext + 52;

	// Binary, passphrase-protected recovery file for explicit export/import.
	// All limits count bytes. Run on a worker and discard the passphrase
	// after use. On any failure the destination remains unchanged.
	bool seal(std::string_view plaintext, std::string_view passphrase, std::string& encrypted);
	bool open(std::string_view encrypted, std::string_view passphrase, std::string& plaintext);
}
