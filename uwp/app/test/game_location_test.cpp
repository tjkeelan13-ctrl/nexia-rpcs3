#include "uwp_game_location.h"
#include <cassert>
#include <limits>
int main()
{
	using namespace uwp_game_location;
	const std::string local = "T:/LocalState/";
	const std::string hdd = "E:/RPCS3/dev_hdd0/";
	const auto usb = resolve(target::usb, local, hdd, true);
	assert(usb.root == "E:/" && usb.folder == "E:/PS3ISO/");
	assert(resolve(target::usb, local, internal_hdd, true) == usb);
	assert(resolve(target::usb, local, "d:/RPCS3/dev_hdd0/", true) == usb);
	assert(resolve(target::usb, local, internal_hdd, false).folder.empty());
	assert(resolve(target::usb, "E:/LocalState/", internal_hdd, true).folder.empty());
	assert(select_home(internal_hdd, true, false) == hdd);
	assert(select_home(internal_hdd, false, false) == internal_hdd);
	assert(select_home("", true, false) == hdd);
	assert(select_home(internal_hdd, true, true) == internal_hdd);
	assert(select_home("", false, true) == internal_hdd);
	assert(select_home("", true, true) == usb_hdd);
	assert(select_home("", false, false).empty());
	assert(select_home(hdd, false, false) == hdd);
	assert(select_home("F:/RPCS3/dev_hdd0/", true, false) == "F:/RPCS3/dev_hdd0/");
	assert(select_home("D:/custom/", true, false) == "D:/custom/");
	assert(missing_home(hdd, false, false));
	assert(missing_home(hdd, true, false));
	assert(missing_home(internal_hdd, true, false));
	assert(!missing_home(hdd, true, true));
	assert(drive_label('D') == "Xbox internal D:");
	assert(drive_label('E') == "USB E:");
	assert(drive_label('F') == "Drive F:");
	assert(resolve(target::local, local, hdd, false).folder == "T:/LocalState/games/");
	assert(resolve(target::usb, local, hdd, false).folder.empty());
	assert(resolve(target::usb, local, "t:/LocalState/dev_hdd0/", true).folder.empty());
	assert(resolve(target::usb, local, "e:/RPCS3/dev_hdd0/", true) == usb);
	assert(resolve(target::usb, local, "E:folder", true).folder.empty());
	assert(resolve(target::usb, local, "F:/RPCS3/dev_hdd0/", true) != usb);
	assert(resolve(target::choose, local, hdd, true).folder.empty());
	assert(resolve(target::local, "", hdd, true).folder.empty());
	assert(usable(0) == 0 && usable(reserve) == 0 && usable(reserve + 42) == 42);
	assert(!fits_package(100, reserve + 199, {}));
	assert(fits_package(100, reserve + 200, {}));
	assert(fits_package(100, reserve + 100, reserve + 100));
	assert(!fits_package(100, reserve + 100, reserve + 99));
	assert(!fits_package(100, reserve + 99, reserve + 1024));
	assert(!fits_package(100, reserve + 200, 0));
	constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
	assert(!fits_package(maximum, maximum, maximum));
}
