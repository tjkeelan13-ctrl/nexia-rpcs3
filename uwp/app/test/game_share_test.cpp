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
	if (std::string(argv[2]) == "--licenses")
	{
		assert(error.empty() && items.size() == 2);
		for (const auto& item : items)
		{
			assert(item.url.empty() && item.key_url.empty() && item.name == item.content_id);
			assert(item.license_url.starts_with(std::string("http://") + argv[1] + "/" + item.content_id + "."));
		}
		assert(items[0].name == "UP9000-BCUS12345_00-TESTCONTENT00001");
		assert(items[1].name == "UP9000-BCUS12345_00-TESTCONTENT00002");
		// The first item simulates an explicitly confirmed install and
		// retry. The second is already present locally and never fetched.
		const auto bytes = read_sidecar(items[0].license_url, true);
		assert(bytes.size() == 16 && bytes.front() == 0 && bytes.back() == 15);
		assert(read_sidecar(items[0].license_url, true) == bytes);
		return 0;
	}
	assert(error.empty() && items.size() == 2 && items[0].name == "Demo & Friends.iso");
	assert(items[0].content_id.empty() && items[0].license_url.empty());
	assert(items[1].name == "Extra Costume.pkg" && items[1].key_url.empty());
	assert(items[1].content_id == "UP9000-BCUS12345_00-TESTCONTENT00001");
	assert(items[1].license_url == std::string("http://") + argv[1] + "/" + items[1].content_id + ".rap");
	const auto license = read_sidecar(items[1].license_url, true);
	assert(license.size() == 16 && license.front() == 0 && license.back() == 15);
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
