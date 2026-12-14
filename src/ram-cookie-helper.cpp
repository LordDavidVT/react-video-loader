#include "ram-cookie-helper.hpp"
#include "plugin-support.h"

#include <jansson.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shlobj.h>
#include <winhttp.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <netinet/in.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace ramreact {
namespace {

int stricmp_ascii(const char *a, const char *b)
{
#ifdef _WIN32
	return _stricmp(a, b);
#else
	return strcasecmp(a, b);
#endif
}

std::string to_lower_ascii(std::string s)
{
	for (char &c : s)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

#ifdef _WIN32
std::wstring utf8_to_wide(const std::string &s)
{
	if (s.empty())
		return {};
	int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
	if (len <= 0)
		return {};
	std::wstring out(static_cast<size_t>(len), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
	return out;
}

std::string wide_to_utf8(const std::wstring &w)
{
	if (w.empty())
		return {};
	int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
				      nullptr, 0, nullptr, nullptr);
	if (len <= 0)
		return {};
	std::string out(static_cast<size_t>(len), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
			    out.data(), len, nullptr, nullptr);
	return out;
}

std::wstring query_reg_string(HKEY root, const wchar_t *subkey, const wchar_t *value_name)
{
	HKEY key = nullptr;
	if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &key) != ERROR_SUCCESS)
		return {};
	wchar_t buf[MAX_PATH * 4] = {};
	DWORD sz = sizeof(buf);
	DWORD type = 0;
	LONG r = RegQueryValueExW(key, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf),
				  &sz);
	RegCloseKey(key);
	if (r != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ))
		return {};
	buf[std::size(buf) - 1] = L'\0';
	return std::wstring(buf);
}

std::wstring get_env_w(const wchar_t *name)
{
	wchar_t buf[MAX_PATH * 4] = {};
	DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
	if (n == 0 || n >= std::size(buf))
		return {};
	return std::wstring(buf, n);
}

std::wstring quote_win_arg(const std::wstring &arg)
{
	if (arg.empty())
		return L"\"\"";
	bool need = false;
	for (wchar_t c : arg) {
		if (c == L' ' || c == L'\t' || c == L'"') {
			need = true;
			break;
		}
	}
	if (!need)
		return arg;
	std::wstring out = L"\"";
	size_t bs = 0;
	for (wchar_t c : arg) {
		if (c == L'\\') {
			++bs;
		} else if (c == L'"') {
			out.append(bs * 2 + 1, L'\\');
			out.push_back(L'"');
			bs = 0;
		} else {
			if (bs > 0) {
				out.append(bs, L'\\');
				bs = 0;
			}
			out.push_back(c);
		}
	}
	if (bs > 0)
		out.append(bs * 2, L'\\');
	out.push_back(L'"');
	return out;
}
#endif

fs::path path_from_utf8(const std::string &s)
{
#ifdef _WIN32
	return fs::path(utf8_to_wide(s));
#else
	return fs::path(s);
#endif
}

std::string path_to_utf8(const fs::path &p)
{
#ifdef _WIN32
	return wide_to_utf8(p.wstring());
#else
	return p.string();
#endif
}

bool file_exists_path(const fs::path &p)
{
	if (p.empty())
		return false;
	std::error_code ec;
	return fs::is_regular_file(p, ec);
}

#ifdef _WIN32
std::wstring query_reg_app_path(HKEY root, const wchar_t *exe_name)
{
	std::wstring subkey =
		std::wstring(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\") +
		exe_name;
	std::wstring val = query_reg_string(root, subkey.c_str(), nullptr);
	if (val.size() >= 2 && val.front() == L'"' && val.back() == L'"')
		val = val.substr(1, val.size() - 2);
	return file_exists_path(fs::path(val)) ? val : std::wstring();
}
#endif

std::string map_prog_id_to_browser_name(const std::string &prog_id)
{
	std::string low = to_lower_ascii(prog_id);
	if (low.find("firefox") != std::string::npos)
		return "Firefox";
	if (low.find("brave") != std::string::npos)
		return "Brave";
	if (low.find("chrome") != std::string::npos)
		return "Chrome";
	if (low.find("chromium") != std::string::npos)
		return "Chromium";
	if (low.find("msedge") != std::string::npos || low.find("edge") != std::string::npos)
		return "Edge";
	if (low.find("vivaldi") != std::string::npos)
		return "Vivaldi";
	if (low.find("opera") != std::string::npos)
		return "Opera";
	return {};
}

bool dir_has_firefox_cookies_db(const fs::path &profiles_dir)
{
	std::error_code ec;
	if (profiles_dir.empty() || !fs::is_directory(profiles_dir, ec))
		return false;
	for (const auto &entry : fs::directory_iterator(profiles_dir, ec)) {
		if (!entry.is_directory(ec))
			continue;
		fs::path db = entry.path() / "cookies.sqlite";
		if (fs::is_regular_file(db, ec) && fs::file_size(db, ec) > 0)
			return true;
	}
	return false;
}

bool has_firefox_cookies_db()
{
#ifdef _WIN32
	std::wstring appdata = get_env_w(L"APPDATA");
	if (appdata.empty())
		return false;
	return dir_has_firefox_cookies_db(fs::path(appdata) / L"Mozilla" / L"Firefox" / L"Profiles");
#elif defined(__APPLE__)
	const char *home = std::getenv("HOME");
	if (!home || !*home)
		return false;
	return dir_has_firefox_cookies_db(
		fs::path(home) / "Library" / "Application Support" / "Firefox" / "Profiles");
#else
	const char *home = std::getenv("HOME");
	if (!home || !*home)
		return false;
	fs::path h(home);
	return dir_has_firefox_cookies_db(h / ".mozilla" / "firefox") ||
	       dir_has_firefox_cookies_db(h / "snap" / "firefox" / "common" / ".mozilla" / "firefox") ||
	       dir_has_firefox_cookies_db(h / ".var" / "app" / "org.mozilla.firefox" / ".mozilla" / "firefox");
#endif
}

fs::path get_downloads_dir()
{
#ifdef _WIN32
	PWSTR raw = nullptr;
	if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &raw)) && raw) {
		fs::path p(raw);
		CoTaskMemFree(raw);
		return p;
	}
	std::wstring profile = get_env_w(L"USERPROFILE");
	if (!profile.empty())
		return fs::path(profile) / L"Downloads";
	return {};
#else
	const char *home = std::getenv("HOME");
	if (home && *home)
		return fs::path(home) / "Downloads";
	return {};
#endif
}

bool read_file_bytes(const fs::path &p, size_t max_bytes, std::string &out)
{
	out.clear();
	std::error_code ec;
	auto sz = fs::file_size(p, ec);
	if (ec || sz == 0 || sz > max_bytes)
		return false;
	std::ifstream ifs(p, std::ios::binary);
	if (!ifs)
		return false;
	out.resize(static_cast<size_t>(sz));
	ifs.read(out.data(), static_cast<std::streamsize>(sz));
	return ifs.good() || ifs.eof();
}

