#include "uwp_certificate.h"
#include "uwp_watchdog.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <limits>

namespace
{
	using cell_ssl::result;
	using u32 = std::uint32_t;
	using u64 = std::uint64_t;

	struct file
	{
		std::string_view data{};
		bool truncated = false;
		u64 override_size = 0;
		explicit operator bool() const { return data.data() != nullptr; }
		u64 size() const { return override_size ? override_size : data.size(); }
		u64 read(char* dest, u64 n) const
		{
			assert(n <= data.size());
			if (truncated) --n;
			std::memcpy(dest, data.data(), n);
			return n;
		}
	};

	struct fixture
	{
		std::array<file, cell_ssl::cert_count + 1> files{};
		std::array<char, 12> memory{};
		std::uint32_t required = UINT32_MAX;
		unsigned writes = 0, opened = 0;
		bool writable = true;

		result call(u64 flags, bool query, u32 capacity, bool pointer = true)
		{
			return cell_ssl::load(flags, query, pointer, capacity,
				[&](unsigned id)
				{
					assert(id > 0 && id < files.size());
					++opened;
					return files[id];
				},
				[&](u32 size)
				{
					assert(query);
					if (!writable) return false;
					required = size;
					return true;
				},
				[&](char* bytes, u32 size)
				{
					assert(!query && pointer && size && size <= capacity);
					if (!writable || size > memory.size() - 2) return false;
					++writes;
					std::memcpy(memory.data() + 1, bytes, size);
					return true;
				});
		}
	};
}

int main()
{
	using namespace uwp_diagnostics;
	static_assert(cell_ssl::file_id(6, true) == 23 && cell_ssl::file_id(13, true) == 6);
	static_assert(cell_ssl::file_id(18, true) == 15 && cell_ssl::file_id(23, true) == 22);
	static_assert(cell_ssl::file_id(12, true) == 11 && cell_ssl::file_id(12, false) == 12);
	static_assert(cell_ssl::file_id(24, true) == 24);
	assert(cell_ssl::relative_path(1) == "data/cert/CA01.cer");
	assert(cell_ssl::relative_path(58) == "data/cert/CA58.cer");

	fixture flash;
	const auto open = [&](unsigned id) { return flash.files.at(id); };
	assert(!uwp_firmware::has_certificate(0, open));
	flash.files[1].data = "";
	flash.files[2].data = "x";
	flash.files[2].truncated = true;
	assert(!uwp_firmware::has_certificate(0, open));
	flash.files[6].data = "other";
	assert(uwp_firmware::has_certificate(0, open));
	constexpr u64 baltimore = 1u << 5;
	assert(!uwp_firmware::has_certificate(baltimore, open));
	record_certificate(result::unavailable, baltimore | (u64{1} << 62));
	assert(missing_roots == baltimore && needs_certificate_repair(flags.load()));
	assert(!needs_certificate_repair(cert_missing | cert_sized));
	assert(!needs_certificate_repair(cert_missing | cert_copied));
	assert(!needs_certificate_repair(cert_missing | static_cast<u32>(fatal)));
	assert(!needs_certificate_repair(0));
	flash.files[23].data = "restored";
	assert(uwp_firmware::has_certificate(missing_roots.load(), open));
	assert(flash.call(baltimore, true, 0) == result::sized && flash.required == 8);
	assert(flash.call(baltimore, false, flash.required) == result::copied);
	assert(std::string_view(flash.memory.data() + 1, 8) == "restored");

	fixture f;
	f.memory.fill('!');
	f.files[1].data = std::string_view{"A\0B", 3};
	f.files[58].data = "CD";
	constexpr u64 two_files = 1 | (u64{1} << 57);
	assert(f.call(0, false, 0, false) == result::empty);
	assert(f.call(u64{1} << 58, true, 0, false) == result::empty && !f.required);
	assert(f.call(1, false, 0) == result::no_buffer);
	assert(f.call(1, false, UINT32_MAX, false) == result::no_buffer);
	assert(!f.opened && !f.writes);

	// Query only, including the case of a caller supplying both pointers.
	assert(f.call(two_files, true, 0, false) == result::sized && f.required == 5);
	assert(f.call(two_files, true, 32) == result::sized && f.required == 5);
	assert(f.call(two_files, false, 4) == result::too_small);
	f.files[58].data = "CDE";
	assert(f.call(two_files, false, f.required) == result::too_small);
	f.files[58].data = "CD";
	f.files[58].truncated = true;
	assert(f.call(two_files, false, 5) == result::read_failure);
	f.files[58].truncated = false;
	f.files[58].override_size = std::numeric_limits<u64>::max();
	assert(f.call(two_files, true, 0) == result::read_failure);
	f.files[58].override_size = 0;
	f.writable = false;
	assert(f.call(1, true, 0) == result::invalid_address);
	assert(f.call(1, false, 3) == result::invalid_address);
	f.writable = true;
	assert(f.call(2, true, 0) == result::unavailable && !f.required);
	assert(f.call(2, false, 8) == result::unavailable);
	assert(f.writes == 0 && std::string_view(f.memory.data(), 12) == "!!!!!!!!!!!!");

	// No C-string truncation and no clearing unused or unowned bytes.
	assert(f.call(two_files, false, 5) == result::copied);
	assert(f.call(two_files | 2, false, UINT32_MAX) == result::copied);
	assert(f.writes == 2 && !std::memcmp(f.memory.data(), "!A\0BCD!!!!!!", 12));
	f.files[23].data = "first";
	f.files[6].data = "last";
	assert(f.call((1 << 5) | (1 << 12), false, 9) == result::copied);
	assert(!std::memcmp(f.memory.data(), "!firstlast!!", 12));
	f.files[6].data = "too big";
	assert(f.call((1 << 5) | (1 << 12), false, 12) == result::invalid_address);
	assert(!std::memcmp(f.memory.data(), "!firstlast!!", 12));

	// The flags survive a new boot, stay numerical and never expose payloads.
	flags = fatal | ppu;
	record_certificate(result::sized);
	record_certificate(result::too_small);
	record_certificate(result::copied);
	uwp_gameplay::collector c;
	c.begin();
	for (unsigned i = 0; i <= 600; ++i) c.frame(50'000, 0, 0, {}, 720);
	flags = 0;
	c.begin();
	u32 context{};
	const auto window = c.take(&context);
	assert(window && context == (cert_sized | cert_short | cert_copied));
	const auto id = std::string(32, 'f');
	const auto wire = encode_gameplay(id, "0.1.35.34", *window, context);
	assert(valid(wire) && wire.find("first") == wire.npos);
	assert(!valid(encode_gameplay(id, "0.1.35.34", *window, context | guest_access)));
	assert(!valid(encode_gameplay(id, "0.1.35.34", *window, report_mask + 1)));
	std::puts(wire.c_str());
}
