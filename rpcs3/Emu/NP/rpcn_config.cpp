#include "stdafx.h"
#include "rpcn_config.h"
#include "Utilities/File.h"
#ifdef RPCS3_UWP
#include "uwp/app/uwp_rpcn_files.h"
#include "uwp/app/uwp_rpcn_protection.h"
#include "uwp/app/uwp_rpcn_record.h"
#endif

cfg_rpcn g_cfg_rpcn;

LOG_CHANNEL(rpcn_log, "rpcn");

#ifdef RPCS3_UWP
namespace
{
	constexpr std::string_view sealed_header = "Nexia.RPCN.local.1\n";
}

bool cfg_rpcn::save_protected(bool replace_locked) const
{
	if ((!replace_locked && storage_state() == storage::locked) || !fs::create_path(fs::get_config_dir(true)))
		return false;

	std::string plain = to_string(), sealed;
	uwp_rpcn_files::wipe_at_exit clear{plain};
	if (!uwp_rpcn_protection::seal(plain, sealed))
		return false;

	// Verify a round trip before replacing even a legacy, unprotected login.
	std::string verified;
	uwp_rpcn_files::wipe_at_exit clear_verified{verified};
	if (!uwp_rpcn_protection::open(sealed, verified) || verified != plain ||
		!uwp_rpcn_files::write_local(get_path(), std::string(sealed_header) + sealed))
		return false;
	m_storage = storage::protected_local;
	return true;
}

void cfg_rpcn::load()
{
	// The client also calls load() while validating tentative credentials.
	// Read once on the emulator's startup thread and reuse the in-memory state.
	std::call_once(m_loaded, [this]
	{
		from_default();
		std::string bytes;
		uwp_rpcn_files::wipe_at_exit clear{bytes};
		switch (uwp_rpcn_files::read(get_path(), 33 * 1024, bytes))
		{
		case uwp_rpcn_files::read_result::absent:
			m_storage = storage::empty;
			return;
		case uwp_rpcn_files::read_result::failed:
			return;
		case uwp_rpcn_files::read_result::ok:
			break;
		}

		const bool sealed = bytes.starts_with(sealed_header);
		if (sealed)
		{
			std::string unsealed;
			if (!uwp_rpcn_protection::open(std::string_view(bytes).substr(sealed_header.size()), unsealed))
				return;
			bytes.swap(unsealed);
		}

		// Accept only complete records emitted by earlier Nexia/RPCS3 builds.
		// Unknown containers, bad keys and truncated files stay untouched.
		if ((!bytes.starts_with("Version: 2\n") && !bytes.starts_with("Version: 1\n")) ||
			bytes.find("\nHost: ") == std::string::npos || bytes.find("\nNPID: ") == std::string::npos ||
			bytes.find("\nPassword: ") == std::string::npos || bytes.find("\nToken: ") == std::string::npos ||
			bytes.find('\0') != std::string::npos || !from_string(bytes) || !uwp_rpcn_record::valid_host(get_host()) ||
			(version != 1 && version != 2))
		{
			from_default();
			return;
		}
		// cfg::node::from_string is permissive. Never migrate a truncated
		// record by silently substituting defaults for missing fields.
		std::string canonical = to_string();
		uwp_rpcn_files::wipe_at_exit clear_canonical{canonical};
		if (canonical != bytes)
		{
			from_default();
			return;
		}
		const bool old_format = version == 1;
		if (old_format)
		{
			password.from_string("");
			version.set(2);
		}

		if (!get_password().empty() &&
			!uwp_rpcn_record::login{get_host(), npid.to_string(), get_password(), get_token()}.valid())
		{
			from_default();
			return;
		}
		m_storage = sealed ? storage::protected_local : storage::legacy;
		if ((!sealed || old_format) && !save_protected())
			rpcn_log.warning("RPCN migration deferred. Existing file left intact.");
	});
}

void cfg_rpcn::save() const
{
	if (!save_protected())
		rpcn_log.error("Could not protect the RPCN settings. Existing file left intact.");
}
#else
void cfg_rpcn::load()
{
	const std::string path = cfg_rpcn::get_path();

	if (fs::file cfg_file(path, fs::read); cfg_file)
	{
		rpcn_log.notice("Loading RPCN config. Path: %s", path);
		from_string(cfg_file.to_string());
	}
	else
	{
		rpcn_log.notice("RPCN config missing. Using default settings. Path: %s", path);
		from_default();
	}

	// Update config from old version(s)
	if (version == 1)
	{
		password.from_string("");
		version.set(2);
		save();
	}
}

void cfg_rpcn::save() const
{
#ifdef _WIN32
	const std::string path_to_cfg = fs::get_config_dir(true);
	if (!fs::create_path(path_to_cfg))
	{
		rpcn_log.error("Could not create path: %s", path_to_cfg);
	}
#endif

	const std::string path = cfg_rpcn::get_path();

	if (!cfg::node::save(path))
	{
		rpcn_log.error("Could not save config: %s (error=%s)", path, fs::g_tls_error);
	}
}
#endif