bool atomic_write_file(const fs::path &out_path, const std::string &data)
{
	std::error_code ec;
	fs::create_directories(out_path.parent_path(), ec);
	fs::path tmp_out = out_path;
	tmp_out += ".tmp";
	{
		std::ofstream ofs(tmp_out, std::ios::binary | std::ios::trunc);
		if (!ofs)
			return false;
		ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
		ofs.flush();
		if (!ofs.good()) {
			ofs.close();
			fs::remove(tmp_out, ec);
			return false;
		}
	}
#ifdef _WIN32
	if (!MoveFileExW(tmp_out.c_str(), out_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
		fs::remove(tmp_out, ec);
		return false;
	}
	return true;
#else
	fs::rename(tmp_out, out_path, ec);
	if (ec) {
		fs::remove(tmp_out, ec);
		return false;
	}
	return true;
#endif
}

uint16_t pick_free_loopback_port()
{
#ifdef _WIN32
	WSADATA wsa = {};
	bool wsa_ok = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
	uint16_t port = 0;
	if (wsa_ok) {
		SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (s != INVALID_SOCKET) {
			sockaddr_in addr = {};
			addr.sin_family = AF_INET;
			addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			addr.sin_port = 0;
			if (bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0) {
				int len = sizeof(addr);
				if (getsockname(s, reinterpret_cast<sockaddr *>(&addr), &len) == 0)
					port = ntohs(addr.sin_port);
			}
			closesocket(s);
		}
		WSACleanup();
	}
	return (port != 0) ? port : 53847;
#else
	uint16_t port = 0;
	int s = ::socket(AF_INET, SOCK_STREAM, 0);
	if (s >= 0) {
		sockaddr_in addr = {};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = 0;
		if (::bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0) {
			socklen_t len = sizeof(addr);
			if (::getsockname(s, reinterpret_cast<sockaddr *>(&addr), &len) == 0)
				port = ntohs(addr.sin_port);
		}
		::close(s);
	}
	return (port != 0) ? port : 53847;
#endif
}

#ifndef _WIN32
int connect_loopback_tcp(uint16_t port, int timeout_sec)
{
	int s = ::socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0)
		return -1;
	timeval tv = {};
	tv.tv_sec = timeout_sec;
	tv.tv_usec = 0;
	::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
	int one = 1;
	::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = htons(port);
	if (::connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
		::close(s);
		return -1;
	}
	return s;
}

bool send_all_fd(int s, const uint8_t *data, size_t len)
{
	size_t sent = 0;
	while (sent < len) {
		ssize_t n = ::send(s, data + sent, len - sent,
#ifdef MSG_NOSIGNAL
				   MSG_NOSIGNAL
#else
				   0
#endif
		);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (n == 0)
			return false;
		sent += static_cast<size_t>(n);
	}
	return true;
}

bool recv_exact_fd(int s, uint8_t *buf, size_t len)
{
	size_t got = 0;
	while (got < len) {
		ssize_t n = ::recv(s, buf + got, len - got, 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (n == 0)
			return false;
		got += static_cast<size_t>(n);
	}
	return true;
}
#endif

bool http_get_local(uint16_t port, const std::string &path_utf8, std::string &body_out)
{
	body_out.clear();
#ifdef _WIN32
	std::wstring path = utf8_to_wide(path_utf8);
	HINTERNET sess = WinHttpOpen(L"obs-ram-react/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
				     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!sess)
		return false;
	WinHttpSetTimeouts(sess, 2000, 2000, 3000, 3000);

	HINTERNET conn = WinHttpConnect(sess, L"127.0.0.1", port, 0);
	if (!conn) {
		WinHttpCloseHandle(sess);
		return false;
	}

	HINTERNET req = WinHttpOpenRequest(conn, L"GET", path.c_str(), nullptr,
					   WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
	if (!req) {
		WinHttpCloseHandle(conn);
		WinHttpCloseHandle(sess);
		return false;
	}

	bool ok = false;
	if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0,
			       0) &&
	    WinHttpReceiveResponse(req, nullptr)) {
		DWORD status = 0, sz = sizeof(status);
		WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
				    WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
				    WINHTTP_NO_HEADER_INDEX);
		if (status == 200) {
			char buf[8192];
			while (true) {
				DWORD avail = 0;
				if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0)
					break;
				DWORD to_read = static_cast<DWORD>(
					std::min<size_t>(avail, sizeof(buf)));
				DWORD rd = 0;
				if (!WinHttpReadData(req, buf, to_read, &rd) || rd == 0)
					break;
				body_out.append(buf, rd);
				if (body_out.size() > 4 * 1024 * 1024)
					break;
			}
			ok = !body_out.empty();
		}
	}

	WinHttpCloseHandle(req);
	WinHttpCloseHandle(conn);
	WinHttpCloseHandle(sess);
	return ok;
#else
	int s = connect_loopback_tcp(port, 3);
	if (s < 0)
		return false;
	std::string req = "GET " + path_utf8 + " HTTP/1.1\r\nHost: 127.0.0.1:" +
			  std::to_string(port) + "\r\nConnection: close\r\n\r\n";
	if (!send_all_fd(s, reinterpret_cast<const uint8_t *>(req.data()), req.size())) {
		::close(s);
		return false;
	}
	std::string raw;
	char buf[8192];
	while (raw.size() < 4 * 1024 * 1024) {
		ssize_t n = ::recv(s, buf, sizeof(buf), 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0)
			break;
		raw.append(buf, static_cast<size_t>(n));
	}
	::close(s);

	size_t hdr_end = raw.find("\r\n\r\n");
	if (hdr_end == std::string::npos)
		return false;
	std::string headers = raw.substr(0, hdr_end);
	if (headers.find(" 200 ") == std::string::npos)
		return false;
	std::string body = raw.substr(hdr_end + 4);

	if (to_lower_ascii(headers).find("transfer-encoding: chunked") != std::string::npos) {
		// Decode simple chunked HTTP body
		size_t pos = 0;
		while (pos < body.size()) {
			size_t crlf = body.find("\r\n", pos);
			if (crlf == std::string::npos)
				break;
			size_t chunk_len = 0;
			try {
				chunk_len = std::stoull(body.substr(pos, crlf - pos), nullptr, 16);
			} catch (...) {
				break;
			}
			pos = crlf + 2;
			if (chunk_len == 0 || pos + chunk_len > body.size())
				break;
			body_out.append(body.data() + pos, chunk_len);
			pos += chunk_len + 2;
		}
	} else {
		body_out = std::move(body);
	}
	return !body_out.empty();
#endif
}

std::string extract_ws_path(const std::string &ws_url)
{
	size_t scheme = ws_url.find("://");
	if (scheme == std::string::npos)
		return {};
	size_t slash = ws_url.find('/', scheme + 3);
	if (slash == std::string::npos)
		return "/";
	return ws_url.substr(slash);
}

