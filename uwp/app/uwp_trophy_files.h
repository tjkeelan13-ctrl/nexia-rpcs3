#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace uwp_trophy
{
	enum class result : std::uint32_t { unchecked, current, absent, layout, content, unreadable, unsupported, blocked };

	struct verification
	{
		result reason{};
		std::uint32_t matched{};
	};

	// A trophy archive supplies static files in one directory. Never
	// accept the user's unlock database as an archive asset.
	constexpr bool asset(std::string_view name)
	{
		if (name.empty() || name.back() == '.' || name.back() == ' ' ||
			name.find_first_of("/\\:") != std::string_view::npos) return false;
		constexpr std::string_view user = "TROPUSR.DAT";
		if (name.size() != user.size()) return true;
		for (std::size_t i = 0; i < user.size(); ++i)
		{
			const char c = name[i];
			if ((c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c) != user[i]) return true;
		}
		return false;
	}

	// Inspect the actual extracted set, after language selection. Never use
	// the presence of a directory, package timestamp or icon size as a hit.
	// The mutable unlock database is owned by TROPUSRLoader.
	class installed_set
	{
		std::map<std::string, std::uint64_t> remaining;
		std::vector<char> source, copy;
		verification check{result::current};

	public:
		bool add(const std::string& name, std::uint64_t size, bool regular)
		{
			if (name == "." || name == "..") return true;
			if (!regular) return false;
			if (name == "TROPUSR.DAT") return true;
			return remaining.emplace(name, size).second;
		}

		template<class Open, class Read>
		bool match(const std::string& name, std::uint64_t size, Open open, Read read)
		{
			const auto it = remaining.find(name);
			if (it == remaining.end() || it->second != size)
			{
				check.reason = result::layout;
				return false;
			}
			auto file = open();
			if (!file || file.size() != size)
			{
				check.reason = result::unreadable;
				return false;
			}
			for (std::uint64_t pos = 0; pos < size;)
			{
				const auto count = static_cast<std::size_t>((std::min)(size - pos, std::uint64_t{64 * 1024}));
				source.resize(count);
				copy.resize(count);
				if (read(source.data(), count) != count || file.read(copy.data(), count) != count)
				{
					check.reason = result::unreadable;
					return false;
				}
				if (std::memcmp(source.data(), copy.data(), count))
				{
					check.reason = result::content;
					return false;
				}
				pos += count;
			}
			remaining.erase(it);
			++check.matched;
			return true;
		}

		verification finish() const
		{
			if (check.reason == result::current && (!remaining.empty() || !check.matched))
				return {result::layout, check.matched};
			return check;
		}
	};

	// Only extracted, recreatable icons. Configuration and progress files
	// still take the durable path. A subsequent launch rechecks all bytes.
	constexpr bool icon(std::string_view name)
	{
		return name.size() > 4 && name.ends_with(".PNG");
	}
}