std::string cfg_rpcn::get_path()
{
	return fs::get_config_dir(true) + "rpcn.yml";
}

std::string cfg_rpcn::generate_npid()
{
	std::string gen_npid = "RPCS3_";

	const char list_chars[] = {'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X',
		'Y', 'Z', 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z'};

	std::srand(static_cast<u32>(time(nullptr)));

	for (int i = 0; i < 10; i++)
	{
		gen_npid += list_chars[std::rand() % (sizeof(list_chars))];
	}

	return gen_npid;
}

std::string cfg_rpcn::get_host() const
{
	return host.to_string();
}

std::vector<std::pair<std::string, std::string>> cfg_rpcn::get_hosts()
{
	std::vector<std::pair<std::string, std::string>> vec_hosts;
	const std::string host_str = hosts.to_string();
	const auto hosts_list = fmt::split_sv(host_str, {"|||"});

	for (const auto& cur_host : hosts_list)
	{
		auto desc_and_host = fmt::split(cur_host, {"|"});
		if (desc_and_host.size() != 2)
		{
			rpcn_log.error("Invalid host in the list of hosts: %s", cur_host);
			continue;
		}
		vec_hosts.push_back(std::make_pair(std::move(desc_and_host[0]), std::move(desc_and_host[1])));
	}

	if (vec_hosts.empty())
	{
		hosts.from_default();
		save();
		return get_hosts();
	}

	return vec_hosts;
}

std::string cfg_rpcn::get_npid()
{
	std::string final_npid = npid.to_string();
	if (final_npid.empty())
	{
		final_npid = cfg_rpcn::generate_npid();
#ifndef RPCS3_UWP
		save();
#endif
	}

	return final_npid;
}

std::string cfg_rpcn::get_password() const
{
	return password.to_string();
}

std::string cfg_rpcn::get_token() const
{
	return token.to_string();
}

bool cfg_rpcn::get_ipv6_support() const
{
	return ipv6_support.get();
}

void cfg_rpcn::set_host(std::string_view host)
{
	this->host.from_string(host);
}

void cfg_rpcn::set_npid(std::string_view npid)
{
	this->npid.from_string(npid);
}

void cfg_rpcn::set_password(std::string_view password)
{
	this->password.from_string(password);
}

void cfg_rpcn::set_token(std::string_view token)
{
	this->token.from_string(token);
}

void cfg_rpcn::set_ipv6_support(bool ipv6_support)
{
	this->ipv6_support.set(ipv6_support);
}

void cfg_rpcn::set_hosts(const std::vector<std::pair<std::string, std::string>>& vec_hosts)
{
	std::string final_string;
	for (const auto& [cur_desc, cur_host] : vec_hosts)
	{
		fmt::append(final_string, "%s|%s|||", cur_desc, cur_host);
	}

	if (final_string.empty())
	{
		hosts.from_default();
		return;
	}

	final_string.resize(final_string.size() - 3);
	hosts.from_string(final_string);
}

bool cfg_rpcn::add_host(std::string_view new_description, std::string_view new_host)
{
	auto cur_hosts = get_hosts();

	for (const auto& [cur_desc, cur_host] : cur_hosts)
	{
		if (cur_desc == new_description && cur_host == new_host)
			return false;
	}

	cur_hosts.push_back(std::make_pair(std::string(new_description), std::string(new_host)));
	set_hosts(cur_hosts);

	return true;
}

bool cfg_rpcn::del_host(std::string_view del_description, std::string_view del_host)
{
	// Do not delete default server
	if (del_description == "Official RPCN Server" && del_host == "np.rpcs3.net")
	{
		return true;
	}

	auto cur_hosts = get_hosts();

	for (auto it = cur_hosts.begin(); it != cur_hosts.end(); it++)
	{
		if (it->first == del_description && it->second == del_host)
		{
			cur_hosts.erase(it);
			set_hosts(cur_hosts);
			return true;
		}
	}

	return false;
}

std::optional<std::pair<std::string, u16>> parse_rpcn_host(std::string_view host)
{
#ifdef RPCS3_UWP
	if (!uwp_rpcn_record::valid_host(host)) return std::nullopt;
#endif
	if (host.empty())
	{
		rpcn_log.error("RPCN host is empty!");
		return std::nullopt;
	}

	auto splithost = fmt::split(host, {":"});
	if (splithost.size() != 1 && splithost.size() != 2)
	{
		rpcn_log.error("RPCN host is invalid!");
		return std::nullopt;
	}

	u16 port = 31313;

	if (splithost.size() == 2)
	{
		port = ::narrow<u16>(std::stoul(splithost[1]));
		if (port == 0)
		{
			rpcn_log.error("RPCN port is invalid!");
			return std::nullopt;
		}
	}

	return std::make_pair(std::move(splithost[0]), port);
}
