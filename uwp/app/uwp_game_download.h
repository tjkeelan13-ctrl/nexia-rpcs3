#pragma once

#include <atomic>
#include <optional>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace uwp_game_download
{
	enum class format { unknown, iso, pkg };
	enum class phase { receiving, cancelled, checking };

	struct progress
	{
		std::atomic<bool> unpacking{false};
		std::atomic<phase> state{phase::receiving};
		std::atomic<std::uint64_t> received{0}, total{0};

		void cancel()
		{
			auto expected = phase::receiving;
			state.compare_exchange_strong(expected, phase::cancelled);
		}
	};

	struct entry
	{
		std::string name, url;
		std::string key_url{};
		// Index hints only. Recheck the downloaded PKG before using a matching license.
		// A license-only Game Share entry has no game URL. Its name is the
		// content ID. Read license_url only on a confirmed matching install
		// or import, and only when a local license is missing.
		std::string content_id{}, license_url{};
	};

	using sink = std::function<bool(const char*, std::size_t)>;

	// The source stays in memory. Errors are safe to display without exposing signed URLs.
	// Optional personal sidecar supplied by a shared directory listing.
	std::string read_sidecar(std::string url, bool license = false);
	bool validate_source(std::string& url, bool folder);
	std::string browse(std::string url, progress& prog, std::vector<entry>& games);
	std::string download(std::string url, progress& prog, std::uint64_t free_bytes, const sink& write, format& type,
		std::optional<std::uint64_t> separate_install_free = std::nullopt);
}
