#pragma once

#include "uwp_game_download.h"

#include <algorithm>
#include <memory>
#include <string_view>
#include <zlib.h>

namespace uwp_game_download
{
	// One-pass extraction to the same private staging sink used by raw ISOs.
	// Never create a file from a ZIP member name. Only a complete ISO with
	// matching CRC and central directory metadata can reach the game scanner.
	class disc_zip
	{
		using u64_t = std::uint64_t;
		using view = std::string_view;
		static constexpr std::size_t chunk = 256 * 1024;
		static constexpr u64_t limit = 64ull << 30;
		static constexpr auto bad_zip = "Use a ZIP containing one PS3 ISO, stored or deflated, without a password. You can also extract it first.";
		static constexpr auto damaged = "The ZIP size or checksum did not match. Check the source and retry.";
		progress& status;
		const sink& output;
		const u64_t budget;
		std::unique_ptr<unsigned char[]> buffer{new unsigned char[chunk]};
		z_stream stream{};
		std::string name, tail;
		u64_t offset = 0, header_size = 0, packed = 0, unpacked = 0, stored_left = 0;
		u64_t expected_packed = 0, expected_size = 0;
		unsigned method = 0, flags = 0;
		uLong crc = 0, expected_crc = 0;
		bool initialized = false, ended = false;

		// Callers validate the record bounds before reading fixed-width fields.
		static u64_t le(view s, std::size_t at, unsigned count = 4)
		{
			u64_t v = 0;
			for (unsigned i = 0; i < count; ++i)
				v |= u64_t{static_cast<unsigned char>(s[at + i])} << (8 * i);
			return v;
		}

		static bool is_iso(view filename)
		{
			if (filename.size() < 5) return false;
			const auto ext = filename.substr(filename.size() - 4);
			return ext[0] == '.' && (ext[1] | 32) == 'i' && (ext[2] | 32) == 's' && (ext[3] | 32) == 'o';
		}

		static bool sizes(view extra, u64_t& size, u64_t& compressed, u64_t& start)
		{
			if (size != 0xffffffff && compressed != 0xffffffff && start != 0xffffffff) return true;
			while (extra.size() >= 4)
			{
				const auto tag = le(extra, 0, 2), len = le(extra, 2, 2);
				extra.remove_prefix(4);
				if (len > extra.size()) return false;
				if (tag == 1)
				{
					auto values = extra.substr(0, len);
					for (auto* n : {&size, &compressed, &start})
					{
						if (*n != 0xffffffff) continue;
						if (values.size() < 8) return false;
						*n = le(values, 0, 8);
						values.remove_prefix(8);
					}
					return true;
				}
				extra.remove_prefix(len);
			}
			return false;
		}

		std::string begin(view& data)
		{
			// A leading directory or small readme is fine. No other member is extracted.
			while (data.size() >= 30 && le(data, 0) == 0x04034b50)
			{
				flags = static_cast<unsigned>(le(data, 6, 2));
				method = static_cast<unsigned>(le(data, 8, 2));
				expected_crc = static_cast<uLong>(le(data, 14));
				expected_packed = le(data, 18);
				expected_size = le(data, 22);
				const auto n = le(data, 26, 2), extra = le(data, 28, 2);
				header_size = 30 + n + extra;
				if ((flags & 0x2041) || header_size > data.size() || !n) return bad_zip;
				u64_t unused = 0;
				if (!sizes(data.substr(30 + n, extra), expected_size, expected_packed, unused)) return bad_zip;
				const auto filename = data.substr(30, n);
				data.remove_prefix(header_size);
				if (!is_iso(filename))
				{
					if ((flags & 8) || expected_packed > data.size()) return bad_zip;
					data.remove_prefix(expected_packed);
					offset += header_size + expected_packed;
					continue;
				}
				if (method != 0 && method != 8) return bad_zip;
				if (expected_size > limit || expected_size > budget)
					return "Not enough room for the uncompressed disc image, or the image exceeds 64 GiB.";
				name = filename;
				if (method == 8)
				{
					initialized = inflateInit2(&stream, -MAX_WBITS) == Z_OK;
					if (!initialized) return "Could not start ZIP extraction.";
				}
				else
				{
					if (expected_packed != expected_size || !expected_packed) return bad_zip;
					stored_left = expected_packed;
				}
				status.unpacking = true;
				return {};
			}
			return bad_zip;
		}

