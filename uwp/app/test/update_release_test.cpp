#include "uwp_update.h"
#include "uwp_update_release.h"

#include <cassert>

int main()
{
	using namespace uwp_update;
	for (const auto* bad : {"", "v1.2.3.4", "1", "1.2.3", "1.02.3.4", "1.2.3.", "1..2.3", ".1.2.3", "1.2.3.-4", "1.2.3.4.5", "65536.0.0.0", "1.2.3.4/else"})
		assert(!feed::parse_version(bad));
	assert(feed::parse_version("65535.0.0.0"));
	assert(feed::parse_version("1.4.0.0") > feed::parse_version("0.1.35.99"));
	assert(feed::parse_version("1.4.0.1") > feed::parse_version("1.4.0.0"));
	assert(feed::parse_version("0.1.35.100") > feed::parse_version("0.1.35.99"));

	const std::string release = R"({"body":"\"tag_name\":\"v9.9.9.9\" \u003c", "assets":[{"name":"Microsoft.UI.Xaml.2.8.appx","size":3000,"state":"uploaded"},
		{"author":{"tag_name":"v9.9.9.9","draft":false,"flag":[null,3.4e-2,{}]},"size":222,"state":"uploaded","name":"NexiaRPCS3-Xbox-Beta.appx"}],
		"prerelease":true,"tag_name":"v0.1.35.78","draft":false})";
	const auto modified = [&](std::string_view a, std::string_view b)
	{
		auto r = release;
		r.replace(r.find(a), a.size(), b);
		return r;
	};
	const auto check = [](std::string json) { return feed::reader(json).newest(); };
	const auto pub = "[" + release + "]";
	assert(check(pub) == "0.1.35.78");
	assert(check("[ " + modified("35.78", "35.100") + ", " + release + "]") == "0.1.35.100");
	assert(check("[" + modified("35.78", "35.99") + "," + modified("35.78", "35.100") + "]") == "0.1.35.100");
	for (const auto& bad : {modified("35.78", "35.79/abc"), modified("35.78", "35.99999"),
		modified("222", "0"), modified("NexiaRPCS3", "WrongApp"), modified("222,\"state\":\"uploaded", "222,\"state\":\"open"),
		modified("\"draft\":false}", "\"draft\":true}"), modified("v0.1.35.78", "v0.1.35.79-beta")})
		assert(check("[" + bad + "]").empty());
	assert(check(pub + ",[]").empty());
	for (std::size_t i = 0; i < pub.size(); ++i) assert(check(pub.substr(0, i)).empty());
	assert(check("[{\"x\":" + std::string(64, '[') + std::string(64, ']') + "}," + release + "]").empty());
	const report update{status::outdated, "0.1.35.79"};
	assert(update.release_page() == "https://github.com/tjkeelan13-ctrl/nexia-rpcs3/releases/tag/v0.1.35.79");
	assert(update.needs_attention() && update.badge().find("0.1.35.79") != std::string::npos);
	for (const auto state : {status::checking, status::limited, status::unavailable, status::ahead, status::current})
	{
		const report r{state, {}};
		assert(r.release_page() == "https://github.com/tjkeelan13-ctrl/nexia-rpcs3/releases");
		assert(r.needs_attention() == (state == status::limited || state == status::unavailable));
		assert(!r.badge().empty());
	}
}
