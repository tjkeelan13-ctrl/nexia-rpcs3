#include "uwp_search.h"
#include <cassert>

int main()
{
	uwp_search::query q;
	assert(q.matches({}));
	assert(q.set("  lbp2 USB "));
	assert(q.matches({"LittleBigPlanet™ 2", "USB D:"}));
	assert(!q.matches({"LittleBigPlanet™ 2", "Xbox local"}));
	assert(!q.matches({"LittleBigPlanet", "USB D:"}));
	assert(q.set("BCUS-98372"));
	assert(!q.set("BCUS-98372"));
	assert(q.matches({"LittleBigPlanet 2", "bcus98372"}));
	assert(q.set("little BIG planet"));
	assert(q.matches({"LittleBigPlanet™3"}));
	assert(q.set("  .PKG   kit"));
	assert(q.matches({"Monster Kit.PKG"}));
	assert(q.set("日本"));
	assert(q.matches({"日本語"}));
	assert(!q.matches({"US"}));
	assert(q.set("abcde"));
	assert(!q.matches({"ab", "cde"}));
	assert(q.set({}));
	assert(q.matches({"All items"}));
}