		std::string emit(const unsigned char* data, std::size_t size)
		{
			if (status.state.load() == phase::cancelled) return "Download cancelled.";
			if (size > budget - unpacked || size > limit - unpacked)
				return "Not enough space for the uncompressed ISO or the size exceeds 64 GiB.";
			if (expected_size && unpacked + size > expected_size) return damaged;
			const auto* bytes = reinterpret_cast<const char*>(data);
			if (unpacked <= 0x8005 && unpacked + size > 0x8001)
			{
				for (auto i = std::max<u64_t>(unpacked, 0x8001); i < std::min<u64_t>(unpacked + size, 0x8006); ++i)
					if (bytes[i - unpacked] != "CD001"[i - 0x8001]) return bad_zip;
			}
			if (!output(bytes, size)) return "The game drive stopped accepting writes. Check free space and reconnect the drive.";
			crc = crc32(crc, data, static_cast<uInt>(size));
			unpacked += size;
			return {};
		}

	public:
		disc_zip(progress& p, const sink& write, u64_t available) : status(p), output(write), budget(available) {}
		~disc_zip() { if (initialized) inflateEnd(&stream); }

		std::string feed(view data)
		{
			if (name.empty())
				if (auto error = begin(data); !error.empty()) return error;

			while (!ended && !data.empty())
			{
				if (!method)
				{
					const auto count = std::min<u64_t>(stored_left, data.size());
					if (auto e = emit(reinterpret_cast<const unsigned char*>(data.data()), count); !e.empty()) return e;
					data.remove_prefix(count);
					packed += count;
					stored_left -= count;
					ended = !stored_left;
					continue;
				}
				stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
				stream.avail_in = static_cast<uInt>(data.size());
				stream.next_out = buffer.get();
				stream.avail_out = chunk;
				const auto rc = inflate(&stream, Z_NO_FLUSH);
				const auto used = data.size() - stream.avail_in;
				const auto produced = chunk - stream.avail_out;
				if ((rc != Z_OK && rc != Z_STREAM_END) || (!used && !produced && rc != Z_STREAM_END)) return damaged;
				if (produced)
					if (auto e = emit(buffer.get(), produced); !e.empty()) return e;
				data.remove_prefix(used);
				packed += used;
				ended = rc == Z_STREAM_END;
			}
			if (tail.size() + data.size() > 1024 * 1024) return bad_zip;
			if (!data.empty()) tail.append(data);
			return {};
		}

		std::string finish() const
		{
			if (!ended || unpacked < 0x8006 || unpacked % 2048 != 0 || tail.size() < 22) return damaged;
			if (!(flags & 8) && (expected_crc != crc || expected_packed != packed || expected_size != unpacked)) return damaged;
			const view end = tail;
			const auto eocd = end.rfind("PK\x05\x06");
			if (eocd == end.npos || eocd + 22 > end.size() || eocd + 22 + le(end, eocd + 20, 2) != end.size() ||
				le(end, eocd + 4) != 0 || le(end, eocd + 8, 2) != le(end, eocd + 10, 2)) return damaged;
			u64_t entries = le(end, eocd + 10, 2), length = le(end, eocd + 12), start = le(end, eocd + 16);
			const u64_t base = offset + header_size + packed;
			u64_t footer = eocd;
			if (eocd >= 20 && le(end, eocd - 20) == 0x07064b50)
			{
				const auto pos = le(end, eocd - 12, 8);
				if (pos < base || pos - base > eocd - 20 || eocd - 20 - (pos - base) < 56) return damaged;
				footer = pos - base;
				if (le(end, footer) != 0x06064b50 || le(end, footer + 16, 8) || le(end, eocd - 4) != 1) return damaged;
				entries = le(end, footer + 32, 8);
				length = le(end, footer + 40, 8);
				start = le(end, footer + 48, 8);
			}
			if (start < base || start - base > footer || length != footer - (start - base) || entries > 4096) return damaged;
			auto dir = end.substr(start - base, length);
			bool found = false;
			for (u64_t i = 0; i < entries; ++i)
			{
				if (dir.size() < 46 || le(dir, 0) != 0x02014b50) return damaged;
				const auto n = le(dir, 28, 2), extra = le(dir, 30, 2), note = le(dir, 32, 2);
				if (46 + n + extra + note > dir.size()) return damaged;
				const auto file = dir.substr(46, n);
				if (is_iso(file))
				{
					if (found || file != name) return bad_zip;
					auto size = le(dir, 24), compressed = le(dir, 20), pos = le(dir, 42);
					if (!sizes(dir.substr(46 + n, extra), size, compressed, pos) || pos != offset || le(dir, 16) != crc ||
						compressed != packed || size != unpacked || le(dir, 10, 2) != method || le(dir, 8, 2) != flags) return damaged;
					found = true;
				}
				dir.remove_prefix(46 + n + extra + note);
			}
			return found && dir.empty() ? std::string{} : damaged;
		}
	};
}
