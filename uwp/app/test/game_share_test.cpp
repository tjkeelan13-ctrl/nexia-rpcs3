// Download a synthetic folder exactly as the Xbox network client would.
#include "uwp_game_download.h"

#include <cassert>
#include <fstream>
#include <iostream>

int main(int argc, char** argv)
{
	assert(argc == 3);
	using namespace uwp_game_download;
	std::vector<entry> items;
	progress list;
	const std::string error = browse(argv[1], list, items);
	if (!error.empty()) std::cerr << error << '\n';
	assert(error.empty() && items.size() == 1 && items[0].name == "Demo & Friends.iso");
	progress file;
	format type{};
	std::ofstream out(argv[2], std::ios::binary);
	const auto result = download(items[0].url, file, 8ull << 30, [&](const char* data, std::size_t n)
	{
		return bool(out.write(data, n));
	}, type);
	if (!result.empty()) std::cerr << result << '\n';
	assert(result.empty() && type == format::iso && file.received == file.total);
	assert(file.received == static_cast<std::uint64_t>(out.tellp()));
}
