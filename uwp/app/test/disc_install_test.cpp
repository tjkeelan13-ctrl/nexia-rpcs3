#include "uwp_disc_install.h"

#include <cassert>

int main()
{
	using namespace uwp_disc_install;
	constexpr std::string_view id = "BCUS98362";
	constexpr std::string_view content = "UP9000-BCUS98362_00-TESTPATCH0000001";
	static_assert(package_name("DATA000.PKG"));
	static_assert(package_name("Data001.pKg"));
	static_assert(!package_name("DATA001.PKG.bak"));
	static_assert(!package_name("PARAM.SFO"));
	static_assert(marker_safe(id, "01.00"));
	static_assert(!marker_safe("../bad/id", "01.00"));
	static_assert(!marker_safe(id, "../01"));
	static_assert(!marker_safe(id, ""));
	static_assert(!enough_space(1, 0));
	static_assert(!enough_space(0, 1ull << 32));
	static_assert(!enough_space(UINT64_MAX, UINT64_MAX));
	static_assert(!enough_space(100, (64ull << 20) + 99));
	static_assert(enough_space(100, (64ull << 20) + 100));

	constexpr package patch{content, "", id, "GD", "01.02", "", true, true};
	static_assert(inspect(id, patch, "") == decision::install);
	static_assert(inspect(id, patch, "1.01") == decision::install);
	static_assert(inspect(id, patch, "01.02") == decision::current);
	static_assert(inspect(id, patch, "1.12") == decision::current);
	static_assert(inspect(id, patch, "1.0X") == decision::bad_version);
	static_assert(inspect("BCUS98119", patch, "") == decision::mismatch);

	auto next = patch;
	next.target = "01.01";
	assert(inspect(id, next, "") == decision::bad_version);
	assert(inspect(id, next, "01.00") == decision::bad_version);
	assert(inspect(id, next, "01.01") == decision::install);
	assert(inspect(id, next, "01.15") == decision::current);
	next.app = "";
	assert(inspect(id, next, "01.01") == decision::bad_version);
	next = patch;
	next.destination = "BCUS98119";
	assert(inspect(id, next, "") == decision::mismatch);
	next.destination = "BCUS98362/../boot";
	assert(inspect(id, next, "") == decision::mismatch);
	next = patch;
	next.title = "BCUS98119";
	assert(inspect(id, next, "") == decision::mismatch);
	next = patch;
	next.category = "HG";
	assert(inspect(id, next, "") == decision::mismatch);
	next = patch;
	next.game_data = false;
	assert(inspect(id, next, "") == decision::mismatch);

	constexpr package data{"UP9000-BCUS98245_00-TESTEXTRA0000001", "BCUS98245DLC0", "", "", "", "", true, false};
	static_assert(inspect("BCUS98372", data, "01.33") == decision::install);
	static_assert(inspect("BCUS98119", data, "") == decision::mismatch);
	constexpr package alias_update{"UP9000-BCUS98245_00-TESTPATCH0000001", "", "BCUS98245", "GD", "01.07", "", true, true};
	static_assert(inspect("BCUS98372", alias_update, "") == decision::mismatch);
	assert(!fail(failure::full));
	assert(failure_text().find("space") != std::string_view::npos);
	assert(!fail(failure::version));
	assert(failure_text().find("version") != std::string_view::npos);
}