bool cdp_call_local(uint16_t port, const std::string &ws_path_utf8, const std::string &json_req,
		    std::string &json_resp_out)
{
	json_resp_out.clear();
#ifdef _WIN32
	std::wstring ws_path = utf8_to_wide(ws_path_utf8);
	HINTERNET sess = WinHttpOpen(L"obs-ram-react/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
				     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!sess)
		return false;
	WinHttpSetTimeouts(sess, 2000, 2000, 5000, 5000);

	HINTERNET conn = WinHttpConnect(sess, L"127.0.0.1", port, 0);
	if (!conn) {
		WinHttpCloseHandle(sess);
		return false;
	}

	HINTERNET req = WinHttpOpenRequest(conn, L"GET", ws_path.c_str(), nullptr,
					   WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
	if (!req) {
		WinHttpCloseHandle(conn);
		WinHttpCloseHandle(sess);
		return false;
	}

	bool ok = false;
	if (WinHttpSetOption(req, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) &&
	    WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0,
			       0) &&
	    WinHttpReceiveResponse(req, nullptr)) {
		HINTERNET ws = WinHttpWebSocketCompleteUpgrade(req, 0);
		WinHttpCloseHandle(req);
		req = nullptr;

		if (ws) {
			DWORD sret = WinHttpWebSocketSend(
				ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
				const_cast<char *>(json_req.data()),
				static_cast<DWORD>(json_req.size()));
			if (sret == NO_ERROR) {
				std::vector<char> chunk(65536);
				while (true) {
					DWORD rd = 0;
					WINHTTP_WEB_SOCKET_BUFFER_TYPE btype =
						WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
					DWORD rret = WinHttpWebSocketReceive(
						ws, chunk.data(), static_cast<DWORD>(chunk.size()),
						&rd, &btype);
					if (rret != NO_ERROR)
						break;
					if (btype == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE)
						break;
					if (rd > 0)
						json_resp_out.append(chunk.data(), rd);
					if (btype == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
						ok = !json_resp_out.empty();
						break;
					}
					if (json_resp_out.size() > 8 * 1024 * 1024)
						break;
				}
			}
			WinHttpWebSocketClose(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
			WinHttpCloseHandle(ws);
		}
	}

	if (req)
		WinHttpCloseHandle(req);
	WinHttpCloseHandle(conn);
	WinHttpCloseHandle(sess);
	return ok;
#else
	int s = connect_loopback_tcp(port, 5);
	if (s < 0)
		return false;

	std::string upgrade =
		"GET " + ws_path_utf8 + " HTTP/1.1\r\n"
		"Host: 127.0.0.1:" + std::to_string(port) + "\r\n"
		"Upgrade: websocket\r\n"
		"Connection: Upgrade\r\n"
		"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
		"Sec-WebSocket-Version: 13\r\n\r\n";
	if (!send_all_fd(s, reinterpret_cast<const uint8_t *>(upgrade.data()), upgrade.size())) {
		::close(s);
		return false;
	}

	// Read HTTP 101 Switching Protocols header byte-by-byte to avoid consuming WebSocket frames
	std::string resp_hdr;
	char ch = 0;
	while (resp_hdr.size() < 8192) {
		ssize_t n = ::recv(s, &ch, 1, 0);
		if (n <= 0) {
			::close(s);
			return false;
		}
		resp_hdr.push_back(ch);
		if (resp_hdr.size() >= 4 &&
		    resp_hdr.compare(resp_hdr.size() - 4, 4, "\r\n\r\n") == 0)
			break;
	}
	if (resp_hdr.find(" 101 ") == std::string::npos) {
		::close(s);
		return false;
	}

	// Send RFC 6455 masked client text frame
	std::vector<uint8_t> frame;
	frame.reserve(json_req.size() + 14);
	frame.push_back(0x81); // FIN + text opcode
	uint64_t plen = json_req.size();
	if (plen < 126) {
		frame.push_back(static_cast<uint8_t>(0x80 | plen));
	} else if (plen <= 65535) {
		frame.push_back(0x80 | 126);
		frame.push_back(static_cast<uint8_t>((plen >> 8) & 0xFF));
		frame.push_back(static_cast<uint8_t>(plen & 0xFF));
	} else {
		frame.push_back(0x80 | 127);
		for (int shift = 56; shift >= 0; shift -= 8)
			frame.push_back(static_cast<uint8_t>((plen >> shift) & 0xFF));
	}
	std::random_device rd;
	uint8_t mask[4] = {
		static_cast<uint8_t>(rd()), static_cast<uint8_t>(rd()),
		static_cast<uint8_t>(rd()), static_cast<uint8_t>(rd()),
	};
	frame.insert(frame.end(), mask, mask + 4);
	for (size_t i = 0; i < json_req.size(); ++i)
		frame.push_back(static_cast<uint8_t>(json_req[i]) ^ mask[i & 3]);

	if (!send_all_fd(s, frame.data(), frame.size())) {
		::close(s);
		return false;
	}

	// Receive RFC 6455 frame(s) until a complete text message finishes
	bool ok = false;
	while (json_resp_out.size() < 8 * 1024 * 1024) {
		uint8_t h[2] = {};
		if (!recv_exact_fd(s, h, 2))
			break;
		bool fin = (h[0] & 0x80) != 0;
		uint8_t opcode = h[0] & 0x0F;
		bool masked = (h[1] & 0x80) != 0;
		uint64_t len = h[1] & 0x7F;
		if (len == 126) {
			uint8_t ext[2] = {};
			if (!recv_exact_fd(s, ext, 2))
				break;
			len = (static_cast<uint64_t>(ext[0]) << 8) | ext[1];
		} else if (len == 127) {
			uint8_t ext[8] = {};
			if (!recv_exact_fd(s, ext, 8))
				break;
			len = 0;
			for (int i = 0; i < 8; ++i)
				len = (len << 8) | ext[i];
		}
		if (len > 8 * 1024 * 1024)
			break;
		uint8_t rmask[4] = {};
		if (masked && !recv_exact_fd(s, rmask, 4))
			break;
		std::vector<uint8_t> payload(static_cast<size_t>(len));
		if (len > 0 && !recv_exact_fd(s, payload.data(), static_cast<size_t>(len)))
			break;
		if (masked) {
			for (size_t i = 0; i < payload.size(); ++i)
				payload[i] ^= rmask[i & 3];
		}
		if (opcode == 0x8) // close
			break;
		if (opcode == 0x9 || opcode == 0xA) // ping/pong
			continue;
		if (opcode == 0x1 || opcode == 0x0) {
			json_resp_out.append(reinterpret_cast<const char *>(payload.data()),
					     payload.size());
			if (fin) {
				ok = !json_resp_out.empty();
				break;
			}
		}
	}

	// Best-effort close frame
	uint8_t close_frame[6] = {0x88, 0x80, 0x12, 0x34, 0x56, 0x78};
	send_all_fd(s, close_frame, sizeof(close_frame));
	::close(s);
	return ok;
#endif
}

std::string json_str(json_t *obj, const char *key)
{
	if (!obj)
		return {};
	json_t *v = json_object_get(obj, key);
	if (v && json_is_string(v))
		return std::string(json_string_value(v));
	return {};
}

bool json_bool(json_t *obj, const char *key)
{
	if (!obj)
		return false;
	json_t *v = json_object_get(obj, key);
	return v && json_is_true(v);
}

double json_num(json_t *obj, const char *key)
{
	if (!obj)
		return 0.0;
	json_t *v = json_object_get(obj, key);
	if (v && json_is_number(v))
		return json_number_value(v);
	return 0.0;
}

bool is_youtube_or_google_domain(const std::string &domain)
{
	auto matches_domain = [&](const char *root) -> bool {
		size_t rlen = std::strlen(root);
		if (domain.size() == rlen)
			return stricmp_ascii(domain.c_str(), root) == 0;
		if (domain.size() > rlen && domain[domain.size() - rlen - 1] == '.')
			return stricmp_ascii(domain.c_str() + (domain.size() - rlen), root) == 0;
		return false;
	};
	return matches_domain("youtube.com") || matches_domain("google.com") ||
	       matches_domain("youtu.be") || matches_domain("googlevideo.com") ||
	       matches_domain("ytimg.com");
}

bool is_youtube_domain(const std::string &domain)
{
	constexpr size_t rlen = 11; // "youtube.com"
	if (domain.size() == rlen)
		return stricmp_ascii(domain.c_str(), "youtube.com") == 0;
	if (domain.size() > rlen && domain[domain.size() - rlen - 1] == '.')
		return stricmp_ascii(domain.c_str() + (domain.size() - rlen), "youtube.com") == 0;
	return false;
}

std::string sanitize_cookie_field(std::string s)
{
	s.erase(std::remove_if(s.begin(), s.end(),
			       [](unsigned char c) { return c == '\r' || c == '\n' || c == '\t'; }),
		s.end());
	return s;
}

struct ParsedCookies {
	int total_yt_google = 0;
	bool has_youtube_auth = false;
	std::string netscape_text;
};

ParsedCookies parse_cdp_cookies_to_netscape(const std::string &cdp_json)
{
	ParsedCookies out;
	json_error_t jerr = {};
	json_t *root = json_loads(cdp_json.c_str(), 0, &jerr);
	if (!root)
		return out;

	json_t *result = json_object_get(root, "result");
	json_t *cookies = result ? json_object_get(result, "cookies") : nullptr;
	if (!cookies || !json_is_array(cookies)) {
		json_decref(root);
		return out;
	}

	std::ostringstream oss;
	oss << "# Netscape HTTP Cookie File\n";
	oss << "# Generated by React Video Loader\n\n";

	bool has_sapisid = false;
	bool has_sid = false;
	bool has_login_info = false;

	size_t n = json_array_size(cookies);
	for (size_t i = 0; i < n; ++i) {
		json_t *c = json_array_get(cookies, i);
		if (!c || !json_is_object(c))
			continue;

		std::string domain = sanitize_cookie_field(json_str(c, "domain"));
		std::string name = sanitize_cookie_field(json_str(c, "name"));
		std::string value = sanitize_cookie_field(json_str(c, "value"));
		std::string path = sanitize_cookie_field(json_str(c, "path"));
		if (domain.empty() || name.empty())
			continue;
		if (!is_youtube_or_google_domain(domain))
			continue;
		if (path.empty())
			path = "/";

		bool include_sub = (!domain.empty() && domain.front() == '.');
		bool secure = json_bool(c, "secure");
		bool session = json_bool(c, "session");
		double exp_d = json_num(c, "expires");
		int64_t exp = (session || exp_d <= 0.0) ? 0 : static_cast<int64_t>(std::llround(exp_d));

		oss << domain << '\t'
		    << (include_sub ? "TRUE" : "FALSE") << '\t'
		    << path << '\t'
		    << (secure ? "TRUE" : "FALSE") << '\t'
		    << exp << '\t'
		    << name << '\t'
		    << value << '\n';
		++out.total_yt_google;

		if (is_youtube_domain(domain)) {
			if (name == "SAPISID" || name == "__Secure-3PAPISID" ||
			    name == "__Secure-1PAPISID")
				has_sapisid = true;
			if (name == "SID" || name == "__Secure-3PSID" || name == "__Secure-1PSID")
				has_sid = true;
			if (name == "LOGIN_INFO")
				has_login_info = true;
		}
	}

	json_decref(root);
	out.has_youtube_auth = has_sapisid && (has_sid || has_login_info);
	out.netscape_text = oss.str();
	return out;
}

bool check_youtube_tab_loaded(uint16_t port)
{
	std::string pages_json;
	if (!http_get_local(port, "/json", pages_json))
		return false;
	json_error_t jerr = {};
	json_t *arr = json_loads(pages_json.c_str(), 0, &jerr);
	if (!arr || !json_is_array(arr)) {
		if (arr)
			json_decref(arr);
		return false;
	}
	bool on_yt = false;
	size_t n = json_array_size(arr);
	for (size_t i = 0; i < n; ++i) {
		json_t *p = json_array_get(arr, i);
		if (!p || !json_is_object(p))
			continue;
		std::string type = json_str(p, "type");
		std::string url = json_str(p, "url");
		if (type == "page" &&
		    (url.rfind("https://www.youtube.com", 0) == 0 ||
		     url.rfind("https://m.youtube.com", 0) == 0 ||
		     url.rfind("https://youtube.com", 0) == 0)) {
			on_yt = true;
			break;
		}
	}
	json_decref(arr);
	return on_yt;
}

// Cross-platform RAII child process group wrapper
struct ManagedProcess {
#ifdef _WIN32
	HANDLE job = nullptr;
	HANDLE proc = nullptr;
#else
	pid_t pid = -1;
	bool exited = false;
	int exit_code = -1;
#endif

	~ManagedProcess() { kill_and_close(); }

	bool launch(const std::string &exe_utf8, const std::vector<std::string> &args_utf8,
		    bool hide_window, bool silence_stdio, std::string &err_out)
	{
		kill_and_close();
#ifdef _WIN32
		std::wstring w_exe = utf8_to_wide(exe_utf8);
		std::wstring cmd = quote_win_arg(w_exe);
		for (const auto &a : args_utf8) {
			cmd.push_back(L' ');
			cmd += quote_win_arg(utf8_to_wide(a));
		}
		std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
		cmd_buf.push_back(L'\0');

		job = CreateJobObjectW(nullptr, nullptr);
		if (job) {
			JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli = {};
			jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
			SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli,
						sizeof(jeli));
		}

		HANDLE nul_h = nullptr;
		STARTUPINFOW si = {};
		si.cb = sizeof(si);
		if (silence_stdio) {
			SECURITY_ATTRIBUTES sa = {};
			sa.nLength = sizeof(sa);
			sa.bInheritHandle = TRUE;
			nul_h = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
					    FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
					    FILE_ATTRIBUTE_NORMAL, nullptr);
			if (nul_h && nul_h != INVALID_HANDLE_VALUE) {
				si.dwFlags = STARTF_USESTDHANDLES;
				si.hStdInput = nul_h;
				si.hStdOutput = nul_h;
				si.hStdError = nul_h;
			}
		}

		PROCESS_INFORMATION pi = {};
		DWORD flags = CREATE_SUSPENDED | (hide_window ? CREATE_NO_WINDOW : 0);
		BOOL ok = CreateProcessW(w_exe.c_str(), cmd_buf.data(), nullptr, nullptr,
					 silence_stdio ? TRUE : FALSE, flags, nullptr, nullptr, &si,
					 &pi);
		if (nul_h && nul_h != INVALID_HANDLE_VALUE)
			CloseHandle(nul_h);
		if (!ok) {
			err_out = "Win32 error " + std::to_string(GetLastError());
			if (job) {
				CloseHandle(job);
				job = nullptr;
			}
			return false;
		}
		proc = pi.hProcess;
		if (job)
			AssignProcessToJobObject(job, proc);
		ResumeThread(pi.hThread);
		CloseHandle(pi.hThread);
		return true;
#else
		(void)hide_window;
		std::vector<std::string> argv_storage;
		argv_storage.reserve(1 + args_utf8.size());
		argv_storage.push_back(exe_utf8);
		for (const auto &a : args_utf8)
			argv_storage.push_back(a);
		std::vector<char *> argv_ptrs;
		argv_ptrs.reserve(argv_storage.size() + 1);
		for (auto &s : argv_storage)
			argv_ptrs.push_back(s.data());
		argv_ptrs.push_back(nullptr);

		pid_t cpid = ::fork();
		if (cpid < 0) {
			err_out = "fork() failed";
			return false;
		}
		if (cpid == 0) {
			::setpgid(0, 0);
			if (silence_stdio) {
				int devnull = ::open("/dev/null", O_RDWR);
				if (devnull >= 0) {
					::dup2(devnull, STDIN_FILENO);
					::dup2(devnull, STDOUT_FILENO);
					::dup2(devnull, STDERR_FILENO);
					if (devnull > STDERR_FILENO)
						::close(devnull);
				}
			}
			::execv(exe_utf8.c_str(), argv_ptrs.data());
			::_exit(127);
		}
		::setpgid(cpid, cpid);
		pid = cpid;
		exited = false;
		exit_code = -1;
		return true;
#endif
	}

	bool wait_ms(int ms)
	{
#ifdef _WIN32
		if (!proc)
			return true;
		return WaitForSingleObject(proc, static_cast<DWORD>(ms)) == WAIT_OBJECT_0;
#else
		if (pid <= 0 || exited)
			return true;
		auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
		while (true) {
			int st = 0;
			pid_t r = ::waitpid(pid, &st, WNOHANG);
			if (r == pid) {
				exited = true;
				exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
				return true;
			}
			if (r < 0 && errno != EINTR) {
				exited = true;
				return true;
			}
			if (ms <= 0 || std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
#endif
	}

	int get_exit_code()
	{
#ifdef _WIN32
		if (!proc)
			return -1;
		DWORD code = static_cast<DWORD>(-1);
		GetExitCodeProcess(proc, &code);
		return static_cast<int>(code);
#else
		return exit_code;
#endif
	}

	void kill_and_close()
	{
#ifdef _WIN32
		if (job) {
			TerminateJobObject(job, 0);
			CloseHandle(job);
			job = nullptr;
		} else if (proc) {
			TerminateProcess(proc, 0);
		}
		if (proc) {
			CloseHandle(proc);
			proc = nullptr;
		}
#else
		if (pid > 0) {
			if (!exited) {
				::kill(-pid, SIGKILL);
				int st = 0;
				while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {
				}
				exited = true;
			}
			pid = -1;
		}
#endif
	}
};

// Verify existing Firefox YouTube cookies using documented `yt-dlp --cookies-from-browser firefox`
bool probe_firefox_youtube_cookies(const std::string &yt_dlp_exe_utf8,
				   const std::atomic<bool> &cancel_flag,
				   int &cookie_count_out)
{
	cookie_count_out = 0;
	if (yt_dlp_exe_utf8.empty() || !has_firefox_cookies_db())
		return false;
	if (!file_exists_path(path_from_utf8(yt_dlp_exe_utf8)))
		return false;

	std::error_code ec;
	fs::path tmp_dir = fs::temp_directory_path(ec) / "obs-ram-react";
	fs::create_directories(tmp_dir, ec);
	auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
	fs::path tmp_cookies = tmp_dir / ("ff_probe_" + std::to_string(ts) + ".txt");

	std::vector<std::string> args = {
		"--no-warnings",
		"--no-playlist",
		"--socket-timeout",
		"8",
		"--cookies-from-browser",
		"firefox",
		"--cookies",
		path_to_utf8(tmp_cookies),
		"--simulate",
		"--",
		"https://www.youtube.com/watch?v=jNQXAC9IVRw",
	};

	ManagedProcess mp;
	std::string err;
	if (!mp.launch(yt_dlp_exe_utf8, args, true, true, err))
		return false;

	auto start = std::chrono::steady_clock::now();
	bool finished = false;
	while (!finished) {
		if (cancel_flag.load() ||
		    std::chrono::steady_clock::now() - start > std::chrono::seconds(12))
			break;
		if (mp.wait_ms(100))
			finished = true;
	}

	int code = finished ? mp.get_exit_code() : -1;
	mp.kill_and_close();

	bool valid = false;
	if (finished && code == 0 && fs::is_regular_file(tmp_cookies, ec)) {
		valid = AutoCookieHelper::validate_netscape_youtube_cookies(
			path_to_utf8(tmp_cookies), &cookie_count_out);
	}
	fs::remove(tmp_cookies, ec);
	return valid;
}

std::string find_chromium_browser_impl(const std::string &preferred_name,
				       std::string *friendly_name_out)
{
#ifdef _WIN32
	struct Candidate {
		const char *friendly;
		const wchar_t *exe_name;
		std::vector<std::wstring> rel_paths;
	};

	const std::wstring pf = get_env_w(L"ProgramFiles");
	const std::wstring pf86 = get_env_w(L"ProgramFiles(x86)");
	const std::wstring local = get_env_w(L"LOCALAPPDATA");

	std::vector<Candidate> candidates = {
		{"Brave",
		 L"brave.exe",
		 {pf + L"\\BraveSoftware\\Brave-Browser\\Application\\brave.exe",
		  pf86 + L"\\BraveSoftware\\Brave-Browser\\Application\\brave.exe",
		  local + L"\\BraveSoftware\\Brave-Browser\\Application\\brave.exe"}},
		{"Chrome",
		 L"chrome.exe",
		 {pf + L"\\Google\\Chrome\\Application\\chrome.exe",
		  pf86 + L"\\Google\\Chrome\\Application\\chrome.exe",
		  local + L"\\Google\\Chrome\\Application\\chrome.exe"}},
		{"Edge",
		 L"msedge.exe",
		 {pf86 + L"\\Microsoft\\Edge\\Application\\msedge.exe",
		  pf + L"\\Microsoft\\Edge\\Application\\msedge.exe",
		  local + L"\\Microsoft\\Edge\\Application\\msedge.exe"}},
		{"Vivaldi",
		 L"vivaldi.exe",
		 {local + L"\\Vivaldi\\Application\\vivaldi.exe",
		  pf + L"\\Vivaldi\\Application\\vivaldi.exe"}},
		{"Opera",
		 L"opera.exe",
		 {local + L"\\Programs\\Opera\\opera.exe",
		  local + L"\\Programs\\Opera GX\\opera.exe"}},
	};

	if (!preferred_name.empty()) {
		auto it = std::find_if(candidates.begin(), candidates.end(), [&](const Candidate &c) {
			return stricmp_ascii(c.friendly, preferred_name.c_str()) == 0;
		});
		if (it != candidates.end() && it != candidates.begin())
			std::rotate(candidates.begin(), it, it + 1);
	}

	for (const auto &c : candidates) {
		for (const auto &p : c.rel_paths) {
			if (file_exists_path(fs::path(p))) {
				if (friendly_name_out)
					*friendly_name_out = c.friendly;
				return wide_to_utf8(p);
			}
		}
		std::wstring reg_p = query_reg_app_path(HKEY_CURRENT_USER, c.exe_name);
		if (reg_p.empty())
			reg_p = query_reg_app_path(HKEY_LOCAL_MACHINE, c.exe_name);
		if (!reg_p.empty()) {
			if (friendly_name_out)
				*friendly_name_out = c.friendly;
			return wide_to_utf8(reg_p);
		}
	}
	return {};
#elif defined(__APPLE__)
	struct Candidate {
		const char *friendly;
		std::vector<std::string> paths;
	};
	std::vector<Candidate> candidates = {
		{"Brave", {"/Applications/Brave Browser.app/Contents/MacOS/Brave Browser"}},
		{"Chrome", {"/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"}},
		{"Edge", {"/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge"}},
		{"Vivaldi", {"/Applications/Vivaldi.app/Contents/MacOS/Vivaldi"}},
		{"Opera", {"/Applications/Opera.app/Contents/MacOS/Opera"}},
		{"Chromium", {"/Applications/Chromium.app/Contents/MacOS/Chromium"}},
	};
	if (!preferred_name.empty()) {
		auto it = std::find_if(candidates.begin(), candidates.end(), [&](const Candidate &c) {
			return stricmp_ascii(c.friendly, preferred_name.c_str()) == 0;
		});
		if (it != candidates.end() && it != candidates.begin())
			std::rotate(candidates.begin(), it, it + 1);
	}
	for (const auto &c : candidates) {
		for (const auto &p : c.paths) {
			if (::access(p.c_str(), X_OK) == 0 && file_exists_path(fs::path(p))) {
				if (friendly_name_out)
					*friendly_name_out = c.friendly;
				return p;
			}
		}
	}
	return {};
#else
	struct Candidate {
		const char *friendly;
		std::vector<std::string> bins;
	};
	std::vector<Candidate> candidates = {
		{"Brave", {"brave-browser", "brave-browser-stable", "brave"}},
		{"Chrome", {"google-chrome", "google-chrome-stable"}},
		{"Chromium", {"chromium", "chromium-browser"}},
		{"Edge", {"microsoft-edge", "microsoft-edge-stable"}},
		{"Vivaldi", {"vivaldi", "vivaldi-stable"}},
		{"Opera", {"opera"}},
	};
	if (!preferred_name.empty()) {
		auto it = std::find_if(candidates.begin(), candidates.end(), [&](const Candidate &c) {
			return stricmp_ascii(c.friendly, preferred_name.c_str()) == 0;
		});
		if (it != candidates.end() && it != candidates.begin())
			std::rotate(candidates.begin(), it, it + 1);
	}
	std::vector<std::string> search_dirs = {"/usr/bin", "/usr/local/bin", "/snap/bin"};
	if (const char *env_path = std::getenv("PATH")) {
		std::istringstream iss(env_path);
		std::string item;
		while (std::getline(iss, item, ':')) {
			if (!item.empty())
				search_dirs.push_back(item);
		}
	}
	for (const auto &c : candidates) {
		for (const auto &b : c.bins) {
			for (const auto &d : search_dirs) {
				fs::path cand = fs::path(d) / b;
				if (::access(cand.c_str(), X_OK) == 0 && file_exists_path(cand)) {
					if (friendly_name_out)
						*friendly_name_out = c.friendly;
					return cand.string();
				}
			}
		}
	}
	return {};
#endif
}

} // namespace

