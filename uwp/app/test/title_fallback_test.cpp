#include "uwp_title_fallback.h"

#include <cassert>

int main()
{
	using namespace uwp_title_updates;
	std::string_view previous;
	unsigned packaged = 0, games = 0;
	for (const auto& r : records)
	{
		assert(valid_id(r.serial) && previous < r.serial && r.git_sha.size() == 40 && archived(r.serial) == &r);
		previous = r.serial;
		if (snapshot_xml(r.serial).empty()) continue;
		const auto versions = bundled(r.serial, "01.00");
		assert(versions.error.empty() && versions.origin == source::bundled && !versions.packages.empty());
		for (const auto& p : versions.packages) assert(valid_package(p) && p.title_id == r.serial);
		packaged += static_cast<unsigned>(versions.packages.size());
		++games;
	}
	assert(games == 31 && packaged == 487);
	unsigned requests = 0;
	const auto offline = [&](const std::string&, std::string&) -> std::string { ++requests; return "TLS"; };
	const auto r = lookup("BCUS98372", "01.06", offline);
	assert(requests == 1 && r.packages.size() == 26 && r.origin == source::bundled);
	assert(r.packages.front().version == "01.07" && r.latest == "01.33");
	std::uint64_t bytes = 0;
	for (const auto& p : r.packages) bytes += p.size;
	assert(bytes == 3309825424ull);
	assert(lookup("BCUS98372", "01.33", offline).packages.empty());
	assert(lookup("BCUS98372", "01.32", offline).packages.size() == 1);
	assert(!lookup("bad", "01.06", offline).error.empty() && requests == 3);
	const auto live = lookup("BCUS98372", "01.06", [](const std::string& url, std::string& xml)
	{
		assert(url == manifest_url("BCUS98372"));
		xml = snapshot_xml("BCUS98372");
		return std::string{};
	});
	assert(live.origin == source::live && live.packages.size() == 26);
	const auto forged = lookup("BCAS20001", "01.00", [](const std::string&, std::string& xml)
	{
		xml = snapshot_xml("BCUS98372");
		return std::string{};
	});
	assert(!forged.error.empty() && forged.packages.empty());
	const archive_record sample{"TEST00000", "ce013625030ba8dba906f756967f9e9ca394464a"};
	assert(matches_blob("hello\n", sample) && !matches_blob("hello!", sample));
}
