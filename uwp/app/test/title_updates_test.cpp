#include "uwp_title_updates.h"

#include <cassert>

int main()
{
	using namespace uwp_title_updates;
	const std::string id = "BCUS98245";
	assert(manifest_url(id) == "https://a0.ww.np.dl.playstation.net/tpl/np/BCUS98245/BCUS98245-ver.xml");
	for (const auto* invalid : {"", "bcus98245", "BCUS9824X", "BLE/00000", "../secret", "ABCD000000"})
		assert(manifest_url(invalid).empty());
	assert(version_number("1.09") == 109 && version_number("01.10") == 110);
	for (const auto* invalid : {"", "1", "1.1", "1.001", "100.00", "01.1x", "1..0", " 1.00", "00.00"})
		assert(!version_number(invalid));

	const std::string begin = R"(<titlepatch status="alive" titleid="BCUS98245"><tag name="BCUS98245_T0">)";
	const std::string end = "</tag></titlepatch>";
	const std::string base = "http://b0.ww.np.dl.playstation.net/tppkg/np/BCUS98245/BCUS98245_T0/0123456789abcdef/";
	const std::string hash = "8bfe511bc3d05b15474b2f0860e39e41ebd946cf";
	auto node = [&](const std::string& ver, std::string n)
	{
		return "<package version=\"" + ver + "\" size=\"256\" sha1sum=\"" + hash + "\" url=\"" + base + n +
			".pkg\"><paramsfo><TITLE>Example &amp; test</TITLE></paramsfo></package>";
	};
	const auto one = node("01.01", "P1");
	const auto two = node("01.02", "P2");
	const auto ten = node("01.10", "P10");
	const auto xml = begin + one + ten + two + end;
	auto r = parse(xml, id, "01.01");
	assert(r.error.empty() && r.packages.size() == 2 && r.latest == "01.10");
	assert(r.packages[0].version == "01.02" && r.packages[1].version == "01.10");
	assert(r.packages[0].url == base + "P2.pkg" && r.packages[0].size == 256 && r.packages[0].title_id == id);
	assert(parse(xml, id, "1.10").packages.empty() && parse(xml, id, "02.01").packages.empty());
	assert(parse("", id, "01.00").error.empty() && parse(begin + end, id, "01.00").latest.empty());
	assert(!parse(xml, id, "").error.empty() && !parse(xml, "BCES00850", "01.00").error.empty());
	auto reject = [&](const std::string& data)
	{
		const auto broken = parse(data, id, "01.00");
		assert(!broken.error.empty() && broken.packages.empty() && broken.latest.empty());
	};
	reject("<html>Service unavailable</html>");
	reject(std::string(manifest_limit + 1, ' '));
	reject(xml + xml);
	reject("<!DOCTYPE titlepatch>" + xml);
	reject(begin + one);
	reject(begin + one + std::string(1, '\0') + end);
	reject(begin + one + one + end);
	reject(begin + one + "</tag><tag>" + two + end);
	reject(begin + one + node("AB.CD", "bad") + end);
	reject(begin + one + "<package/>" + end);
	reject(begin + std::string(one).insert(8, " version=\"01.02\"") + end);
	for (const std::string bad_size : {"0", "-1", "192.5", "191", "68719476737", "18446744073709551616"})
		reject(begin + std::string(one).replace(one.find("256"), 3, bad_size) + end);
	reject(begin + std::string(one).replace(one.find(hash), hash.size(), "unknown") + end);
	auto p = r.packages[0];
	for (const auto& url : {base + "../x.pkg", base + "a%2fb.pkg", base + "x?y.pkg", base + "x#y.pkg",
		base + "file.zip", base + "/p.pkg", base + "a\\b.pkg", std::string(base).replace(7, 2, "b0@evil") + "x.pkg",
		std::string(base).replace(7, 2, "b0.evil") + "x.pkg", std::string(base).replace(base.find(id), 9, "BCES00850") + "x.pkg",
		std::string("http://192.168.0.1/game.pkg")})
	{
		p.url = url;
		assert(!valid_package(p));
	}
	p.url = "https" + base.substr(4) + "test.pkg";
	assert(valid_package(p));

	// SHA-1 of a synthetic 224-byte body, followed by 20 digest bytes and
	// 12 zeroes. Exercise every possible two-chunk boundary and single bytes.
	const std::array<unsigned char, 20> digest{{0x8b, 0xfe, 0x51, 0x1b, 0xc3, 0xd0, 0x5b, 0x15, 0x47, 0x4b,
		0x2f, 0x08, 0x60, 0xe3, 0x9e, 0x41, 0xeb, 0xd9, 0x46, 0xcf}};
	std::string bytes(256, '\0');
	std::memcpy(bytes.data(), "\x7fPKG\x80\0\0\1", 8);
	bytes[30] = 1;
	std::memcpy(bytes.data() + 224, digest.data(), digest.size());
	std::string hashed;
	auto hash_bytes = [&](const unsigned char* data, std::size_t count) { hashed.append(reinterpret_cast<const char*>(data), count); };
	for (std::size_t i = 0; i <= bytes.size(); ++i)
	{
		hashed.clear();
		package_stream stream(p.size);
		assert(stream.append(bytes.data(), i, hash_bytes));
		assert(stream.append(bytes.data() + i, bytes.size() - i, hash_bytes));
		assert(hashed == bytes.substr(0, 224) && stream.verified(p, digest));
		assert(!stream.append(bytes.data(), 1, hash_bytes));
	}
	package_stream split(p.size);
	for (std::size_t i = 0; i < bytes.size(); ++i)
	{
		assert(!split.verified(p, digest));
		assert(split.append(&bytes[i], 1, hash_bytes));
	}
	assert(split.verified(p, digest));
	auto wrong = digest;
	++wrong[2];
	assert(!split.verified(p, wrong));
	p.sha1[3] = '1';
	assert(!split.verified(p, digest));
	p.sha1 = hash;
	for (auto index : {0, 4, 7, 30, 224, 255})
	{
		auto bad = bytes;
		bad[index] ^= 1;
		package_stream stream(p.size);
		assert(stream.append(bad.data(), bad.size(), hash_bytes));
		assert(!stream.verified(p, digest));
	}
}
