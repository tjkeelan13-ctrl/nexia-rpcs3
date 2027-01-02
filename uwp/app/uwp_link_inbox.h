#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace uwp_link_inbox
{
	struct qr_image
	{
		unsigned side = 0;
		std::vector<std::uint32_t> pixels;
	};

	// Static QR generation only. No sockets, pairing or transfer session.
	qr_image guide_code(const std::string& address);

	struct result
	{
		std::string url, host, error;
		bool folder = false;
	};

	// One user-initiated local session. A receipt is never authorization to download.
	using display = std::function<void(std::string, qr_image)>;
	result receive(const std::atomic<bool>& cancel, const display& ready);
}
