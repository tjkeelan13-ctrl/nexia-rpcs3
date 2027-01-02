#include "uwp_addon_catalog.h"
#include "uwp_addon_sources.h"
#include <cassert>
#include <set>

int main()
{
	using namespace uwp_addon;

	static_assert(std::size(sources) == 397 && std::size(catalog) == std::size(sources));
	std::set<std::string_view> ids, filenames, hashes;
	std::string_view previous;
	unsigned first = 0, second = 0, listed = 0;
	for (const auto& item : sources)
	{
		assert(valid_id(item.id) && previous < item.id);
		previous = item.id;
		assert(find_source(item.id) == &item);
		assert(ids.emplace(item.id).second);
		assert(filenames.emplace(item.filename).second);
		assert(hashes.emplace(item.sha1).second);
		assert(item.sha1.size() == 40 && item.sha1.find_first_not_of("0123456789abcdef") == item.sha1.npos);
		assert(item.size >= 192 && item.size <= (2u << 20) && item.size % 16 == 0);
		const bool lbp1 = compatible("BCUS98148", item.id);
		const bool lbp2 = compatible("BCUS98372", item.id);
		assert(lbp1 != lbp2);
		assert(compatible("BCUS98208", item.id) == lbp1);
		assert(compatible("BCUS98245", item.id) == lbp2);
		first += lbp1;
		second += lbp2;
		listed += item.separate_license_listed;
		const auto prefix = lbp1 ? "http://zeus.dl.playstation.net/cdn/UP9000/BCUS98148_00/" :
			"http://zeus.dl.playstation.net/cdn/UP9000/BCUS98245_00/";
		assert(official_url(item) == prefix + std::string(item.filename));
	}
	assert(first == 145 && second == 252 && listed == 349);
	for (const auto& row : catalog)
		assert(ids.erase(row.id) == 1);
	assert(ids.empty());

	const auto* creator = find_source("UP9000-BCUS98148_00-LBPDLCORIGCP0001");
	assert(creator && creator->size == 1091552 && creator->sha1 == "64705fe9722fbeac43d4c911cc8c6f926568dec9");
	assert(creator->separate_license_listed);
	const auto* cat = find_source("UP9000-BCUS98245_00-LBPDLCORIGCO0090");
	assert(cat && official_url(*cat) ==
		"http://zeus.dl.playstation.net/cdn/UP9000/BCUS98245_00/"
		"UP9000-BCUS98245_00-LBPDLCORIGCO0090_bg_1_d895c711b6a36d231f867d2d06d4adb26c0f656e.pkg");

	assert(!find_source("") && !find_source("UP9000-BCUS98372_00-LBPDLCORIGCO0090"));
	for (const auto id : {"UP9000-BCUS98148_00-AAAAAAAAAAAAAAAA", "UP9000-BCUS98245_00-LBPDLCORIGCO0090", "../"})
	{
		auto forged = *creator;
		forged.id = id;
		assert(official_url(forged).empty());
	}
	for (const auto name : {"../P.pkg", "X.PKG", "A.pkg?x", "%2e%2e.pkg", "https://example.org/game.pkg", "X\\Y.pkg"})
	{
		auto forged = *creator;
		forged.filename = name;
		assert(official_url(forged).empty());
	}
	auto forged = *creator;
	forged.filename = cat->filename;
	assert(official_url(forged).empty());
	forged = *creator;
	++forged.size;
	assert(official_url(forged).empty());
	forged = *creator;
	forged.sha1 = cat->sha1;
	assert(official_url(forged).empty());
	forged = *creator;
	forged.separate_license_listed = false;
	assert(official_url(forged).empty());
}
