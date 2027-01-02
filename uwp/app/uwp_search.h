#pragma once

#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace uwp_search
{
	// "bcus 98-372", "Little Big Planet" and "LBP2" are all convenient
	// to type on a controller. Preserve non-ASCII title bytes verbatim.
	inline std::string fold(std::string_view text)
	{
		std::string out;
		for (std::size_t i = 0; i < text.size(); ++i)
		{
			const auto c = static_cast<unsigned char>(text[i]);
			if (c >= 'A' && c <= 'Z') out += static_cast<char>(c + 'a' - 'A');
			else if (text.substr(i).starts_with("™")) i += 2;
			else if (text.substr(i).starts_with("®")) ++i;
			else if (c >= 128 || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += text[i];
		}
		return out;
	}

	struct query
	{
		std::string value;
		std::vector<std::string> words;

		bool set(std::string_view text)
		{
			if (value == text) return false;
			value = text;
			words.clear();
			while (!text.empty())
			{
				const auto pos = text.find(' ');
				const auto term = fold(text.substr(0, pos));
				if (!term.empty()) words.push_back(term);
				if (pos == text.npos) break;
				text.remove_prefix(pos + 1);
			}
			return true;
		}

		bool matches(std::initializer_list<std::string_view> fields) const
		{
			if (words.empty()) return true;
			std::string line;
			for (const auto field : fields)
			{
				line += fold(field);
				line += '\n';
			}
			constexpr std::string_view full = "littlebigplanet";
			if (const auto pos = line.find(full); pos != line.npos)
				line += "lbp" + line.substr(pos + full.size());
			for (const auto& term : words)
				if (line.find(term) == line.npos) return false;
			return true;
		}
	};
}
