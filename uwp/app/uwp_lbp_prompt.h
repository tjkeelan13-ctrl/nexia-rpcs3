#pragma once

#include <string_view>

namespace uwp_profiles
{
	// Called only for a native LittleBigPlanet user picker. A complete
	// controller label identifies the PS3 port even if no Start reached
	// the guest. Never infer a port from arbitrary digits in a title.
	inline constexpr unsigned lbp_controller_number(std::string_view title) noexcept
	{
		if (title.empty() || title.size() > 160) return 0;
		const auto take = [&](std::string_view token)
		{
			if (title.size() < token.size()) return false;
			for (unsigned i = 0; i < token.size(); ++i)
			{
				char c = title[i];
				if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
				if (c != token[i]) return false;
			}
			title.remove_prefix(token.size());
			return true;
		};
		const auto space = [&]
		{
			const auto before = title.size();
			while (take(" ") || take("\t") || take("\r") || take("\n") ||
				take("\xc2\xa0") || take("\xe2\x80\xaf") || take("\xe3\x80\x80")) {}
			return title.size() != before;
		};
		const auto word = [&](std::string_view text)
		{
			const auto before = title;
			if (take(text) && space()) return true;
			title = before;
			return false;
		};
		space();
		const bool please = word("please");
		const bool prompt = word("select") || word("choose");
		if (please && !prompt) return 0;
		if (prompt)
		{
			if (!word("an") && !word("a") && !word("the")) word("your");
			if (word("user")) word("profile");
			else if (!word("profile")) return 0;
			if (!word("for")) return 0;
			word("the");
		}
		if (!word("wireless") && !prompt) return 0;
		if (!take("controller")) return 0;
		if (!take("\xe2\x84\xa2")) take("\xc2\xae"); // TM or registered mark
		const bool separated = space();
		const bool colon = take(":");
		if (colon) space();
		const char close = take("(") ? ')' : take("[") ? ']' : 0;
		if (close) space();
		if (take("#") || ((separated || colon || close) && take("no."))) space();
		else if (!separated && !colon && !close) return 0;
		if (title.empty() || title.front() < '1' || title.front() > '6') return 0;
		const unsigned number = title.front() - '0';
		title.remove_prefix(1);
		space();
		if (close)
		{
			if (title.empty() || title.front() != close) return 0;
			title.remove_prefix(1);
		}
		space();
		take(".");
		space();
		return title.empty() ? number : 0;
	}
}
