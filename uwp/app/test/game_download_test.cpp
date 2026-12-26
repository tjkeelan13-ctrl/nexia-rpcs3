// Synthetic PS3 headers only. Full game validation belongs to RPCS3 on the console.
#include "uwp_game_download.h"

#include <cassert>
#include <iostream>

using namespace uwp_game_download;

int main(int argc, char** argv)
{
	assert(argc == 2);
	const std::string base = argv[1];
	progress listing;
	std::vector<entry> games;
	const auto error = browse(base, listing, games);
	if (!error.empty()) std::cerr << error << '\n';
	assert(error.empty() && games.size() == 2);
	assert(games[0].name == "Demo Disc.ISO" && games[1].name == "Update.pkg");
	assert(games[0].url == "http://" + base + "/Demo%20Disc.ISO");
	assert(games[0].key_url == "http://" + base + "/Demo%20Disc.dkey");
	assert(games[1].key_url.empty());
	assert(read_sidecar(games[0].key_url) == "00112233445566778899AABBCCDDEEFF");
	assert(read_sidecar(base + "/invalid.key").empty());
	assert(read_sidecar(base + "/oversize.key").empty());
	assert(read_sidecar(games[0].key_url, true).empty());
	assert(read_sidecar(base + "/short.rap", true).empty());
	assert(read_sidecar(base + "/long.rap", true).empty());
	progress shared;
	std::vector<entry> addons;
	assert(browse(base + "/addons", shared, addons).empty() && addons.size() == 5);
	assert(addons[0].name == "Ambiguous.pkg" && !addons[0].content_id.empty() && addons[0].license_url.empty());
	assert(addons[1].name == "Demo.iso" && addons[1].content_id.empty() && addons[1].license_url.empty());
	assert(addons[2].name == "Invalid.pkg" && addons[2].content_id.empty() && addons[2].license_url.empty());
	assert(addons[3].name == "Remote.pkg" && !addons[3].content_id.empty() && addons[3].license_url.empty());
	assert(addons[4].content_id == "UP9000-BCUS12345_00-TESTCONTENT00001");
	assert(addons[4].license_url == "http://" + base + "/addons/" + addons[4].content_id + ".RAP");
	assert(read_sidecar(addons[4].license_url, true).empty());
	assert(read_sidecar(addons[4].license_url).empty());
	progress only_licenses;
	assert(!browse(base + "/licenses", only_licenses, addons).empty() && addons.empty());
	progress selected;
	assert(browse(base + "/selected", selected, addons).empty() && addons.size() == 5);
	assert(addons[0].name == "First.pkg" && addons[0].content_id.empty() && addons[0].license_url.empty());
	assert(addons[1].name == "Paired.pkg" && addons[1].content_id.ends_with("4") && !addons[1].license_url.empty());
	assert(addons[2].name == "Second.pkg" && addons[2].content_id.empty() && addons[2].license_url.empty());
	assert(addons[3].content_id.ends_with("1") && addons[3].url.empty() && !addons[3].license_url.empty());
	assert(addons[4].content_id.ends_with("7") && addons[4].url.empty() && !addons[4].license_url.empty());
	assert(read_sidecar(addons[4].license_url, true).empty()); // No license redirects.
	progress collection;
	assert(browse(base + "/collection", collection, addons).empty() && addons.size() == 512);
	assert(addons.front().content_id == "UP9000-BCUS12345_00-0000000000000000");
	assert(addons.back().content_id == "UP9000-BCUS12345_00-0000000000000511");
	progress large;
	std::vector<entry> bad;
	assert(!browse(base + "/too-large", large, bad).empty() && bad.empty());

	constexpr auto plenty = 100ull << 30;
	format type{};
	std::string output;
	unsigned writes = 0;
	const auto save = [&](const char* data, std::size_t size)
	{
		output.append(data, size);
		++writes;
		return true;
	};
	progress disc;
	assert(download(games[0].url, disc, plenty, save, type).empty());
	assert(type == format::iso && disc.total == 1048576 && disc.received == 1048576);
	assert(output.size() == 1048576 && output.substr(0x8001, 5) == "CD001" && writes <= 4);
	progress package;
	output.clear();
	assert(download(games[1].url + "?key=private", package, plenty, save, type).empty());
	assert(type == format::pkg && output.size() == 512);
	output.clear();

	progress retry;
	const auto before = writes;
	assert(download(base + "/first%20file.pkg?part=1&sig=AZ%2b+6", retry, plenty, save, type).empty());
	assert(type == format::pkg && output.size() == 512 && retry.received == 512 && writes == before + 1);
	output.clear();
	progress permanent;
	const auto rejected = download(base + "/permanent?secret", permanent, plenty, save, type);
	assert(rejected.find("400") != std::string::npos && rejected.find("secret") == std::string::npos);
	assert(type == format::unknown && output.empty() && permanent.received == 0);
	progress forbidden;
	assert(!download(base + "/forbidden", forbidden, plenty, save, type).empty());
	assert(read_sidecar(base + "/denied.rap", true).empty());

	for (const std::string path : {"/badcrc.zip", "/damaged.zip", "/multi.zip", "/text.zip", "/partial", "/truncated", "/wrong-size", "/wrong-platform", "/web", "/redirect", "/empty", "/missing", "/no-size"})
	{
		progress p;
		const auto failure = download(base + path + "?secret", p, plenty, save, type);
		assert(!failure.empty() && failure.find("secret") == std::string::npos && type == format::unknown);
		if (path == "/badcrc.zip" || path == "/damaged.zip") assert(failure.find("checksum") != std::string::npos);
		if (!path.ends_with(".zip")) assert(output.empty());
		output.clear();
	}
	for (const auto* url : {"ftp://server/game", "http://example.com/file", "http://172.32.0.1/", "http://192.168.1.1@evil.com",
		"https://user:password@example.com/game", "file:///game", "http://10.0.0.1\\@example.org", "http://169.254.1.1/x"})
	{
		progress p;
		assert(download(url, p, plenty, save, type).starts_with("Enter an HTTPS"));
	}
	for (const auto* archive : {"/stored.zip", "/deflated.zip", "/zip64.zip", "/full.zip", "/streamed.zip"})
	{
		progress zip;
		output.clear();
		const auto result = download(base + archive, zip, plenty, save, type);
		if (!result.empty()) std::cerr << archive << " " << result << '\n';
		assert(result.empty() && zip.unpacking && type == format::iso);
		assert(output.size() == 1048576 && output.substr(0x8001, 5) == "CD001" && output.back() == 'W');
	}
	progress too_big;
	assert(!download(base + "/deflated.zip", too_big, (128ull << 20) + 30000, save, type).empty());
	progress space;
	assert(download(base + "/large", space, 4ull << 30, save, type).find("free space") != std::string::npos);
	progress pkg_space;
	assert(download(games[1].url, pkg_space, (128ull << 20) + 512, save, type).find("both") != std::string::npos);
	progress full;
	assert(download(games[0].url, full, plenty, [](const char*, std::size_t) { return false; }, type).find("writes") != std::string::npos);
	progress cancel;
	assert(download(games[0].url, cancel, plenty, [&](const char*, std::size_t)
	{
		cancel.cancel();
		return true;
	}, type) == "Download cancelled.");
	assert(cancel.received < cancel.total && type == format::unknown);
	std::cout << "Game download checks passed\n";
}