DetectedBrowserInfo AutoCookieHelper::detect_user_browsers()
{
	DetectedBrowserInfo info;
#ifdef _WIN32
	std::wstring prog_w = query_reg_string(
		HKEY_CURRENT_USER,
		L"Software\\Microsoft\\Windows\\Shell\\Associations\\UrlAssociations\\https\\UserChoice",
		L"ProgId");
	info.default_prog_id = wide_to_utf8(prog_w);
	info.default_browser_name = map_prog_id_to_browser_name(info.default_prog_id);
#elif defined(__linux__)
	if (const char *env_b = std::getenv("BROWSER"); env_b && *env_b) {
		info.default_prog_id = env_b;
		info.default_browser_name = map_prog_id_to_browser_name(info.default_prog_id);
	}
	if (info.default_browser_name.empty()) {
		if (const char *home = std::getenv("HOME"); home && *home) {
			std::ifstream ifs(fs::path(home) / ".config" / "mimeapps.list");
			std::string line;
			while (std::getline(ifs, line)) {
				if (line.rfind("x-scheme-handler/https=", 0) == 0) {
					info.default_prog_id = line.substr(23);
					info.default_browser_name =
						map_prog_id_to_browser_name(info.default_prog_id);
					break;
				}
			}
		}
	}
#endif
	info.has_firefox_profile = has_firefox_cookies_db();
	info.chromium_exe_utf8 =
		find_chromium_browser_impl(info.default_browser_name, &info.chromium_name);
	return info;
}

