#pragma once

#include "uwp_guest_trace.h"
#include "uwp_log_upload.h"
#include <array>
#include <algorithm>
#include <charconv>
#include <string_view>

namespace uwp_trace_upload
{
	inline constexpr std::size_t max_bytes = 8 * 1024 * 1024;
	inline constexpr std::size_t max_rows = uwp_guest_trace::recorder::capacity;
	enum class format { trace_v1, trace_v2, log_v1, boot_v1, gap_v1 };
	inline constexpr std::string_view boot_fields = "session,mode,elapsed_ms,saved,built,peak,hits,misses,added,skipped,invalid,read_ms,order_ms,interpreter_ms,pack_ms,compile_ms,dispatch_ms,save_ms,workers,written,pack_wait_ms\n";
	inline constexpr std::string_view gap_fields = "session,kind,gap_ms,episode,elapsed_ms,frames,flags,main_ms,overlay_ms,present_ms,shell,shell_ms,used_mib,limit_mib,waits,fence,flush,saver,ppu_built,ppu_loaded,gated,busy,packets,decoded,output,errors,spu_built,spu_queued,spu_done,spu_pending,spu_active,deferred,stall_deferred,gfx_active,gfx_peak,gfx_age_ms,gfx_max_ms,gfx_done,gfx_defer,gfx_queue,gfx_peak_queue,ev_active,retries,sent,ev_age_ms,ev_kinds,ev_stages,samples,ppu_ready,ppu_wait,sync,event,net,timer,file,media,gpu,other,spu_ready,spu_wait,rsx,motion,window_ms,new_gfx,new_spu,new_retries,new_sent,new_video,wait_seen,peak_gfx,peak_spu,peak_ev,ppu_progress,ppu_total,file_progress,file_total\n";
	inline constexpr bool automatic(format kind)
	{
		return kind == format::boot_v1 || kind == format::gap_v1;
	}

	template <format Kind, std::size_t N>
	std::string numeric_csv(const std::array<std::uint32_t, N>& data)
	{
		static_assert(automatic(Kind));
		constexpr auto names = Kind == format::boot_v1 ? boot_fields : gap_fields;
		static_assert(N == 1 + static_cast<std::size_t>(std::count(names.begin(), names.end(), ',')));
		std::string row(names);
		row.reserve(names.size() + 11 * N);
		for (const auto v : data)
		{
			row += std::to_string(v);
			row += ',';
		}
		row.back() = '\n';
		return row;
	}

	inline bool numeric_valid(std::string_view body, format kind)
	{
		const bool boot = kind == format::boot_v1;
		const auto header = boot ? boot_fields : gap_fields;
		if (!body.starts_with(header)) return false;
		body.remove_prefix(header.size());
		const auto size = 1 + static_cast<std::size_t>(std::count(header.begin(), header.end(), ','));
		constexpr std::array<std::uint32_t, 5> minimum_ms{0, 3000, 10000, 30000, 3000};
		std::uint32_t stage{};
		for (std::size_t i = 0; i < size; ++i)
		{
			const auto end = body.find(i + 1 == size ? '\n' : ',');
			if (!end || end > 10) return false;
			std::uint32_t value{};
			const auto r = std::from_chars(body.data(), body.data() + end, value);
			if (r.ec != std::errc{} || r.ptr != body.data() + end) return false;
			if (i == 1)
			{
				if (!value || value > (boot ? 3u : 4u)) return false;
				stage = value;
			}
			if (boot && i == 19 && value > 1) return false;
			if (!boot && ((i == 2 && value < minimum_ms[stage]) || ((i == 3 || i == 5) && !value) ||
				(i == 10 && value > 7) || (i == 14 && value > 31) || ((i == 15 || i == 16) && value > 1) ||
				(i == 17 && value > 239) || (i == 45 && value > 7) || (i == 46 && value > 15) ||
				(i == 60 && value > 2) || (i == 61 && value > 31))) return false;
			body.remove_prefix(end + 1);
		}
		return body.empty();
	}
	inline constexpr std::size_t columns = 30 + uwp_guest_trace::stages * 4;
	static_assert(columns == 82 && uwp_log_upload::columns == 8);

	inline constexpr std::string_view probe(format kind)
	{
		switch (kind)
		{
		case format::trace_v1: return "NEXIA_TRACE_V1";
		case format::trace_v2: return "NEXIA_TRACE_V2";
		case format::log_v1: return "NEXIA_LOG_V1";
		case format::boot_v1: return "NEXIA_BOOT_V1";
		case format::gap_v1: return "NEXIA_GAP_V1";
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
		else if (magic == probe(format::boot_v1)) kind = format::boot_v1;
		else if (magic == probe(format::gap_v1)) kind = format::gap_v1;
		else return false;
		if (magic.size() == body.size()) return false;
		body.remove_prefix(magic.size() + 1);
		const auto delimiter = body.find('|');
		if (delimiter == body.npos || !valid_id(body.substr(0, delimiter))) return false;
		body.remove_prefix(delimiter + 1);
		const auto newline = body.find('\n');
		if (newline == body.npos || !valid_version(body.substr(0, newline))) return false;
		body.remove_prefix(newline + 1);
		if (automatic(kind))
		{
			if (!numeric_valid(body, kind)) return false;
			if (detected) *detected = kind;
			return true;
		}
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
