#include "uwp_link_inbox.h"

#include <cassert>
#include <fstream>
#include <iostream>
#include <thread>

int main(int argc, char** argv)
{
	using namespace uwp_link_inbox;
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