std::string AutoCookieHelper::find_chromium_browser(std::string *friendly_name_out)
{
	DetectedBrowserInfo info = detect_user_browsers();
	if (friendly_name_out)
		*friendly_name_out = info.chromium_name;
	return info.chromium_exe_utf8;
}

bool AutoCookieHelper::validate_netscape_youtube_cookies(const std::string &file_utf8,
							 int *cookie_count_out)
{
	if (cookie_count_out)
		*cookie_count_out = 0;
	if (file_utf8.empty())
		return false;

	std::string content;
	if (!read_file_bytes(path_from_utf8(file_utf8), 5 * 1024 * 1024, content))
		return false;

	const int64_t now_epoch = static_cast<int64_t>(std::time(nullptr));
	int count = 0;
	bool has_sapisid = false;
	bool has_sid_or_login = false;

	std::istringstream iss(content);
	std::string line;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (line.empty())
			continue;
		if (line.rfind("#HttpOnly_", 0) == 0) {
			line = line.substr(10);
		} else if (line.front() == '#') {
			continue;
		}

		std::string cols[7];
		size_t start = 0;
		int col = 0;
		while (col < 6) {
			size_t tab = line.find('\t', start);
			if (tab == std::string::npos)
				break;
			cols[col++] = line.substr(start, tab - start);
			start = tab + 1;
		}
		if (col < 6)
			continue;
		cols[6] = line.substr(start);

		const std::string &domain = cols[0];
		const std::string &exp_s = cols[4];
		const std::string &name = cols[5];
		const std::string &val = cols[6];
		if (domain.empty() || name.empty() || val.empty())
			continue;
		if (!is_youtube_or_google_domain(domain))
			continue;

		int64_t exp = 0;
		try {
			exp = std::stoll(exp_s);
		} catch (...) {
			continue;
		}
		if (exp > 0 && exp < now_epoch)
			continue;

		++count;
		if (is_youtube_domain(domain)) {
			if (name == "SAPISID" || name == "__Secure-3PAPISID" ||
			    name == "__Secure-1PAPISID")
				has_sapisid = true;
			if (name == "SID" || name == "__Secure-3PSID" ||
			    name == "__Secure-1PSID" || name == "LOGIN_INFO")
				has_sid_or_login = true;
		}
	}

	if (cookie_count_out)
		*cookie_count_out = count;
	return has_sapisid && has_sid_or_login && count > 0;
}

