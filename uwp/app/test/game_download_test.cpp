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

	for (const std::string path : {"/partial", "/truncated", "/wrong-size", "/wrong-platform", "/web", "/redirect", "/empty", "/missing", "/no-size"})
	{
		progress p;
		const auto failure = download(base + path + "?secret", p, plenty, save, type);
		assert(!failure.empty() && failure.find("secret") == std::string::npos && type == format::unknown);
		assert(output.empty());
	}
	for (const auto* url : {"ftp://server/game", "http://example.com/file", "http://172.32.0.1/", "http://192.168.1.1@evil.com",
		"https://user:password@example.com/game", "file:///game", "http://10.0.0.1\\@example.org", "http://169.254.1.1/x"})
	{
		progress p;
		assert(download(url, p, plenty, save, type).starts_with("Enter an HTTPS"));
	}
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
