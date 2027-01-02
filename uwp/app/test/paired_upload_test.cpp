#include "uwp_trace_upload.h"
#include <cassert>
#include <string>

int main()
{
	using namespace uwp_trace_upload;
	using uwp_guest_trace::csv;
	using uwp_guest_trace::csv_format;
	using uwp_guest_trace::frame;
	const std::string id(32, 'b');
	const auto version = "0.1.35.78";
	frame sample{};
	sample.at = sample.duration = 33'334;
	sample.render.draws = 600;
	sample.render.skipped_draws = 55;
	sample.render.pipeline_requests = 12;
	const auto original = csv({sample}, false);
	const auto extended = csv({sample}, false, csv_format::local);
	const auto logs = uwp_log_upload::csv(
		"\xc2\xb7! 0:01:00.000000 RSX: Add program (vp id = 4, fp id = 7)\n"
		"\xc2\xb7W 0:01:01.000000 SYS: local secret 4982751\n", false);
	const auto v1 = encode(id, "0.1.35.77", original);
	const auto v2 = encode(id, version, extended, format::trace_v2);
	const auto log = encode(id, version, logs, format::log_v1);
	format detected{};
	assert(valid(v1, &detected) && detected == format::trace_v1);
	assert(valid(v2, &detected) && detected == format::trace_v2);
	assert(valid(log, &detected) && detected == format::log_v1);
	assert(v1.starts_with("NEXIA_TRACE_V1|") && v1.ends_with(original));
	assert(v2.starts_with("NEXIA_TRACE_V2|" + id + "|") && v2.ends_with(extended));
	assert(log.starts_with("NEXIA_LOG_V1|" + id + "|"));
	assert(log.find("\n6,0,1,1,1,60000,60000,0\n") != log.npos);
	assert(log.find("secret") == log.npos && log.find("4982751") == log.npos);
	assert(encode(id, version, extended).empty());
	assert(encode(id, version, original, format::trace_v2).empty());
	assert(encode(id, version, extended, format::log_v1).empty());
	assert(encode(id, version, extended + "user@example.invalid\n", format::trace_v2).empty());
	assert(!valid("NEXIA_TRACE_V2"));
	assert(!valid("NEXIA_LOG_V1|"));
	assert(!valid(v2 + std::string(1, 0)));
	auto overflow = v2;
	overflow.replace(overflow.find("33334"), 5, "18446744073709551616");
	assert(!valid(overflow));
	const auto over_limit = csv(std::vector<frame>(max_rows + 1, sample), false, csv_format::local);
	assert(encode(id, version, over_limit, format::trace_v2).empty());
}