std::string AutoCookieHelper::find_youtube_cookies_in_downloads(
	const std::string &existing_cookies_utf8,
	int *cookie_count_out)
{
	if (cookie_count_out)
		*cookie_count_out = 0;

	fs::path dl_dir = get_downloads_dir();
	std::error_code ec;
	if (dl_dir.empty() || !fs::is_directory(dl_dir, ec))
		return {};

	std::string existing_bytes;
	if (!existing_cookies_utf8.empty())
		read_file_bytes(path_from_utf8(existing_cookies_utf8), 5 * 1024 * 1024,
				existing_bytes);

	struct Candidate {
		fs::path path;
		fs::file_time_type mtime;
	};
	std::vector<Candidate> candidates;
	const auto now_ft = fs::file_time_type::clock::now();

	for (const auto &entry : fs::directory_iterator(dl_dir, ec)) {
		if (!entry.is_regular_file(ec))
			continue;
		std::string fname = to_lower_ascii(path_to_utf8(entry.path().filename()));
		if (fname.size() < 5 || fname.rfind(".txt") != fname.size() - 4)
			continue;
		if (fname.find("cookie") == std::string::npos)
			continue;
		auto fsize = entry.file_size(ec);
		if (ec || fsize < 64 || fsize > 5 * 1024 * 1024)
			continue;
		auto mtime = entry.last_write_time(ec);
		if (ec)
			continue;
		if (now_ft > mtime && (now_ft - mtime) > std::chrono::hours(24 * 30))
			continue;
		candidates.push_back({entry.path(), mtime});
	}

	std::sort(candidates.begin(), candidates.end(),
		  [](const Candidate &a, const Candidate &b) { return a.mtime > b.mtime; });

	for (const auto &c : candidates) {
		std::string utf8_p = path_to_utf8(c.path);
		int cnt = 0;
		if (!validate_netscape_youtube_cookies(utf8_p, &cnt))
			continue;
		if (!existing_bytes.empty()) {
			std::string cand_bytes;
			if (read_file_bytes(c.path, 5 * 1024 * 1024, cand_bytes) &&
			    cand_bytes == existing_bytes) {
				continue;
			}
		}
		if (cookie_count_out)
			*cookie_count_out = cnt;
		return utf8_p;
	}
	return {};
}

