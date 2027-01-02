#pragma once

#include <cstdint>
#include <string>

namespace cell_ssl
{
	enum class result
	{
		sized, copied, empty, unavailable, read_failure, no_buffer, too_small, invalid_address
	};

	constexpr unsigned cert_count = 58;
	constexpr std::uint64_t known_flags = (std::uint64_t{1} << cert_count) - 1;
	// Firmware CA files are small. Bound the entire temporary allocation
	// independently of the caller's advertised capacity and file sizes.
	constexpr std::uint32_t bundle_limit = 8 * 1024 * 1024;

	enum SpecialCerts : unsigned
	{
		BaltimoreCert           = 6,
		Class3G2V2Cert          = 13,
		ClassSSV4Cert           = 15,
		EntrustNetCert          = 18,
		GTECyberTrustGlobalCert = 23
	};

	// Keep the PS3 "normal" set's non-sequential firmware file mapping.
	constexpr unsigned file_id(unsigned id, bool normal)
	{
		if (!normal || id < BaltimoreCert || id > GTECyberTrustGlobalCert) return id;
		if (id == BaltimoreCert) return GTECyberTrustGlobalCert;
		if (id == Class3G2V2Cert) return BaltimoreCert;
		if (id == EntrustNetCert) return ClassSSV4Cert;
		return id - 1;
	}

	// The firmware installer can check the same filenames before dev_flash is mounted.
	inline std::string relative_path(unsigned id)
	{
		return std::string("data/cert/CA") + (id < 10 ? "0" : "") + std::to_string(id) + ".cer";
	}

	// A non-null required pointer selects a size query. As on older builds,
	// unavailable individual roots are skipped. Publish a complete binary
	// bundle once, even if the firmware changed since the size query.
	template <typename Open, typename WriteSize, typename WriteBundle>
	result load(std::uint64_t flags, bool query, bool has_buffer, std::uint32_t capacity,
		Open open, WriteSize write_size, WriteBundle write_bundle)
	{
		flags &= known_flags;
		if (!flags)
		{
			if (query && !write_size(0)) return result::invalid_address;
			return result::empty;
		}
		if (!query && (!has_buffer || !capacity)) return result::no_buffer;

		const bool normal = (flags & (std::uint64_t{1} << (BaltimoreCert - 1))) != 0;
		std::string bundle;
		std::uint32_t total = 0;
		for (unsigned i = 1; i <= cert_count; ++i)
		{
			if (!(flags & (std::uint64_t{1} << (i - 1)))) continue;
			auto file = open(file_id(i, normal));
			if (!file) continue;

			const auto length = file.size();
			if (!length) continue;
			if (length > bundle_limit - total) return result::read_failure;
			if (!query)
			{
				if (length > capacity - total) return result::too_small;
				bundle.resize(total + length);
				if (file.read(bundle.data() + total, length) != length) return result::read_failure;
			}
			total += static_cast<std::uint32_t>(length);
		}

		if (query && !write_size(total)) return result::invalid_address;
		if (!total) return result::unavailable;
		if (query) return result::sized;
		if (!write_bundle(bundle.data(), total)) return result::invalid_address;
		return result::copied;
	}
}
