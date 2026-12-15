#pragma once

#include "uwp_guest_trace.h"
#include "uwp_log_upload.h"
#include <charconv>
#include <string_view>

namespace uwp_trace_upload
{
	inline constexpr std::size_t max_bytes = 8 * 1024 * 1024;
	inline constexpr std::size_t max_rows = uwp_guest_trace::recorder::capacity;
	enum class format { trace_v1, trace_v2, log_v1 };
	inline constexpr std::size_t columns = 30 + uwp_guest_trace::stages * 4;
	static_assert(columns == 82 && uwp_log_upload::columns == 8);

	inline constexpr std::string_view probe(format kind)
	{
		switch (kind)
		{
		case format::trace_v1: return "NEXIA_TRACE_V1";
		case format::trace_v2: return "NEXIA_TRACE_V2";
		case format::log_v1: return "NEXIA_LOG_V1";
		}
		return {};
	}

	inline bool valid_id(std::string_view id)
	{
		return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == id.npos;
	}
	inline bool valid_version(std::string_view v)
	{
		for (unsigned i = 0; i < 4; ++i)
		{
			const auto end = v.find('.');
			if ((i == 3) != (end == v.npos)) return false;
			const auto part = v.substr(0, end);
			unsigned n{};
			if (part.empty() || part.size() > 5 || part.find_first_not_of("0123456789") != part.npos)
				return false;
			const auto r = std::from_chars(part.data(), part.data() + part.size(), n);
			if (r.ec != std::errc{} || r.ptr != part.data() + part.size() || n > 65535)
				return false;
			if (i != 3) v.remove_prefix(end + 1);
		}
		return true;
	}
	// Only the emulator's fixed numeric columns are accepted. A locally
	// edited file, raw log, path, credential or arbitrary CSV cannot enter
	// the paired upload channel.
	inline bool valid(std::string_view body, format* detected = nullptr)
	{
		if (body.size() > max_bytes) return false;
		const auto magic = body.substr(0, body.find('|'));
		format kind;
		if (magic == probe(format::trace_v1)) kind = format::trace_v1;
		else if (magic == probe(format::trace_v2)) kind = format::trace_v2;
		else if (magic == probe(format::log_v1)) kind = format::log_v1;
		else return false;
		if (magic.size() == body.size()) return false;
		body.remove_prefix(magic.size() + 1);
		const auto delimiter = body.find('|');
		if (delimiter == body.npos || !valid_id(body.substr(0, delimiter))) return false;
		body.remove_prefix(delimiter + 1);
		const auto newline = body.find('\n');
		if (newline == body.npos || !valid_version(body.substr(0, newline))) return false;
		body.remove_prefix(newline + 1);
		static const auto original = uwp_guest_trace::csv({}, false);
		static const auto extended = uwp_guest_trace::csv({}, false, uwp_guest_trace::csv_format::local);
		const std::string_view header = kind == format::log_v1 ? uwp_log_upload::header :
			std::string_view{kind == format::trace_v2 ? extended : original};
		const auto width = kind == format::log_v1 ? uwp_log_upload::columns : columns + (kind == format::trace_v2 ? 13 : 0);
		if (!body.starts_with(header)) return false;
		body.remove_prefix(header.size());
		std::size_t rows = 0;
		while (!body.empty())
		{
			if (++rows > max_rows) return false;
			const auto end = body.find('\n');
			if (end == body.npos) return false;
			auto line = body.substr(0, end);
			body.remove_prefix(end + 1);
			for (std::size_t col = 0; col < width; ++col)
			{
				const auto sep = line.find(',');
				if ((col + 1 == width) != (sep == line.npos)) return false;
				const auto field = line.substr(0, sep);
				if (field.empty() || field.size() > 20 || field.find_first_not_of("0123456789") != field.npos)
					return false;
				std::uint64_t n{};
				const auto r = std::from_chars(field.data(), field.data() + field.size(), n);
				if (r.ec != std::errc{} || r.ptr != field.data() + field.size()) return false;
				if (col + 1 != width) line.remove_prefix(sep + 1);
			}
		}
		if (!rows) return false;
		if (detected) *detected = kind;
		return true;
	}
	inline std::string encode(std::string_view id, std::string_view version, std::string_view csv, format kind = format::trace_v1)
	{
		if (!valid_id(id) || !valid_version(version) || csv.size() > max_bytes - 128) return {};
		std::string out(probe(kind));
		out.reserve(out.size() + id.size() + version.size() + csv.size() + 3);
		out += '|';
		out += id;
		out += '|';
		out += version;
		out += '\n';
		out += csv;
		return valid(out) ? out : std::string{};
	}
}