AutoCookieResult AutoCookieHelper::run_smart_youtube_cookie_setup(
	const std::string &yt_dlp_exe_utf8,
	const std::string &profile_dir_utf8,
	const std::string &output_cookies_utf8,
	const std::atomic<bool> &cancel_flag,
	const std::atomic<bool> &force_save_now,
	const std::function<void(const std::string &status)> &status_cb,
	const std::function<void(const std::string &browser_name)> &on_browser_fallback_cb)
{
	AutoCookieResult res;
	auto notify = [&](const std::string &s) {
		if (status_cb)
			status_cb(s);
	};

	DetectedBrowserInfo detected = detect_user_browsers();
	ram_log(LOG_INFO,
		"Auto-cookie detect: default='%s' (ProgId='%s'), firefox_profile=%s, chromium='%s'",
		detected.default_browser_name.c_str(), detected.default_prog_id.c_str(),
		detected.has_firefox_profile ? "yes" : "no", detected.chromium_name.c_str());

	// Stage 1: Silent existing Firefox cookies
	if (detected.has_firefox_profile && !yt_dlp_exe_utf8.empty()) {
		notify("Checking Firefox cookies...");
		int ff_count = 0;
		if (probe_firefox_youtube_cookies(yt_dlp_exe_utf8, cancel_flag, ff_count)) {
			res.ok = true;
			res.source = AutoCookieSource::FirefoxBrowser;
			res.cookies_browser = "firefox";
			res.cookie_count = ff_count;
			res.browser_used = "Firefox";
			ram_log(LOG_INFO, "Auto-cookie Stage 1 succeeded: live Firefox cookies (%d)",
				ff_count);
			return res;
		}
		if (cancel_flag.load()) {
			res.cancelled = true;
			res.error = "Cancelled";
			return res;
		}
	}

	// Stage 2: Silent auto-import from Downloads folder
	notify("Checking Downloads folder...");
	int dl_count = 0;
	std::string dl_file = find_youtube_cookies_in_downloads(output_cookies_utf8, &dl_count);
	if (!dl_file.empty()) {
		std::string dl_bytes;
		fs::path dl_path = path_from_utf8(dl_file);
		fs::path out_path = path_from_utf8(output_cookies_utf8);
		if (read_file_bytes(dl_path, 5 * 1024 * 1024, dl_bytes) &&
		    atomic_write_file(out_path, dl_bytes)) {
			res.ok = true;
			res.source = AutoCookieSource::DownloadsImport;
			res.cookies_file_utf8 = output_cookies_utf8;
			res.cookie_count = dl_count;
			res.browser_used = "Downloads (" + path_to_utf8(dl_path.filename()) + ")";
			ram_log(LOG_INFO,
				"Auto-cookie Stage 2 succeeded: imported %d cookies from '%s'",
				dl_count, dl_file.c_str());
			return res;
		}
	}

	if (cancel_flag.load()) {
		res.cancelled = true;
		res.error = "Cancelled";
		return res;
	}

	// Stage 3: Normal full-sized Chromium browser sign-in via loopback CDP
	if (detected.chromium_exe_utf8.empty()) {
		res.error =
			"No supported browser (Brave, Chrome, Edge, Vivaldi, Opera, or Chromium) was found.";
		return res;
	}

	const std::string &browser_name = detected.chromium_name;
	const std::string &browser_exe = detected.chromium_exe_utf8;
	res.browser_used = browser_name;

	if (on_browser_fallback_cb)
		on_browser_fallback_cb(browser_name);

	std::error_code ec;
	fs::path profile_path = path_from_utf8(profile_dir_utf8);
	fs::path out_path = path_from_utf8(output_cookies_utf8);
	fs::create_directories(profile_path, ec);
	fs::create_directories(out_path.parent_path(), ec);

	uint16_t port = pick_free_loopback_port();
	std::vector<std::string> args = {
		"--user-data-dir=" + path_to_utf8(profile_path),
		"--remote-debugging-port=" + std::to_string(port),
		"--no-first-run",
		"--no-default-browser-check",
		"--new-window",
		"--window-size=1100,820",
		"https://accounts.google.com/ServiceLogin?service=youtube&continue=https%3A%2F%2Fwww.youtube.com%2F",
	};

	notify("Opening " + browser_name + "...");

	ManagedProcess proc;
	std::string launch_err;
	if (!proc.launch(browser_exe, args, false, false, launch_err)) {
		res.error = "Failed to launch " + browser_name + " (" + launch_err + ")";
		return res;
	}

	auto cleanup_browser = [&](const std::string &ws_path) {
		if (!ws_path.empty()) {
			std::string dummy;
			cdp_call_local(port, ws_path, R"({"id":99,"method":"Browser.close"})", dummy);
			proc.wait_ms(2500);
		}
		proc.kill_and_close();
	};

	std::string browser_ws_path;
	auto start = std::chrono::steady_clock::now();
	while (browser_ws_path.empty()) {
		if (cancel_flag.load()) {
			cleanup_browser("");
			res.cancelled = true;
			res.error = "Cancelled";
			return res;
		}
		std::string ver_json;
		if (http_get_local(port, "/json/version", ver_json)) {
			json_error_t jerr = {};
			if (json_t *vroot = json_loads(ver_json.c_str(), 0, &jerr)) {
				browser_ws_path = extract_ws_path(json_str(vroot, "webSocketDebuggerUrl"));
				json_decref(vroot);
			}
			if (!browser_ws_path.empty())
				break;
		}
		if (proc.wait_ms(150)) {
			cleanup_browser("");
			res.error = browser_name + " closed before sign-in window could connect.";
			return res;
		}
		if (std::chrono::steady_clock::now() - start > std::chrono::seconds(15)) {
			cleanup_browser("");
			res.error = "Timed out waiting for " + browser_name + " sign-in window.";
			return res;
		}
	}

	notify("Waiting for YouTube sign-in in " + browser_name + "...");

	ParsedCookies captured;
	bool ready_to_save = false;
	bool warned_empty_force = false;
	int consecutive_unreachable = 0;

	while (true) {
		if (cancel_flag.load()) {
			cleanup_browser(browser_ws_path);
			res.cancelled = true;
			res.error = "Cancelled";
			return res;
		}

		bool force = force_save_now.load();
		bool on_yt = check_youtube_tab_loaded(port);

		std::string cdp_resp;
		if (cdp_call_local(port, browser_ws_path, R"({"id":1,"method":"Storage.getCookies"})",
				   cdp_resp)) {
			consecutive_unreachable = 0;
			captured = parse_cdp_cookies_to_netscape(cdp_resp);
			if (force) {
				if (captured.total_yt_google > 0) {
					ready_to_save = true;
					break;
				}
				if (!warned_empty_force) {
					warned_empty_force = true;
					notify("No YouTube cookies found yet — finish signing in first.");
				}
			}
			if (on_yt && captured.has_youtube_auth) {
				notify("Signed in! Saving YouTube cookies...");
				for (int w = 0; w < 15 && !cancel_flag.load(); ++w)
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
				if (cancel_flag.load()) {
					cleanup_browser(browser_ws_path);
					res.cancelled = true;
					res.error = "Cancelled";
					return res;
				}
				std::string cdp_resp2;
				if (cdp_call_local(port, browser_ws_path,
						   R"({"id":2,"method":"Storage.getCookies"})",
						   cdp_resp2)) {
					ParsedCookies c2 = parse_cdp_cookies_to_netscape(cdp_resp2);
					if (c2.total_yt_google >= captured.total_yt_google)
						captured = std::move(c2);
				}
				ready_to_save = true;
				break;
			}
		} else {
			++consecutive_unreachable;
			if (proc.wait_ms(0) || consecutive_unreachable >= 3) {
				cleanup_browser("");
				if (captured.has_youtube_auth && captured.total_yt_google > 0) {
					ready_to_save = true;
					break;
				}
				res.error = "Sign-in window was closed before YouTube login finished.";
				return res;
			}
		}

		for (int i = 0; i < 8; ++i) {
			if (cancel_flag.load() || (!warned_empty_force && force_save_now.load()))
				break;
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
	}

	cleanup_browser(browser_ws_path);

	if (!ready_to_save || captured.total_yt_google <= 0) {
		res.error = "No YouTube cookies were captured. Make sure you are signed into YouTube.";
		return res;
	}

	if (!atomic_write_file(out_path, captured.netscape_text)) {
		res.error = "Failed saving YouTube cookies file.";
		return res;
	}

	res.ok = true;
	res.source = AutoCookieSource::BrowserSignIn;
	res.cookies_file_utf8 = output_cookies_utf8;
	res.cookie_count = captured.total_yt_google;
	ram_log(LOG_INFO, "Auto-cookie Stage 3 succeeded: saved %d cookies via %s to '%s'",
		res.cookie_count, browser_name.c_str(), output_cookies_utf8.c_str());
	return res;
}

bool AutoCookieHelper::self_test_cdp_headless(std::string &detail_out)
{
	DetectedBrowserInfo detected = detect_user_browsers();
	if (detected.chromium_exe_utf8.empty()) {
		detail_out = "No Chromium browser detected";
		return false;
	}

	std::error_code ec;
	auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
	fs::path tmp_prof = fs::temp_directory_path(ec) /
			    ("obs-ram-react-cdp-test-" + std::to_string(ts));
	fs::remove_all(tmp_prof, ec);
	fs::create_directories(tmp_prof, ec);

	uint16_t port = pick_free_loopback_port();
	std::vector<std::string> args = {
		"--headless=new",
		"--disable-gpu",
		"--user-data-dir=" + path_to_utf8(tmp_prof),
		"--remote-debugging-port=" + std::to_string(port),
		"--no-first-run",
		"--no-default-browser-check",
		"about:blank",
	};

	ManagedProcess proc;
	std::string err;
	if (!proc.launch(detected.chromium_exe_utf8, args, true, true, err)) {
		fs::remove_all(tmp_prof, ec);
		detail_out = "Launch failed: " + err;
		return false;
	}

	auto cleanup = [&](const std::string &ws_path) {
		if (!ws_path.empty()) {
			std::string dummy;
			cdp_call_local(port, ws_path, R"({"id":99,"method":"Browser.close"})", dummy);
			proc.wait_ms(2000);
		}
		proc.kill_and_close();
		fs::remove_all(tmp_prof, ec);
	};

	std::string ws_path;
	auto t0 = std::chrono::steady_clock::now();
	while (ws_path.empty() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10)) {
		std::string ver_json;
		if (http_get_local(port, "/json/version", ver_json)) {
			json_error_t jerr = {};
			if (json_t *vroot = json_loads(ver_json.c_str(), 0, &jerr)) {
				ws_path = extract_ws_path(json_str(vroot, "webSocketDebuggerUrl"));
				json_decref(vroot);
			}
			if (!ws_path.empty())
				break;
		}
		if (proc.wait_ms(100))
			break;
	}

	if (ws_path.empty()) {
		cleanup("");
		detail_out = "Failed to fetch /json/version webSocketDebuggerUrl";
		return false;
	}

	std::string pages_json;
	bool got_pages = http_get_local(port, "/json", pages_json);

	std::string cdp_resp;
	bool got_cookies =
		cdp_call_local(port, ws_path, R"({"id":1,"method":"Storage.getCookies"})", cdp_resp);

	cleanup(ws_path);

	if (!got_pages) {
		detail_out = "GET /json failed";
		return false;
	}
	if (!got_cookies) {
		detail_out = "CDP WebSocket Storage.getCookies failed";
		return false;
	}
	if (cdp_resp.find("\"cookies\"") == std::string::npos) {
		detail_out = "Unexpected CDP response: " + cdp_resp.substr(0, 120);
		return false;
	}
	detail_out = "OK (" + detected.chromium_name + " CDP WebSocket + Storage.getCookies verified)";
	return true;
}

} // namespace ramreact
