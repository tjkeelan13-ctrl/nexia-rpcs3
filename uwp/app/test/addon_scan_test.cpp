#include "uwp_addon_scan.h"
#include <cassert>

int main()
{
	using namespace uwp_addon;
	constexpr std::string_view metal = "UP9000-BCUS98148_00-PLITTLEBIG000034";
	constexpr std::string_view toy = "UP9000-BCUS98245_00-LBPDLCDSTSLK0001";
	constexpr std::string_view other = "EP0001-BLES12345_01-TESTTESTTEST0001";
	static_assert(compatible("BCUS98148", metal) && compatible("BCUS98208", metal));
	static_assert(compatible("BCUS98245", toy) && compatible("BCUS98372", toy));
	static_assert(compatible("BLES12345", other));
	static_assert(!compatible("BCUS98372", metal) && !compatible("BCUS98148", toy));
	static_assert(!compatible("BCES01693", toy) && !compatible("BLES12345", toy));
	static_assert(!compatible("", "") && !compatible("BCUS98245DLC0", toy));
	static_assert(!compatible("BCUS98372", "EP9000-BCUS98245_00-LBPDLCDSTSLK0001"));
	static_assert(!compatible("BCUS98372", "UP1234-BCUS98245_00-LBPDLCDSTSLK0001"));

	std::string pkg(128, '\0');
	pkg.replace(0, 8, "\x7fPKG\x80\0\0\1", 8);
	pkg.replace(0x30, toy.size(), toy);
	std::string npd(128, '\0');
	npd.replace(0, 3, "NPD");
	npd.replace(0x10, toy.size(), toy);
	for (unsigned n = 0; n < 128; ++n)
	{
		assert(content_id(std::string_view(pkg).substr(0, n)).empty());
		assert(edat_id(std::string_view(npd).substr(0, n)).empty());
	}
	assert(content_id(pkg) == toy && content_id(pkg + "tail") == toy);
	assert(edat_id(npd) == toy && edat_id(npd + "tail") == toy);
	assert(content_id(npd).empty() && edat_id(pkg).empty());
	pkg[4] = '\0';
	assert(content_id(pkg) == toy);
	for (unsigned i = 0; i < 8; ++i)
	{
		auto broken = pkg;
		broken[i] = '\2';
		assert(content_id(broken).empty());
	}
	npd[3] = '0';
	assert(edat_id(npd).empty());
	npd[3] = '\0';
	for (unsigned i = 0; i < 48; ++i)
	{
		const char before = pkg[0x30 + i];
		pkg[0x30 + i] = npd[0x10 + i] = i < 36 ? '\0' : 'X';
		assert(content_id(pkg).empty() && edat_id(npd).empty());
		pkg[0x30 + i] = npd[0x10 + i] = before;
	}

	std::string name(toy);
	assert(license_id(name + ".rap") == toy && license_id(name + ".RaP") == toy);
	assert(license_id(name + ".rap.bak").empty() && license_id(name + ".RIF").empty());
	assert(license_id("../" + name + ".rap").empty() && license_id("D:\\" + name + ".rap").empty());
	assert(!valid_id(name + "1") && !valid_id(toy.substr(1)));
	for (unsigned i = 0; i < name.size(); ++i)
	{
		auto bad = name;
		for (char c : std::string_view{"./\\: \0\xff", 7})
		{
			bad[i] = c;
			assert(!valid_id(bad) && license_id(bad + ".rap").empty());
			assert(!compatible("BCUS98245", bad));
		}
	}
}
