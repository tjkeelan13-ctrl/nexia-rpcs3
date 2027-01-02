#include "uwp_link_inbox.h"
#include "uwp_game_download.h"
#include "third_party/qrcodegen/qrcodegen.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <string_view>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/random.h>
#include <sys/select.h>
#include <unistd.h>
#endif

namespace uwp_link_inbox
{
	namespace
	{
		using namespace std::literals;
		using clock = std::chrono::steady_clock;
#ifdef _WIN32
		using socket_id = SOCKET;
		constexpr socket_id invalid = INVALID_SOCKET;
		using addr_len = int;
#else
		using socket_id = int;
		constexpr socket_id invalid = -1;
		using addr_len = socklen_t;
#endif
		struct handle
		{
			socket_id id;
			explicit handle(socket_id s) : id(s) {}
			handle(const handle&) = delete;
			handle& operator=(const handle&) = delete;
			~handle()
			{
				if (id != invalid)
				{
#ifdef _WIN32
					closesocket(id);
#else
					close(id);
#endif
				}
			}
			bool nonblocking() const
			{
#ifdef _WIN32
				u_long on = 1;
				return ioctlsocket(id, FIONBIO, &on) == 0;
#else
				return fcntl(id, F_SETFL, O_NONBLOCK) == 0;
#endif
			}
		};

		bool home_ip(std::uint32_t network)
		{
			const auto ip = ntohl(network);
#ifdef NEXIA_TEST_LOOPBACK
			if (ip == 0x7f000001) return true;
#endif
			return (ip >> 24) == 10 || (ip >> 16) == 0xc0a8 || (ip >> 20) == 0xac1;
		}

		bool local_ip(sockaddr_in& local)
		{
			local.sin_family = AF_INET;
#ifdef NEXIA_TEST_LOOPBACK
			local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			return true;
#else
			// Ask the routing table for our own default interface. UDP connect does not
			// send a datagram. Never listen on wildcard, public or loopback addresses.
			handle route(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
			sockaddr_in target{};
			target.sin_family = AF_INET;
			target.sin_addr.s_addr = htonl(0xc0000201u); // TEST-NET-1
			target.sin_port = htons(9);
			addr_len n = sizeof(local);
			if (route.id == invalid || connect(route.id, reinterpret_cast<sockaddr*>(&target), sizeof(target)) != 0 ||
				getsockname(route.id, reinterpret_cast<sockaddr*>(&local), &n) != 0 || !home_ip(local.sin_addr.s_addr))
				return false;
			local.sin_port = 0;
			return true;
#endif
		}

		std::string token()
		{
			std::uint32_t value = 0;
#ifdef _WIN32
			if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&value), sizeof(value), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
				return {};
#else
			if (getrandom(&value, sizeof(value), 0) != sizeof(value))
				return {};
#endif
			return "/" + std::to_string(10000000u + value % 90000000u);
		}

		qr_image make_code(const std::string& address)
		{
			std::uint8_t temp[qrcodegen_BUFFER_LEN_FOR_VERSION(5)]{}, code[sizeof(temp)]{};
			if (!qrcodegen_encodeText(address.c_str(), temp, code, qrcodegen_Ecc_MEDIUM, 1, 5, qrcodegen_Mask_AUTO, true))
				return {};
			const int modules = qrcodegen_getSize(code);
			// Four clear modules on every side, rendered at integer scale before XAML scaling.
			const unsigned side = static_cast<unsigned>((modules + 8) * 8);
			qr_image image{side, std::vector<std::uint32_t>(side * side, 0xffffffff)};
			for (unsigned y = 32; y < side - 32; ++y)
				for (unsigned x = 32; x < side - 32; ++x)
					if (qrcodegen_getModule(code, static_cast<int>(x / 8) - 4, static_cast<int>(y / 8) - 4))
						image.pixels[y * side + x] = 0xff091621;
			return image;
		}

		bool wait_socket(socket_id id, bool writing, clock::time_point end, const std::atomic<bool>& cancel)
		{
			while (!cancel.load() && clock::now() < end)
			{
				fd_set set;
				FD_ZERO(&set);
				FD_SET(id, &set);
				timeval timeout{0, 150000};
#ifdef _WIN32
				const int nfds = 0;
#else
				const int nfds = id + 1;
#endif
				const int rv = select(nfds, writing ? nullptr : &set, writing ? &set : nullptr, nullptr, &timeout);
				if (rv != 0) return rv > 0;
			}
			return false;
		}

