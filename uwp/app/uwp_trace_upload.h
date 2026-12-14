#pragma once

#include "uwp_guest_trace.h"
#include <charconv>
#include <string_view>

namespace uwp_trace_upload
{
	inline constexpr std::size_t max_bytes = 8 * 1024 * 1024;
	inline constexpr std::size_t max_rows = uwp_guest_trace::recorder::capacity;
	inline constexpr std::string_view prefix = "NEXIA_TRACE_V1|";
	inline constexpr std::string_view probe = "NEXIA_TRACE_V1";
	inline constexpr std::size_t columns = 30 + uwp_guest_trace::stages * 4;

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
	inline bool valid(std::string_view body)
	{
		if (body.size() > max_bytes || !body.starts_with(prefix)) return false;
		body.remove_prefix(prefix.size());
		const auto delimiter = body.find('|');
		if (delimiter == body.npos || !valid_id(body.substr(0, delimiter))) return false;
		body.remove_prefix(delimiter + 1);
		const auto newline = body.find('\n');
		if (newline == body.npos || !valid_version(body.substr(0, newline))) return false;
		body.remove_prefix(newline + 1);
		const auto header = uwp_guest_trace::csv({}, false);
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
			for (std::size_t col = 0; col < columns; ++col)
			{
				const auto sep = line.find(',');
				if ((col + 1 == columns) != (sep == line.npos)) return false;
				const auto field = line.substr(0, sep);
				if (field.empty() || field.size() > 20 || field.find_first_not_of("0123456789") != field.npos)
					return false;
				std::uint64_t n{};
				const auto r = std::from_chars(field.data(), field.data() + field.size(), n);
				if (r.ec != std::errc{} || r.ptr != field.data() + field.size()) return false;
				if (col + 1 != columns) line.remove_prefix(sep + 1);
			}
		}
		return rows != 0;
	}
	inline std::string encode(std::string_view id, std::string_view version, std::string_view csv)
	{
		if (!valid_id(id) || !valid_version(version) || csv.size() > max_bytes - 128) return {};
		std::string out(prefix);
		out += id;
		out += '|';
		out += version;
		out += '\n';
		out += csv;
		return valid(out) ? out : std::string{};
	}
}
