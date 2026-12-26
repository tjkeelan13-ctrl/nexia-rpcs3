// c++ -std=c++20 -Iuwp/app uwp/app/test/refresher_download_test.cpp && ./a.out
#include "uwp_refresher_download.h"

#include <cassert>
#include <limits>

using namespace uwp_lbp::refresher;

namespace
{
	const std::string home = "E:/RPCS3/dev_hdd0/";
	const std::string target = "E:/RPCS3/Refresher-2.3.4-Windows.zip";
	const std::string asset = "https://release-assets.githubusercontent.com/github-production-release-asset/581280236/0123-abcd-22?sig=abc%2Fz&token=x";
	const std::string fixture(archive_size, 'q');

	struct storage
	{
		existing state = existing::absent;
		std::string contents;
		bool room = true, swap = false, collision = false, faulty = false;
		int checks = 0, writes = 0;

		bool ready(const std::string& path)
		{
			assert(path == target);
			++checks;
			return !swap || checks == 1;
		}

		bool space(const std::string& path) const
		{
			assert(path == target);
			return room;
		}

		existing read(const std::string& path, std::string& bytes) const
		{
			assert(path == target);
			if (state == existing::present) bytes = contents;
			return state;
		}

		bool create(const std::string& path, const std::string& bytes)
		{
			assert(path == target && state == existing::absent && bytes == fixture);
			++writes;
			state = existing::present;
			contents = collision ? "existing file" : bytes;
			if (faulty) contents.back() ^= 1;
			return !collision;
		}
	};

	struct transport
	{
		long first = 302, second = 200;
		std::string location = asset;
		bool online = true, damaged = false, short_body = false;
		int calls = 0;

		bool get(const std::string& url, response& reply)
		{
			assert(++calls <= 2);
			assert(reply.bytes.empty() && reply.redirect.empty());
			assert(url == (calls == 1 ? release_url : asset));
			if (!online) return false;
			reply.status = calls == 1 ? first : second;
			if (reply.status == 200)
			{
				reply.bytes = fixture;
				if (damaged) reply.bytes.back() ^= 1;
				if (short_body) reply.bytes.pop_back();
			}
			else
			{
				reply.bytes = "ignored redirect body";
				reply.redirect = location;
			}
			return true;
		}
	};

	bool run(storage& disk, transport& net, const std::string& hdd = home)
	{
		return save(hdd, disk, [&](const auto& url, auto& reply) { return net.get(url, reply); },
			[](const std::string& bytes) { return bytes == fixture ? archive_hash : std::string_view{}; }).empty();
	}
}

int main()
{
	assert(destination(home) == target);
	assert(destination("E:\\RPCS3\\dev_hdd0\\") == target);
	assert(destination("F:/RPCS3/dev_hdd0/") == "F:/RPCS3/Refresher-2.3.4-Windows.zip");
	assert(archive_size == 5104781 && archive_hash == "b13b4fd8357de5cdd0194a5da3fc68e33de98bcdd12095d5cfd1ac66fcc676c5");
	for (const char* hdd : {"", "C:/RPCS3/dev_hdd0/", "D:/RPCS3/dev_hdd0/", "D:\\RPCS3\\dev_hdd0\\",
		"d:/RPCS3/dev_hdd0/", "D:/LocalState/rpcs3/dev_hdd0/", "E:/other/dev_hdd0/",
		"E:/RPCS3/../dev_hdd0/", "E:/RPCS3/dev_hdd0/sub/", "//host/RPCS3/dev_hdd0/"})
	{
		storage disk;
		transport net;
		assert(!run(disk, net, hdd) && !net.calls && !disk.checks && !disk.writes);
	}
	for (long first : {200, 301, 302, 303, 307, 308})
	{
		storage disk;
		transport net;
		net.first = first;
		assert(run(disk, net) && disk.contents == fixture && disk.writes == 1);
		assert(net.calls == (first == 200 ? 1 : 2));
		net.online = false;
		net.calls = 0;
		disk.room = false;
		assert(run(disk, net) && !net.calls && disk.writes == 1);
		disk.contents[0] ^= 1;
		assert(!run(disk, net) && !net.calls && disk.writes == 1);
		disk.contents.clear();
		assert(!run(disk, net) && !net.calls && disk.writes == 1);
	}
	for (const std::string& bad : {std::string{}, std::string(release_url), "http" + asset.substr(5),
		"https://evil.example/" + asset, "https://release-assets.githubusercontent.com@evil.example/" + asset,
		"https://release-assets.githubusercontent.com.evil.example/" + asset, asset + "#extra", asset + "\r\n",
		asset + "\\", asset + std::string(8192, 'x'), asset.substr(0, asset.find('?')),
		asset.substr(0, asset.find("581280236")) + "42/a?sig=x", asset.substr(0, asset.find("0123")) + "../a?sig=x"})
	{
		storage disk;
		transport net;
		net.location = bad;
		assert(!run(disk, net) && net.calls == 1 && !disk.writes);
	}
	for (int i = 0; i < 11; ++i)
	{
		storage disk;
		transport net;
		switch (i)
		{
		case 0: disk.state = existing::unavailable; break;
		case 1: disk.room = false; break;
		case 2: disk.swap = true; break;
		case 3: net.online = false; break;
		case 4: net.damaged = true; break;
		case 5: net.short_body = true; break;
		case 6: net.first = 404; break;
		case 7: net.second = 302; break;
		case 8: net.second = 206; break;
		case 9: disk.collision = true; break;
		case 10: disk.faulty = true; break;
		}
		assert(!run(disk, net));
		if (i < 2) assert(!net.calls);
		if (i < 9) assert(!disk.writes);
		if (disk.collision) assert(disk.contents == "existing file");
	}

	response reply;
	char buf[] = "ab";
	assert(response::append(buf, 0, 1, &reply) == 0);
	assert(response::append(buf, 2, (std::numeric_limits<std::size_t>::max)(), &reply) == 0);
	reply.bytes.resize(archive_size - 2);
	assert(response::append(buf, 1, 2, &reply) == 2);
	assert(response::append(buf, 1, 1, &reply) == 0 && reply.bytes.size() == archive_size);
}