		constexpr auto page = R"HTML(<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Send to Nexia</title>
<style>
*{box-sizing:border-box}body{margin:0;background:#08121f;color:#f1f6ff;font:16px/1.5 system-ui,sans-serif;min-height:100vh;padding:8vh 20px}
main{max-width:470px;margin:auto}header{display:flex;align-items:center;gap:10px;font:bold 14px system-ui;letter-spacing:3px}
i{display:block;width:29px;height:29px;border:7px solid #60ddc9;border-radius:9px 3px;transform:rotate(-10deg)}
h1{font-size:clamp(29px,7vw,38px);line-height:1.1;letter-spacing:-1px;margin:42px 0 12px}
p{color:#bacbda;margin:0 0 24px}form{background:#132237;padding:22px;border:1px solid #263c53;border-radius:20px}
label{font-weight:600}textarea,button{display:block;width:100%;padding:14px;border-radius:12px;font:inherit}
textarea{background:#08121f;color:#fff;border:1px solid #406176;margin:10px 0 18px;resize:vertical}
textarea:focus{outline:2px solid #60ddc9}button{border:0;background:#60ddc9;color:#092328;font-weight:700;cursor:pointer}
button+button{background:transparent;color:#9aebdc;margin:6px 0 -10px}small{display:block;color:#a3b8ca;margin:20px 4px}
</style></head><body><main><header><i></i>NEXIA &nbsp; / &nbsp; XBOX</header>)HTML"sv;

		constexpr auto form = R"HTML(<h1>Send a game link</h1><p>Paste a direct link to your own ISO, PKG or ZIP containing one ISO. Your Xbox downloads the game after you confirm.</p>
<form method="post" autocomplete="off"><label for="link">Download or Game Share address</label>
<textarea id="link" name="link" rows="3" required maxlength="2048" inputmode="url" spellcheck="false" autocapitalize="off" autocorrect="off" placeholder="https://"></textarea>
<button name="mode" value="file">Send to Xbox</button><button name="mode" value="folder">Browse a shared folder</button></form>
<small>Use a trusted home network. This local page uses HTTP. Keep passwords and account credentials out of the link.</small></main></body></html>)HTML"sv;

		bool decode(std::string_view value, std::string& url)
		{
			for (std::size_t i = 0; i < value.size(); ++i)
			{
				unsigned char c = value[i];
				if (c == '%')
				{
					if (i + 2 >= value.size()) return false;
					const auto pos = value.data() + i + 1;
					const auto parsed = std::from_chars(pos, pos + 2, c, 16);
					if (parsed.ec != std::errc{} || parsed.ptr != pos + 2) return false;
					i += 2;
				}
				else if (c == '+') c = ' ';
				if (!c || c > 126) return false;
				url += static_cast<char>(c);
			}
			const auto begin = url.find_first_not_of(" \t\r\n");
			if (begin == url.npos) return false;
			url = url.substr(begin, url.find_last_not_of(" \t\r\n") - begin + 1);
			return true;
		}

		void reply(socket_id peer, std::string_view status, std::string_view content, clock::time_point end, const std::atomic<bool>& cancel)
		{
			std::string message = "HTTP/1.1 " + std::string(status) + "\r\nConnection: close\r\nCache-Control: no-store\r\n"
				"Content-Type: text/html; charset=utf-8\r\nReferrer-Policy: same-origin\r\nX-Content-Type-Options: nosniff\r\n"
				"Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; form-action 'self'; base-uri 'none'; frame-ancestors 'none'\r\n"
				"Content-Length: " + std::to_string(page.size() + content.size()) + "\r\n\r\n";
			message += page;
			message += content;
			std::size_t sent = 0;
			while (sent < message.size() && wait_socket(peer, true, end, cancel))
			{
#ifdef _WIN32
				constexpr int flags = 0;
#else
				constexpr int flags = MSG_NOSIGNAL;
#endif
				const int n = send(peer, message.data() + sent, static_cast<int>(message.size() - sent), flags);
				if (n <= 0) return;
				sent += n;
			}
		}

		void serve(socket_id peer, const std::string& host, const std::string& path, clock::time_point end, const std::atomic<bool>& cancel, result& answer)
		{
			std::string data;
			const auto read_more = [&]()
			{
				if (!wait_socket(peer, false, end, cancel)) return false;
				char buf[2048];
				const int n = recv(peer, buf, sizeof(buf), 0);
				if (n <= 0) return false;
				data.append(buf, n);
				return data.size() <= 16384;
			};
			while (data.find("\r\n\r\n") == data.npos)
				if (!read_more()) return;
			const auto body_start = data.find("\r\n\r\n") + 4;
			if (body_start > 8192) return;
			const auto first = data.find("\r\n");
			const std::string line = data.substr(0, first);
			const bool get = line == "GET " + path + " HTTP/1.1";
			const bool post = line == "POST " + path + " HTTP/1.1";
			std::size_t length = 0;
			bool valid_host = false, encoded = false, size_set = false, opaque = false, same_site = false;
			for (auto at = first + 2; at < body_start - 2;)
			{
				const auto next = data.find("\r\n", at);
				const auto colon = data.find(':', at);
				if (colon >= next) return;
				auto field = data.substr(at, colon - at);
				for (char& c : field)
					if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
				const auto value_at = data.find_first_not_of(" \t", colon + 1);
				if (value_at > next) return;
				const auto value = data.substr(value_at, next - value_at);
				if (field == "host")
				{
					if (valid_host || value != host) return;
					valid_host = true;
				}
				// A privacy setting may replace Origin with "null". Only accept that
				// when the browser also attests to a same-origin form submission.
				if (field == "origin" && value != "http://" + host)
				{
					if (value != "null") return;
					opaque = true;
				}
				if (field == "sec-fetch-site")
				{
					if (post && value != "same-origin") return;
					same_site = value == "same-origin";
				}
				if (field == "transfer-encoding") return;
				if (field == "content-type") encoded = value == "application/x-www-form-urlencoded";
				if (field == "content-length")
				{
					const auto last = value.data() + value.size();
					const auto n = std::from_chars(value.data(), last, length);
					if (size_set || n.ec != std::errc{} || n.ptr != last || length > 7000) return;
					size_set = true;
				}
				at = next + 2;
			}
			if (!valid_host || (!get && !post))
				return reply(peer, "404 Not Found", "<h1>Scan the code on your Xbox.</h1>", end, cancel);
			if (get) return reply(peer, "200 OK", form, end, cancel);
			if (!encoded || !size_set || (opaque && !same_site)) return;
			while (data.size() < body_start + length)
				if (!read_more()) return;
			auto body = std::string_view(data).substr(body_start, length);
			const bool folder = body.ends_with("&mode=folder");
			if (folder) body.remove_suffix(12);
			else if (body.ends_with("&mode=file")) body.remove_suffix(10);

			std::string url;
			if (!body.starts_with("link=") || body.find('&') != body.npos || !decode(body.substr(5), url) || !uwp_game_download::validate_source(url, folder))
				return reply(peer, "400 Bad Request", "<h1>Check your link</h1><p>Use a direct HTTPS link or a private Game Share address. Go back to try again.</p>", end, cancel);
			const auto start = url.find("://") + 3;
			answer.host = url.substr(start, url.find_first_of("/?", start) - start);
			answer.url = std::move(url);
			answer.folder = folder;
			reply(peer, "200 OK", "<h1>Link sent</h1><p>Confirm the source on your Xbox. You can close this tab.</p>", end, cancel);
		}
	}

	qr_image guide_code(const std::string& address)
	{
		return make_code(address);
	}

	result receive(const std::atomic<bool>& cancel, const display& ready)
	{
		const auto end = clock::now() + 3min;
		result answer;
		const auto path = token();
		sockaddr_in local{};
		handle server(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
		addr_len size = sizeof(local);
		if (path.empty() || !local_ip(local) || server.id == invalid || !server.nonblocking() ||
			bind(server.id, reinterpret_cast<sockaddr*>(&local), size) != 0 || listen(server.id, 4) != 0 ||
			getsockname(server.id, reinterpret_cast<sockaddr*>(&local), &size) != 0)
		{
			answer.error = "Could not open a local page. Connect the Xbox to your home network or use a direct link.";
			return answer;
		}
		const auto ip = ntohl(local.sin_addr.s_addr);
		const auto host = std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 255) + "." +
			std::to_string((ip >> 8) & 255) + "." + std::to_string(ip & 255) + ":" + std::to_string(ntohs(local.sin_port));
		const std::string address = "http://" + host + path;
		ready(address, make_code(address));
		while (wait_socket(server.id, false, end, cancel))
		{
			sockaddr_in from{};
			addr_len n = sizeof(from);
			handle peer(accept(server.id, reinterpret_cast<sockaddr*>(&from), &n));
			if (peer.id == invalid || !home_ip(from.sin_addr.s_addr) || !peer.nonblocking()) continue;
			serve(peer.id, host, path, std::min(end, clock::now() + 4s), cancel, answer);
			if (!answer.url.empty()) return answer;
		}
		if (!cancel.load()) answer.error = "The code expired. Select Send from phone or PC again for a fresh code.";
		return answer;
	}
}
