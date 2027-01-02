#pragma once

#include <algorithm>
#include <charconv>
#include <string>
#include <string_view>

namespace uwp_rpcn_record
{
	using std::string_view;
	inline bool alnum(char c)
	{
		return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
	}

	inline bool valid_host(string_view host)
	{
		if (host.empty() || host.size() > 128) return false;
		const auto colon = host.find(':');
		if (colon != string_view::npos)
		{
			const auto port = host.substr(colon + 1);
			unsigned value = 0;
			if (port.empty() || port.size() > 5) return false;
			const auto parsed = std::from_chars(port.data(), port.data() + port.size(), value);
			if (parsed.ec != std::errc{} || parsed.ptr != port.data() + port.size() || !value || value > 65535) return false;
			host = host.substr(0, colon);
		}
		return !host.empty() && alnum(host.front()) && alnum(host.back()) &&
			host.find("..") == string_view::npos &&
			std::all_of(host.begin(), host.end(), [](char c) { return alnum(c) || c == '-' || c == '.'; });
	}

	// Neither the host nor the user name can inject a field. No YAML or
	// paths from a removable drive are ever imported into the emulator.
	struct login
	{
		string_view host, name, derived, token;

		bool valid() const
		{
			return valid_host(host) && name.size() >= 3 && name.size() <= 16 &&
				std::all_of(name.begin(), name.end(), [](char c) { return alnum(c) || c == '-' || c == '_'; }) &&
				derived.size() == 64 && std::all_of(derived.begin(), derived.end(), [](char c)
				{
					return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
				}) &&
				(token.empty() || (token.size() == 16 && std::all_of(token.begin(), token.end(), [](char c)
				{
					return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z');
				})));
		}

		std::string encode() const
		{
			std::string out;
			if (valid()) out.append(host).append("\n").append(name).append("\n").append(derived).append("\n").append(token);
			return out;
		}
	};

	// The returned views borrow the authenticated buffer for the duration of import.
	inline login decode(string_view bytes)
	{
		login result{};
		for (auto field : {&result.host, &result.name, &result.derived})
		{
			const auto pos = bytes.find('\n');
			if (pos == string_view::npos) return {};
			*field = bytes.substr(0, pos);
			bytes.remove_prefix(pos + 1);
		}
		result.token = bytes;
		return result.valid() ? result : login{};
	}

	inline std::string recovery_path(string_view hdd, string_view local)
	{
		// Never write secrets to the guest mount, an arbitrary VFS path, or
		// app storage that would be removed on uninstall.
		if (hdd.size() < 2 || local.empty() || hdd.front() < 'A' || hdd.front() > 'Z' ||
			hdd.front() == local.front() || hdd.front() + ('a' - 'A') == local.front() ||
			hdd.substr(1) != ":/RPCS3/dev_hdd0/") return {};
		return std::string(hdd.substr(0, hdd.size() - string_view("dev_hdd0/").size())) + "Nexia-RPCN.backup";
	}
}
