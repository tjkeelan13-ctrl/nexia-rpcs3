#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace uwp_update::feed
{
	using version = std::array<unsigned, 4>;

	// Only accept the exact tag shape emitted by package-beta.ps1. This
	// also bounds every component of a generated GitHub release URL.
	inline std::optional<version> parse_version(std::string_view text)
	{
		version result{};
		for (unsigned i = 0; i < result.size(); ++i)
		{
			if (i && !text.starts_with('.')) return {};
			if (i) text.remove_prefix(1);
			unsigned digits = 0;
			while (!text.empty() && text.front() >= '0' && text.front() <= '9')
			{
				if (++digits > 5 || (digits > 1 && result[i] == 0)) return {};
				result[i] = result[i] * 10 + (text.front() - '0');
				text.remove_prefix(1);
			}
			if (!digits || result[i] > 65535) return {};
		}
		if (!text.empty()) return {};
		return result;
	}

	// The UWP build has no JSON dependency. Walk only the expected fields
	// of the public releases array. Never search release notes, trust URLs
	// supplied by the response or act on a truncated document.
	class reader
	{
		std::string_view s;

		void space()
		{
			while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r'))
				s.remove_prefix(1);
		}

		bool eat(char c)
		{
			if (!s.starts_with(c)) return false;
			s.remove_prefix(1);
			return true;
		}

		bool string(std::string_view& raw)
		{
			if (!eat('"')) return false;
			const auto start = s;
			while (!s.empty())
			{
				if (s.front() == '"')
				{
					raw = start.substr(0, start.size() - s.size());
					return eat('"');
				}
				if (static_cast<unsigned char>(s.front()) < 32) return false;
				if (!eat('\\')) { s.remove_prefix(1); continue; }
				if (eat('u'))
				{
					for (unsigned i = 0; i < 4; ++i)
					{
						if (s.empty() || std::string_view("0123456789abcdefABCDEF").find(s.front()) == s.npos) return false;
						s.remove_prefix(1);
					}
				}
				else
				{
					if (s.empty() || std::string_view("\"\\/bfnrt").find(s.front()) == s.npos) return false;
					s.remove_prefix(1);
				}
			}
			return false;
		}

		template <typename F>
		bool group(char open, F visit)
		{
			const char close = open == '[' ? ']' : '}';
			if (!eat(open)) return false;
			space();
			if (eat(close)) return true;
			do
			{
				space();
				std::string_view key;
				if (open == '{')
				{
					if (!string(key)) return false;
					space();
					if (!eat(':')) return false;
					space();
				}
				if (!visit(key)) return false;
				space();
			} while (eat(','));
			return eat(close);
		}

		bool digits()
		{
			const auto n = s.size();
			while (!s.empty() && s.front() >= '0' && s.front() <= '9') s.remove_prefix(1);
			return n != s.size();
		}

		bool skip(unsigned depth = 0)
		{
			if (depth > 24 || s.empty()) return false;
			if (s.front() == '[' || s.front() == '{')
				return group(s.front(), [&](auto) { return skip(depth + 1); });
			std::string_view ignored;
			if (s.front() == '"') return string(ignored);
			if (s.starts_with("true") || s.starts_with("null")) { s.remove_prefix(4); return true; }
			if (s.starts_with("false")) { s.remove_prefix(5); return true; }
			eat('-');
			if (!eat('0') && !digits()) return false;
			if (eat('.') && !digits()) return false;
			if (eat('e') || eat('E'))
			{
				if (!eat('+')) eat('-');
				return digits();
			}
			return true;
		}

		bool asset(bool& uploaded)
		{
			std::string_view name, state;
			bool positive = false;
			if (!group('{', [&](std::string_view key)
			{
				if (key == "name") return string(name);
				if (key == "state") return string(state);
				if (key == "size")
				{
					positive = !s.empty() && s.front() >= '1' && s.front() <= '9';
					return eat('0') || digits();
				}
				return skip();
			})) return false;
			if (positive && state == "uploaded" && name == "NexiaRPCS3-Xbox-Beta.appx") uploaded = true;
			return true;
		}

	public:
		explicit reader(std::string_view data) : s(data) {}

		std::string newest()
		{
			space();
			std::string_view best;
			version highest{};
			if (!group('[', [&](auto)
			{
				std::string_view tag;
				bool published = false, uploaded = false;
				if (!group('{', [&](std::string_view key)
				{
					if (key == "tag_name") return string(tag);
					if (key == "draft") published = s.starts_with("false");
					if (key == "assets") return group('[', [&](auto) { return asset(uploaded); });
					return skip();
				})) return false;
				if (published && uploaded && tag.starts_with('v'))
				{
					tag.remove_prefix(1);
					if (const auto v = parse_version(tag); v && (best.empty() || *v > highest))
					{
						highest = *v;
						best = tag;
					}
				}
				return true;
			})) return {};
			space();
			return s.empty() ? std::string(best) : std::string{};
		}
	};
}
