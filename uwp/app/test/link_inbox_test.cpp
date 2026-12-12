#include "uwp_link_inbox.h"
#include "uwp_lbp_online.h"

#include <cassert>
#include <fstream>
#include <iostream>
#include <thread>

int main(int argc, char** argv)
{
	using namespace uwp_link_inbox;
	if (argc == 3 && std::string_view(argv[1]) == "--guides")
	{
		assert(uwp_lbp::supported("BCUS98148", "LittleBigPlanet™"));
		assert(uwp_lbp::supported("BCES12345", "LittleBigPlanet™ 2 Special Edition"));
		assert(uwp_lbp::supported("NPUB12345", "LittleBigPlanet™3"));
		assert(!uwp_lbp::supported("../bad-id", "LittleBigPlanet"));
		assert(!uwp_lbp::supported("BCUS98148", "LittleBigPlanet Karting"));
		assert(!uwp_lbp::supported("BCUS98148", "LittleBigPlanet 4"));
		assert(!uwp_lbp::supported("BCUS98148", "Other title"));
		unsigned index = 0;
		for (const auto& guide : uwp_lbp::guides)
		{
			const auto image = guide_code(guide.address);
			assert(image.side && image.pixels.size() == image.side * image.side);
			std::ofstream out(std::string(argv[2]) + std::to_string(index++), std::ios::binary);
			for (const auto p : image.pixels) out.put(static_cast<char>(p & 255));
			assert(out.good());
			std::cout << image.side << std::endl;
		}
		return 0;
	}
	assert(argc == 2);
	std::atomic<bool> cancel{};
	const auto answer = receive(cancel, [&](std::string addr, qr_image image)
	{
		assert(image.side && image.pixels.size() == image.side * image.side);
		std::ofstream out(argv[1], std::ios::binary);
		for (const auto p : image.pixels) out.put(static_cast<char>(p & 255));
		out.close();
		std::cout << addr << " " << image.side << std::endl;
	});
	assert(answer.error.empty() && !answer.url.empty());
	assert(answer.url == "https://example.org/disc%20one.zip?part=1&abc=AZ%2b+6" && answer.host == "example.org" && !answer.folder);
	const auto folder = receive(cancel, [](std::string addr, qr_image)
	{
		std::cout << addr << std::endl;
	});
	assert(folder.folder && folder.url == "http://192.168.1.5:8123/1234/");
	const auto stopped = receive(cancel, [&](std::string, qr_image) { cancel = true; });
	assert(stopped.url.empty() && stopped.error.empty());
}
