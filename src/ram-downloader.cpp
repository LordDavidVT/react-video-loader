#include "ram-downloader.hpp"
#include "ram-precomputer.hpp"
#include "ram-remuxer.hpp"
#include "plugin-support.h"

#include <jansson.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace ramreact {
namespace {

constexpr size_t kMaxStderrKeepBytes = 16 * 1024;
constexpr size_t kMaxInitialReserveBytes = 512ULL * 1024ULL * 1024ULL; // Avoid huge speculative alloc on bad estimates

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

bool file_exists_utf8(const std::string &path)
{
	if (path.empty())
		return false;
	std::error_code ec;
	return fs::is_regular_file(path_from_utf8(path), ec);
}

std::string search_in_path(const std::string &exe_name)
{
#ifdef _WIN32
	std::wstring wname = utf8_to_wide(exe_name);
	wchar_t buf[MAX_PATH * 4] = {};
	DWORD n = SearchPathW(nullptr, wname.c_str(), nullptr,
			      static_cast<DWORD>(std::size(buf)), buf, nullptr);
	if (n > 0 && n < std::size(buf))
		return wide_to_utf8(std::wstring(buf, n));
	return {};
#else
	std::vector<std::string> dirs;
	if (const char *env_path = std::getenv("PATH")) {
		std::istringstream iss(env_path);
		std::string item;
		while (std::getline(iss, item, ':')) {
			if (!item.empty())
				dirs.push_back(item);
		}
	}
#ifdef __APPLE__
	// macOS GUI apps launch with a minimal PATH; also check Homebrew & standard user bins
	dirs.push_back("/opt/homebrew/bin");
	dirs.push_back("/usr/local/bin");
#endif
	dirs.push_back("/usr/bin");
	if (const char *home = std::getenv("HOME")) {
		dirs.push_back(std::string(home) + "/.local/bin");
		dirs.push_back(std::string(home) + "/.deno/bin");
	}
	for (const auto &d : dirs) {
		fs::path cand = fs::path(d) / exe_name;
		if (access(cand.c_str(), X_OK) == 0) {
			std::error_code ec;
			if (fs::is_regular_file(cand, ec))
				return cand.string();
		}
	}
	return {};
#endif
}

#ifdef _WIN32
// Quote an argument according to Windows CreateProcessW / CommandLineToArgvW rules
std::wstring quote_win_arg(const std::wstring &arg)
{
	if (arg.empty())
		return L"\"\"";
	bool needs_quotes = false;
	for (wchar_t c : arg) {
		if (c == L' ' || c == L'\t' || c == L'"' || c == L'\n' || c == L'\v') {
			needs_quotes = true;
			break;
		}
	}
	if (!needs_quotes)
		return arg;

	std::wstring out = L"\"";
	size_t backslashes = 0;
	for (wchar_t c : arg) {
		if (c == L'\\') {
			++backslashes;
		} else if (c == L'"') {
			out.append(backslashes * 2 + 1, L'\\');
			out.push_back(L'"');
			backslashes = 0;
		} else {
			if (backslashes > 0) {
				out.append(backslashes, L'\\');
				backslashes = 0;
			}
			out.push_back(c);
		}
	}
	if (backslashes > 0)
		out.append(backslashes * 2, L'\\');
	out.push_back(L'"');
	return out;
}

std::wstring build_cmd_line(const std::wstring &exe, const std::vector<std::wstring> &args)
{
	std::wstring cmd = quote_win_arg(exe);
	for (const auto &a : args) {
		cmd.push_back(L' ');
		cmd += quote_win_arg(a);
	}
	return cmd;
}

// Build a Windows Unicode environment block with extra_path_dirs prepended to PATH
// and UTF-8 forced for Python/yt-dlp so stderr/stdout never emits CP1252 mojibake.
std::vector<wchar_t> build_env_with_extra_path(const std::vector<std::wstring> &extra_dirs)
{
	std::wstring extra_prefix;
	for (const auto &d : extra_dirs) {
		if (!d.empty()) {
			if (!extra_prefix.empty())
				extra_prefix.push_back(L';');
			extra_prefix += d;
		}
	}

	LPWCH raw_env = GetEnvironmentStringsW();
	if (!raw_env)
		return {};

	std::vector<std::wstring> entries;
	bool found_path = false;
	bool found_pyutf8 = false;
	bool found_pyio = false;
	const wchar_t *p = raw_env;
	while (*p) {
		std::wstring entry(p);
		p += entry.size() + 1;
		if (!extra_prefix.empty() && entry.size() >= 5 &&
		    _wcsnicmp(entry.c_str(), L"PATH=", 5) == 0) {
			entry = L"PATH=" + extra_prefix + L";" + entry.substr(5);
			found_path = true;
		} else if (entry.size() >= 11 &&
			   _wcsnicmp(entry.c_str(), L"PYTHONUTF8=", 11) == 0) {
			entry = L"PYTHONUTF8=1";
			found_pyutf8 = true;
		} else if (entry.size() >= 17 &&
			   _wcsnicmp(entry.c_str(), L"PYTHONIOENCODING=", 17) == 0) {
			entry = L"PYTHONIOENCODING=utf-8";
			found_pyio = true;
		}
		entries.push_back(std::move(entry));
	}
	FreeEnvironmentStringsW(raw_env);

	if (!found_path && !extra_prefix.empty())
		entries.push_back(L"PATH=" + extra_prefix);
	if (!found_pyutf8)
		entries.push_back(L"PYTHONUTF8=1");
	if (!found_pyio)
		entries.push_back(L"PYTHONIOENCODING=utf-8");

	std::vector<wchar_t> block;
	for (const auto &e : entries) {
		block.insert(block.end(), e.begin(), e.end());
		block.push_back(L'\0');
	}
	block.push_back(L'\0');
	return block;
}
#endif

struct ProcessResult {
	int exit_code = -1;
	bool cancelled = false;
	bool ram_limit_exceeded = false;
	bool disk_write_error = false;
	size_t stdout_byte_count = 0;
	std::vector<uint8_t> stdout_bytes;
	std::string stderr_text;
	std::string last_error_line;
};

uint64_t current_pid()
{
#ifdef _WIN32
	return static_cast<uint64_t>(GetCurrentProcessId());
#else
	return static_cast<uint64_t>(getpid());
#endif
}

std::filesystem::path get_temp_storage_dir()
{
	std::error_code ec;
	fs::path p = fs::temp_directory_path(ec) / "obs-ram-react";
	fs::create_directories(p, ec);
	return p;
}

bool is_process_alive(uint64_t pid)
{
	if (pid == 0)
		return false;
	if (pid == current_pid())
		return true;
#ifdef _WIN32
	HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
	if (!h) {
		// Access denied still means a live privileged process owns that PID
		return GetLastError() == ERROR_ACCESS_DENIED;
	}
	DWORD code = 0;
	bool alive = (GetExitCodeProcess(h, &code) != 0) && (code == STILL_ACTIVE);
	CloseHandle(h);
	return alive;
#else
	if (kill(static_cast<pid_t>(pid), 0) == 0)
		return true;
	return errno == EPERM;
#endif
}

// Parse PID from names like "vid_p12345_..." or "work_p12345_..."
bool extract_pid_from_temp_name(const std::string &fname, uint64_t &pid_out)
{
	size_t start = std::string::npos;
	if (fname.rfind("vid_p", 0) == 0)
		start = 5;
	else if (fname.rfind("work_p", 0) == 0)
		start = 6;
	else
		return false;

	size_t end = start;
	while (end < fname.size() && fname[end] >= '0' && fname[end] <= '9')
		++end;
	if (end == start || end >= fname.size() || fname[end] != '_')
		return false;
	try {
		pid_out = std::stoull(fname.substr(start, end - start));
		return true;
	} catch (...) {
		return false;
	}
}

std::string make_temp_file_utf8(const std::string &suffix)
{
	static std::atomic<uint64_t> counter{1};
	auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
			      std::chrono::system_clock::now().time_since_epoch())
			      .count();
	uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
	std::string name = "vid_p" + std::to_string(current_pid()) + "_" + std::to_string(now_ms) +
			   "_" + std::to_string(seq) + suffix;
	fs::path p = get_temp_storage_dir() / path_from_utf8(name);
	return path_to_utf8(p);
}

fs::path make_isolated_work_dir()
{
	static std::atomic<uint64_t> work_seq{1};
	uint64_t seq = work_seq.fetch_add(1, std::memory_order_relaxed);
	fs::path dir = get_temp_storage_dir() /
		       ("work_p" + std::to_string(current_pid()) + "_" + std::to_string(seq));
	std::error_code ec;
	fs::create_directories(dir, ec);
	return ec ? get_temp_storage_dir() : dir;
}

void remove_file_quiet(const std::string &utf8_path)
{
	if (utf8_path.empty())
		return;
	std::error_code ec;
	fs::remove(path_from_utf8(utf8_path), ec);
}

ProcessResult run_process_to_sink(
	const std::string &exe_path_utf8,
	const std::vector<std::string> &args_utf8,
	const std::vector<std::string> &extra_path_dirs_utf8,
	const std::string &stdin_payload,
	const std::string &stdout_file_utf8, // empty => capture to RAM stdout_bytes
	const std::string &cookies_file_utf8, // optional: copied into isolated work_dir per process
	size_t max_stdout_bytes,
	size_t reserve_stdout_bytes,
	const std::function<bool()> &should_cancel,
	const std::function<void(const std::string &line)> &on_stderr_line,
	const std::function<void(size_t total_stdout_bytes)> &on_stdout_progress)
{
	ProcessResult res;
	fs::path base_temp_dir = get_temp_storage_dir();
	fs::path work_dir_path = make_isolated_work_dir();
	const bool owns_work_dir = (work_dir_path != base_temp_dir);

	auto cleanup_work_dir = [&]() {
		if (owns_work_dir) {
			std::error_code ec;
			fs::remove_all(work_dir_path, ec);
		}
	};

	// Copy cookies.txt into this process's isolated work_dir so parallel video+audio yt-dlp
	// processes never collide when yt-dlp writes updated cookies back to disk on exit.
	std::vector<std::string> final_args_utf8 = args_utf8;
	if (!cookies_file_utf8.empty()) {
		std::error_code ec;
		fs::path src_cookies = path_from_utf8(cookies_file_utf8);
		fs::path dst_cookies = work_dir_path / "cookies.txt";
		std::string cookie_arg_path = cookies_file_utf8;
		if (owns_work_dir && fs::copy_file(src_cookies, dst_cookies,
						   fs::copy_options::overwrite_existing, ec)) {
			cookie_arg_path = path_to_utf8(dst_cookies);
		}
		auto sep_it = std::find(final_args_utf8.begin(), final_args_utf8.end(), "--");
		final_args_utf8.insert(sep_it, {"--cookies", cookie_arg_path});
	}

	auto handle_stderr_line = [&](const std::string &line) {
		if (line.empty())
			return;
		if (line.rfind("ERROR:", 0) == 0)
			res.last_error_line = line;
		if (line.find("[download]") == std::string::npos) {
			if (res.stderr_text.size() + line.size() + 1 > kMaxStderrKeepBytes) {
				size_t excess = (res.stderr_text.size() + line.size() + 1) -
						kMaxStderrKeepBytes;
				if (excess >= res.stderr_text.size())
					res.stderr_text.clear();
				else
					res.stderr_text.erase(0, excess);
			}
			res.stderr_text.append(line);
			res.stderr_text.push_back('\n');
		}
		if (on_stderr_line)
			on_stderr_line(line);
	};

#ifdef _WIN32
	std::wstring exe_path = utf8_to_wide(exe_path_utf8);
	std::vector<std::wstring> final_args;
	final_args.reserve(final_args_utf8.size());
	for (const auto &a : final_args_utf8)
		final_args.push_back(utf8_to_wide(a));
	std::vector<std::wstring> extra_path_dirs;
	extra_path_dirs.reserve(extra_path_dirs_utf8.size());
	for (const auto &d : extra_path_dirs_utf8)
		extra_path_dirs.push_back(utf8_to_wide(d));

	SECURITY_ATTRIBUTES sa = {};
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = TRUE;

	HANDLE stdin_r = nullptr, stdin_w = nullptr;
	HANDLE stdout_r = nullptr, stdout_w = nullptr;
	HANDLE stderr_r = nullptr, stderr_w = nullptr;

	auto close_h = [](HANDLE &h) {
		if (h && h != INVALID_HANDLE_VALUE) {
			CloseHandle(h);
			h = nullptr;
		}
	};

	if (!CreatePipe(&stdin_r, &stdin_w, &sa, 0) ||
	    !CreatePipe(&stdout_r, &stdout_w, &sa, 1024 * 1024) ||
	    !CreatePipe(&stderr_r, &stderr_w, &sa, 0)) {
		res.last_error_line = "Failed to create process pipes";
		close_h(stdin_r); close_h(stdin_w);
		close_h(stdout_r); close_h(stdout_w);
		close_h(stderr_r); close_h(stderr_w);
		cleanup_work_dir();
		return res;
	}

	SetHandleInformation(stdin_w, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(stdout_r, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(stderr_r, HANDLE_FLAG_INHERIT, 0);

	HANDLE job = CreateJobObjectW(nullptr, nullptr);
	if (job) {
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli = {};
		jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
	}

	STARTUPINFOW si = {};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	si.hStdInput = stdin_r;
	si.hStdOutput = stdout_w;
	si.hStdError = stderr_w;

	PROCESS_INFORMATION pi = {};
	std::vector<wchar_t> env_block = build_env_with_extra_path(extra_path_dirs);
	std::wstring work_dir = work_dir_path.wstring();

	std::wstring cmd = build_cmd_line(exe_path, final_args);
	std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
	cmd_buf.push_back(L'\0');

	BOOL created = CreateProcessW(
		exe_path.c_str(),
		cmd_buf.data(),
		nullptr,
		nullptr,
		TRUE,
		CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
		env_block.empty() ? nullptr : env_block.data(),
		work_dir.empty() ? nullptr : work_dir.c_str(),
		&si,
		&pi);

	close_h(stdin_r);
	close_h(stdout_w);
	close_h(stderr_w);

	if (!created) {
		DWORD err = GetLastError();
		res.last_error_line = "Failed to launch process (Win32 error " + std::to_string(err) + ")";
		close_h(stdin_w);
		close_h(stdout_r);
		close_h(stderr_r);
		close_h(job);
		cleanup_work_dir();
		return res;
	}

	if (job)
		AssignProcessToJobObject(job, pi.hProcess);
	ResumeThread(pi.hThread);
	close_h(pi.hThread);

	std::atomic<bool> stop_watchdog{false};
	std::atomic<bool> limit_hit{false};

	std::thread watchdog([&] {
		while (!stop_watchdog.load(std::memory_order_relaxed)) {
			if ((should_cancel && should_cancel()) ||
			    limit_hit.load(std::memory_order_relaxed)) {
				if (job)
					TerminateJobObject(job, 1);
				else
					TerminateProcess(pi.hProcess, 1);
				break;
			}
			DWORD wr = WaitForSingleObject(pi.hProcess, 40);
			if (wr == WAIT_OBJECT_0)
				break;
		}
	});

	std::thread stdin_thread([&] {
		if (!stdin_payload.empty()) {
			const char *ptr = stdin_payload.data();
			size_t rem = stdin_payload.size();
			while (rem > 0 && !(should_cancel && should_cancel())) {
				DWORD chunk = static_cast<DWORD>(std::min<size_t>(rem, 65536));
				DWORD written = 0;
				if (!WriteFile(stdin_w, ptr, chunk, &written, nullptr) || written == 0)
					break;
				ptr += written;
				rem -= written;
			}
		}
		close_h(stdin_w);
	});

	std::thread stderr_thread([&] {
		char buf[4096];
		std::string pending;
		DWORD n = 0;
		while (ReadFile(stderr_r, buf, sizeof(buf), &n, nullptr) && n > 0) {
			pending.append(buf, n);
			size_t pos = 0;
			while (true) {
				size_t nl = pending.find_first_of("\r\n", pos);
				if (nl == std::string::npos)
					break;
				std::string line = pending.substr(pos, nl - pos);
				pos = nl + 1;
				handle_stderr_line(line);
			}
			if (pos > 0)
				pending.erase(0, pos);
		}
		if (!pending.empty())
			handle_stderr_line(pending);
		close_h(stderr_r);
	});

	{
		std::ofstream ofs;
		const bool to_file = !stdout_file_utf8.empty();
		if (to_file) {
			ofs.open(path_from_utf8(stdout_file_utf8),
				 std::ios::binary | std::ios::trunc);
			if (!ofs) {
				res.disk_write_error = true;
				res.last_error_line = "Failed to open temporary file for writing";
				limit_hit.store(true);
			}
		} else if (reserve_stdout_bytes > 0) {
			size_t cap = std::min(reserve_stdout_bytes, kMaxInitialReserveBytes);
			if (max_stdout_bytes > 0)
				cap = std::min(cap, max_stdout_bytes);
			try {
				res.stdout_bytes.reserve(cap);
			} catch (...) {
			}
		}

		std::vector<uint8_t> chunk(128 * 1024);
		DWORD n = 0;
		auto last_cb = std::chrono::steady_clock::now();
		while (!res.disk_write_error &&
		       ReadFile(stdout_r, chunk.data(), static_cast<DWORD>(chunk.size()), &n, nullptr) &&
		       n > 0) {
			if (should_cancel && should_cancel())
				break;
			if (!to_file && max_stdout_bytes > 0 &&
			    res.stdout_byte_count + static_cast<size_t>(n) > max_stdout_bytes) {
				limit_hit.store(true);
				res.ram_limit_exceeded = true;
				break;
			}
			if (to_file) {
				ofs.write(reinterpret_cast<const char *>(chunk.data()),
					  static_cast<std::streamsize>(n));
				if (!ofs) {
					res.disk_write_error = true;
					res.last_error_line = "Disk write failed while saving temporary video";
					limit_hit.store(true);
					break;
				}
			} else {
				try {
					res.stdout_bytes.insert(res.stdout_bytes.end(),
								chunk.begin(), chunk.begin() + n);
				} catch (...) {
					limit_hit.store(true);
					res.ram_limit_exceeded = true;
					res.last_error_line = "Out of system memory while buffering video in RAM";
					break;
				}
			}
			res.stdout_byte_count += static_cast<size_t>(n);

			if (on_stdout_progress) {
				auto now = std::chrono::steady_clock::now();
				if (now - last_cb >= std::chrono::milliseconds(100)) {
					on_stdout_progress(res.stdout_byte_count);
					last_cb = now;
				}
			}
		}
		if (to_file && ofs.is_open())
			ofs.close();
		if (on_stdout_progress)
			on_stdout_progress(res.stdout_byte_count);
		close_h(stdout_r);
	}

	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD win_code = static_cast<DWORD>(-1);
	GetExitCodeProcess(pi.hProcess, &win_code);
	res.exit_code = static_cast<int>(win_code);

	stop_watchdog.store(true);
	if (watchdog.joinable())
		watchdog.join();
	if (stdin_thread.joinable())
		stdin_thread.join();
	if (stderr_thread.joinable())
		stderr_thread.join();

	close_h(pi.hProcess);
	close_h(job);
	cleanup_work_dir();
#else
	int stdin_pipe[2] = {-1, -1};
	int stdout_pipe[2] = {-1, -1};
	int stderr_pipe[2] = {-1, -1};
	auto close_fd = [](int &fd) {
		if (fd >= 0) {
			::close(fd);
			fd = -1;
		}
	};

	if (::pipe(stdin_pipe) != 0 || ::pipe(stdout_pipe) != 0 || ::pipe(stderr_pipe) != 0) {
		res.last_error_line = "Failed to create process pipes";
		close_fd(stdin_pipe[0]); close_fd(stdin_pipe[1]);
		close_fd(stdout_pipe[0]); close_fd(stdout_pipe[1]);
		close_fd(stderr_pipe[0]); close_fd(stderr_pipe[1]);
		cleanup_work_dir();
		return res;
	}

	// Build argv + envp in parent before fork() so child stays strictly async-signal-safe
	std::vector<std::string> argv_storage;
	argv_storage.reserve(1 + final_args_utf8.size());
	argv_storage.push_back(exe_path_utf8);
	for (const auto &a : final_args_utf8)
		argv_storage.push_back(a);
	std::vector<char *> argv_ptrs;
	argv_ptrs.reserve(argv_storage.size() + 1);
	for (auto &s : argv_storage)
		argv_ptrs.push_back(s.data());
	argv_ptrs.push_back(nullptr);

	std::string extra_prefix;
	for (const auto &d : extra_path_dirs_utf8) {
		if (!d.empty()) {
			if (!extra_prefix.empty())
				extra_prefix.push_back(':');
			extra_prefix += d;
		}
	}
#ifdef __APPLE__
	if (!extra_prefix.empty())
		extra_prefix += ":/opt/homebrew/bin:/usr/local/bin";
	else
		extra_prefix = "/opt/homebrew/bin:/usr/local/bin";
#endif

	std::vector<std::string> env_storage;
	bool found_path = false, found_pyutf8 = false, found_pyio = false;
	if (environ) {
		for (char **e = environ; *e; ++e) {
			std::string entry(*e);
			if (entry.rfind("PATH=", 0) == 0 && !extra_prefix.empty()) {
				entry = "PATH=" + extra_prefix + ":" + entry.substr(5);
				found_path = true;
			} else if (entry.rfind("PYTHONUTF8=", 0) == 0) {
				entry = "PYTHONUTF8=1";
				found_pyutf8 = true;
			} else if (entry.rfind("PYTHONIOENCODING=", 0) == 0) {
				entry = "PYTHONIOENCODING=utf-8";
				found_pyio = true;
			}
			env_storage.push_back(std::move(entry));
		}
	}
	if (!found_path && !extra_prefix.empty())
		env_storage.push_back("PATH=" + extra_prefix + ":/usr/bin:/bin");
	if (!found_pyutf8)
		env_storage.push_back("PYTHONUTF8=1");
	if (!found_pyio)
		env_storage.push_back("PYTHONIOENCODING=utf-8");

	std::vector<char *> envp_ptrs;
	envp_ptrs.reserve(env_storage.size() + 1);
	for (auto &s : env_storage)
		envp_ptrs.push_back(s.data());
	envp_ptrs.push_back(nullptr);

	std::string work_dir_str = work_dir_path.string();

	pid_t pid = ::fork();
	if (pid < 0) {
		res.last_error_line = "Failed to fork process";
		close_fd(stdin_pipe[0]); close_fd(stdin_pipe[1]);
		close_fd(stdout_pipe[0]); close_fd(stdout_pipe[1]);
		close_fd(stderr_pipe[0]); close_fd(stderr_pipe[1]);
		cleanup_work_dir();
		return res;
	}
	if (pid == 0) {
		::setpgid(0, 0);
		::dup2(stdin_pipe[0], STDIN_FILENO);
		::dup2(stdout_pipe[1], STDOUT_FILENO);
		::dup2(stderr_pipe[1], STDERR_FILENO);
		::close(stdin_pipe[0]); ::close(stdin_pipe[1]);
		::close(stdout_pipe[0]); ::close(stdout_pipe[1]);
		::close(stderr_pipe[0]); ::close(stderr_pipe[1]);
		if (!work_dir_str.empty()) {
			if (::chdir(work_dir_str.c_str()) != 0) {
				// Best-effort isolated working directory
			}
		}
		::execve(exe_path_utf8.c_str(), argv_ptrs.data(), envp_ptrs.data());
		::_exit(127);
	}

	::setpgid(pid, pid);
	close_fd(stdin_pipe[0]);
	close_fd(stdout_pipe[1]);
	close_fd(stderr_pipe[1]);
#ifdef F_SETNOSIGPIPE
	::fcntl(stdin_pipe[1], F_SETNOSIGPIPE, 1);
#endif

	std::atomic<bool> stop_watchdog{false};
	std::atomic<bool> limit_hit{false};
	std::atomic<bool> child_reaped{false};

	std::thread watchdog([&] {
		while (!stop_watchdog.load(std::memory_order_relaxed) &&
		       !child_reaped.load(std::memory_order_relaxed)) {
			if ((should_cancel && should_cancel()) ||
			    limit_hit.load(std::memory_order_relaxed)) {
				::kill(-pid, SIGKILL);
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(30));
		}
	});

	std::thread stdin_thread([&] {
		if (!stdin_payload.empty()) {
			const char *ptr = stdin_payload.data();
			size_t rem = stdin_payload.size();
			while (rem > 0 && !(should_cancel && should_cancel())) {
				size_t chunk = std::min<size_t>(rem, 65536);
				ssize_t w = ::write(stdin_pipe[1], ptr, chunk);
				if (w < 0) {
					if (errno == EINTR)
						continue;
					break;
				}
				if (w == 0)
					break;
				ptr += w;
				rem -= static_cast<size_t>(w);
			}
		}
		close_fd(stdin_pipe[1]);
	});

	std::thread stderr_thread([&] {
		char buf[4096];
		std::string pending;
		while (true) {
			ssize_t n = ::read(stderr_pipe[0], buf, sizeof(buf));
			if (n < 0) {
				if (errno == EINTR)
					continue;
				break;
			}
			if (n == 0)
				break;
			pending.append(buf, static_cast<size_t>(n));
			size_t pos = 0;
			while (true) {
				size_t nl = pending.find_first_of("\r\n", pos);
				if (nl == std::string::npos)
					break;
				std::string line = pending.substr(pos, nl - pos);
				pos = nl + 1;
				handle_stderr_line(line);
			}
			if (pos > 0)
				pending.erase(0, pos);
		}
		if (!pending.empty())
			handle_stderr_line(pending);
		close_fd(stderr_pipe[0]);
	});

	{
		std::ofstream ofs;
		const bool to_file = !stdout_file_utf8.empty();
		if (to_file) {
			ofs.open(stdout_file_utf8, std::ios::binary | std::ios::trunc);
			if (!ofs) {
				res.disk_write_error = true;
				res.last_error_line = "Failed to open temporary file for writing";
				limit_hit.store(true);
			}
		} else if (reserve_stdout_bytes > 0) {
			size_t cap = std::min(reserve_stdout_bytes, kMaxInitialReserveBytes);
			if (max_stdout_bytes > 0)
				cap = std::min(cap, max_stdout_bytes);
			try {
				res.stdout_bytes.reserve(cap);
			} catch (...) {
			}
		}

		std::vector<uint8_t> chunk(128 * 1024);
		auto last_cb = std::chrono::steady_clock::now();
		while (!res.disk_write_error) {
			ssize_t n = ::read(stdout_pipe[0], chunk.data(), chunk.size());
			if (n < 0) {
				if (errno == EINTR)
					continue;
				break;
			}
			if (n == 0)
				break;
			if (should_cancel && should_cancel())
				break;
			if (!to_file && max_stdout_bytes > 0 &&
			    res.stdout_byte_count + static_cast<size_t>(n) > max_stdout_bytes) {
				limit_hit.store(true);
				res.ram_limit_exceeded = true;
				break;
			}
			if (to_file) {
				ofs.write(reinterpret_cast<const char *>(chunk.data()),
					  static_cast<std::streamsize>(n));
				if (!ofs) {
					res.disk_write_error = true;
					res.last_error_line = "Disk write failed while saving temporary video";
					limit_hit.store(true);
					break;
				}
			} else {
				try {
					res.stdout_bytes.insert(res.stdout_bytes.end(),
								chunk.begin(), chunk.begin() + n);
				} catch (...) {
					limit_hit.store(true);
					res.ram_limit_exceeded = true;
					res.last_error_line = "Out of system memory while buffering video in RAM";
					break;
				}
			}
			res.stdout_byte_count += static_cast<size_t>(n);

			if (on_stdout_progress) {
				auto now = std::chrono::steady_clock::now();
				if (now - last_cb >= std::chrono::milliseconds(100)) {
					on_stdout_progress(res.stdout_byte_count);
					last_cb = now;
				}
			}
		}
		if (to_file && ofs.is_open())
			ofs.close();
		if (on_stdout_progress)
			on_stdout_progress(res.stdout_byte_count);
		close_fd(stdout_pipe[0]);
	}

	int status = 0;
	while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
	}
	child_reaped.store(true);
	if (WIFEXITED(status))
		res.exit_code = WEXITSTATUS(status);
	else
		res.exit_code = -1;

	stop_watchdog.store(true);
	if (watchdog.joinable())
		watchdog.join();
	if (stdin_thread.joinable())
		stdin_thread.join();
	if (stderr_thread.joinable())
		stderr_thread.join();

	cleanup_work_dir();
#endif

	if (should_cancel && should_cancel()) {
		res.cancelled = true;
		std::vector<uint8_t>().swap(res.stdout_bytes);
		res.stdout_byte_count = 0;
		if (!stdout_file_utf8.empty())
			remove_file_quiet(stdout_file_utf8);
	}
	if (res.ram_limit_exceeded || res.disk_write_error) {
		std::vector<uint8_t>().swap(res.stdout_bytes);
		res.stdout_byte_count = 0;
		if (!stdout_file_utf8.empty())
			remove_file_quiet(stdout_file_utf8);
	}
	return res;
}

ProcessResult run_process_to_ram(
	const std::string &exe_path,
	const std::vector<std::string> &args,
	const std::vector<std::string> &extra_path_dirs,
	const std::string &stdin_payload,
	const std::string &cookies_file_utf8,
	size_t max_stdout_bytes,
	size_t reserve_stdout_bytes,
	const std::function<bool()> &should_cancel,
	const std::function<void(const std::string &line)> &on_stderr_line,
	const std::function<void(size_t total_stdout_bytes)> &on_stdout_progress)
{
	return run_process_to_sink(exe_path, args, extra_path_dirs, stdin_payload, "",
				   cookies_file_utf8, max_stdout_bytes, reserve_stdout_bytes,
				   should_cancel, on_stderr_line, on_stdout_progress);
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

double json_num(json_t *obj, const char *key, double def = 0.0)
{
	if (!obj)
		return def;
	json_t *v = json_object_get(obj, key);
	if (v && json_is_number(v))
		return json_number_value(v);
	return def;
}

int64_t json_int(json_t *obj, const char *key, int64_t def = 0)
{
	if (!obj)
		return def;
	json_t *v = json_object_get(obj, key);
	if (v && json_is_integer(v))
		return static_cast<int64_t>(json_integer_value(v));
	if (v && json_is_real(v))
		return static_cast<int64_t>(json_real_value(v));
	return def;
}

bool json_bool(json_t *obj, const char *key, bool def = false)
{
	if (!obj)
		return def;
	json_t *v = json_object_get(obj, key);
	if (v && json_is_boolean(v))
		return json_boolean_value(v);
	return def;
}

std::string build_format_selector(int max_height)
{
	// Prefer direct HTTP(S) streams over fragmented m3u8/HLS so RAM downloads stay
	// 100% disk-free, faster, and smoother; seamlessly fall back to HLS/any protocol
	// for sites that only serve m3u8 streams.
	if (max_height <= 0) {
		return "bv*[protocol^=http][protocol!*=m3u8]+ba[protocol^=http][protocol!*=m3u8]"
		       "/bv*+ba/b[protocol!*=m3u8]/b";
	}
	std::string h = std::to_string(max_height);
	return "bv*[height<=" + h + "][protocol^=http][protocol!*=m3u8]"
	       "+ba[protocol^=http][protocol!*=m3u8]"
	       "/b[height<=" + h + "][protocol^=http][protocol!*=m3u8]"
	       "/bv*[height<=" + h + "]+ba"
	       "/b[height<=" + h + "]"
	       "/bv*+ba/b";
}

// Parse "[download]  42.3% of ~ 18.40MiB at  6.12MiB/s ETA 00:02"
bool parse_yt_dlp_progress(const std::string &line, double &pct_out, std::string &speed_out)
{
	if (line.find("[download]") == std::string::npos)
		return false;
	size_t pct_pos = line.find('%');
	if (pct_pos == std::string::npos)
		return false;
	size_t num_start = pct_pos;
	while (num_start > 0 &&
	       (std::isdigit(static_cast<unsigned char>(line[num_start - 1])) ||
		line[num_start - 1] == '.')) {
		--num_start;
	}
	if (num_start == pct_pos)
		return false;
	try {
		pct_out = std::clamp(std::stod(line.substr(num_start, pct_pos - num_start)), 0.0, 100.0);
	} catch (...) {
		return false;
	}
	size_t at_pos = line.find(" at ", pct_pos);
	if (at_pos != std::string::npos) {
		size_t s = at_pos + 4;
		while (s < line.size() && line[s] == ' ')
			++s;
		size_t e = line.find(' ', s);
		if (e == std::string::npos)
			e = line.size();
		std::string sp = line.substr(s, e - s);
		if (sp != "Unknown" && sp != "N/A")
			speed_out = sp;
	}
	return true;
}

std::string clean_yt_dlp_error(const ProcessResult &pr, const std::string &fallback)
{
	if (!pr.last_error_line.empty()) {
		std::string s = pr.last_error_line;
		if (s.rfind("ERROR:", 0) == 0)
			s = s.substr(6);
		while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
			s.erase(s.begin());
		if (s.find("Sign in to confirm") != std::string::npos ||
		    s.find("--cookies-from-browser") != std::string::npos ||
		    s.find("Could not copy Chrome cookie database") != std::string::npos ||
		    s.find("Failed to decrypt with DPAPI") != std::string::npos) {
			return "YouTube requires sign-in cookies. Click 'Auto Setup YouTube Cookies' below.";
		}
		if (!s.empty())
			return s;
	}
	return fallback;
}

} // namespace

void RamDownloader::cleanup_temp_storage()
{
	std::error_code ec;
	fs::path dir = fs::temp_directory_path(ec) / "obs-ram-react";
	if (ec || !fs::exists(dir, ec))
		return;
	const uint64_t my_pid = current_pid();
	for (const auto &entry : fs::directory_iterator(dir, ec)) {
		std::string fname = path_to_utf8(entry.path().filename());
		uint64_t owner_pid = 0;
		if (extract_pid_from_temp_name(fname, owner_pid)) {
			// Never delete temp files owned by another still-running OBS instance
			if (owner_pid != my_pid && is_process_alive(owner_pid))
				continue;
		}
		std::error_code rec;
		if (entry.is_directory(rec))
			fs::remove_all(entry.path(), rec);
		else
			fs::remove(entry.path(), rec);
	}
}

ToolPaths RamDownloader::resolve_tools(const std::string &custom_yt_dlp_path,
				       const std::string &user_tools_dir,
				       const std::string &bundled_tools_dir)
{
	ToolPaths tp;

	auto find_exe = [&](const std::string &custom, const char *filename) -> std::string {
		if (!custom.empty() && file_exists_utf8(custom))
			return custom;
		if (!user_tools_dir.empty()) {
			fs::path p = path_from_utf8(user_tools_dir) / filename;
			std::string s = path_to_utf8(p);
			if (file_exists_utf8(s))
				return s;
		}
		if (!bundled_tools_dir.empty()) {
			fs::path p = path_from_utf8(bundled_tools_dir) / filename;
			std::string s = path_to_utf8(p);
			if (file_exists_utf8(s))
				return s;
		}
		return search_in_path(filename);
	};

#ifdef _WIN32
	tp.yt_dlp_path = find_exe(custom_yt_dlp_path, "yt-dlp.exe");
	tp.deno_path = find_exe("", "deno.exe");
#else
	tp.yt_dlp_path = find_exe(custom_yt_dlp_path, "yt-dlp");
	tp.deno_path = find_exe("", "deno");
#endif
	return tp;
}

DownloadResult RamDownloader::download_to_ram(
	const DownloadOptions &opts,
	const std::atomic<bool> &cancel_flag,
	const std::function<void(const DownloadProgress &)> &progress_cb)
{
	DownloadResult result;
	result.metadata.url = opts.url;

	if (opts.url.empty()) {
		result.error = "Empty URL";
		return result;
	}

	ToolPaths tools = resolve_tools(opts.custom_yt_dlp_path, opts.user_tools_dir,
					opts.bundled_tools_dir);
	if (tools.yt_dlp_path.empty()) {
		result.error = "yt-dlp not found. Open Settings in React Video Loader and click 'Download / Update yt-dlp'.";
		return result;
	}

	const std::string &yt_exe = tools.yt_dlp_path;
	std::vector<std::string> extra_dirs;
	{
		fs::path yt_dir = path_from_utf8(yt_exe).parent_path();
		if (!yt_dir.empty())
			extra_dirs.push_back(path_to_utf8(yt_dir));
		if (!tools.deno_path.empty()) {
			fs::path deno_dir = path_from_utf8(tools.deno_path).parent_path();
			if (!deno_dir.empty() && deno_dir != yt_dir)
				extra_dirs.push_back(path_to_utf8(deno_dir));
		}
	}

	auto report = [&](RamItemStatus stage, double pct, size_t bytes,
			  const std::string &text) {
		if (!progress_cb)
			return;
		DownloadProgress dp;
		dp.stage = stage;
		dp.percent = pct;
		dp.bytes_in_ram = bytes;
		dp.status_text = text;
		dp.metadata = result.metadata;
		progress_cb(dp);
	};

	report(RamItemStatus::FetchingInfo, 0.0, 0, "Fetching video info...");

	if (!opts.cookies_file.empty() && !file_exists_utf8(opts.cookies_file)) {
		result.error = "Configured cookies file not found: " + opts.cookies_file;
		return result;
	}
	const bool use_cookies_file = !opts.cookies_file.empty();
	const std::string active_cookies_file = use_cookies_file ? opts.cookies_file : "";

	std::string fmt_selector = build_format_selector(opts.max_height);

	std::vector<std::string> info_args = {
		"--no-playlist",
		"--no-warnings",
		"--socket-timeout",
		"15",
		"--retries",
		"3",
		"--dump-single-json",
		"-f",
		fmt_selector,
	};
	if (!use_cookies_file && !opts.cookies_browser.empty()) {
		info_args.push_back("--cookies-from-browser");
		info_args.push_back(opts.cookies_browser);
	}
	info_args.push_back("--");
	info_args.push_back(opts.url);

	auto base_cancel = [&]() -> bool { return cancel_flag.load(std::memory_order_relaxed); };

	// Info JSON max 32MB safeguard
	ProcessResult info_pr = run_process_to_ram(
		yt_exe, info_args, extra_dirs, "", active_cookies_file,
		32ULL * 1024ULL * 1024ULL, 512 * 1024, base_cancel, nullptr, nullptr);

	if (info_pr.cancelled) {
		result.cancelled = true;
		result.error = "Cancelled";
		return result;
	}
	if (info_pr.exit_code != 0 || info_pr.stdout_bytes.empty()) {
		result.error = clean_yt_dlp_error(info_pr, "yt-dlp failed to fetch video information");
		return result;
	}

	std::string info_json_str(reinterpret_cast<const char *>(info_pr.stdout_bytes.data()),
				  info_pr.stdout_bytes.size());
	std::vector<uint8_t>().swap(info_pr.stdout_bytes);

	json_error_t jerr = {};
	json_t *root = json_loads(info_json_str.c_str(), 0, &jerr);
	if (!root || !json_is_object(root)) {
		if (root)
			json_decref(root);
		result.error = "Failed to parse yt-dlp metadata JSON";
		return result;
	}

	// If yt-dlp returned a playlist wrapper despite --no-playlist, unwrap first entry
	json_t *entry = root;
	json_t *entries = json_object_get(root, "entries");
	if (entries && json_is_array(entries) && json_array_size(entries) > 0) {
		json_t *first = json_array_get(entries, 0);
		if (first && json_is_object(first))
			entry = first;
	}

	result.metadata.title = json_str(entry, "title");
	if (result.metadata.title.empty())
		result.metadata.title = opts.url;
	result.metadata.uploader = json_str(entry, "uploader");
	if (result.metadata.uploader.empty())
		result.metadata.uploader = json_str(entry, "channel");
	result.metadata.extractor = json_str(entry, "extractor_key");
	if (result.metadata.extractor.empty())
		result.metadata.extractor = json_str(entry, "extractor");
	result.metadata.duration_sec = json_num(entry, "duration", 0.0);
	result.metadata.width = static_cast<int>(json_int(entry, "width", 0));
	result.metadata.height = static_cast<int>(json_int(entry, "height", 0));

	bool is_live = json_bool(entry, "is_live", false);
	if (is_live) {
		json_decref(root);
		result.error = "Live streams cannot be downloaded into RAM. Use a VOD or clip link.";
		return result;
	}

	struct TrackSpec {
		std::string format_id;
		int64_t approx_bytes = 0;
		bool has_video = false;
		bool has_audio = false;
	};
	std::vector<TrackSpec> tracks;

	json_t *req_fmts = json_object_get(entry, "requested_formats");
	if (req_fmts && json_is_array(req_fmts) && json_array_size(req_fmts) >= 2) {
		for (size_t i = 0; i < 2; ++i) {
			json_t *rf = json_array_get(req_fmts, i);
			TrackSpec ts;
			ts.format_id = json_str(rf, "format_id");
			ts.approx_bytes = json_int(rf, "filesize", 0);
			if (ts.approx_bytes <= 0)
				ts.approx_bytes = json_int(rf, "filesize_approx", 0);
			std::string vc = json_str(rf, "vcodec");
			std::string ac = json_str(rf, "acodec");
			ts.has_video = (!vc.empty() && vc != "none");
			ts.has_audio = (!ac.empty() && ac != "none");
			if (!ts.format_id.empty())
				tracks.push_back(std::move(ts));
		}
		// Guarantee tracks[0] is video and tracks[1] is audio even if an extractor reversed them
		if (tracks.size() == 2 && !tracks[0].has_video && tracks[1].has_video) {
			std::swap(tracks[0], tracks[1]);
		}
	} else {
		TrackSpec ts;
		ts.format_id = json_str(entry, "format_id");
		ts.approx_bytes = json_int(entry, "filesize", 0);
		if (ts.approx_bytes <= 0)
			ts.approx_bytes = json_int(entry, "filesize_approx", 0);
		tracks.push_back(std::move(ts));
	}

	json_decref(root);

	const bool use_temp_file = (opts.storage_mode == StorageMode::TempFile);
	const char *dest_label = use_temp_file ? "temporary storage" : "RAM";

	int64_t estimated_total = 0;
	for (const auto &t : tracks)
		estimated_total += std::max<int64_t>(0, t.approx_bytes);

	if (!use_temp_file && opts.max_ram_bytes > 0 && estimated_total > 0 &&
	    static_cast<size_t>(estimated_total) > opts.max_ram_bytes) {
		result.error = "Video size (" + format_bytes(static_cast<size_t>(estimated_total)) +
			       ") exceeds Max RAM limit (" + format_bytes(opts.max_ram_bytes) +
			       "). Try 'Load video into temporary storage' instead.";
		return result;
	}

	auto download_one_track = [&](const std::string &format_id,
				      const std::string &temp_out_file,
				      size_t track_ram_limit,
				      size_t reserve_bytes,
				      const std::function<bool()> &track_cancel,
				      const std::function<void(double pct, const std::string &spd)> &pct_cb,
				      const std::function<void(size_t bytes)> &bytes_cb) -> ProcessResult {
		auto make_args = [&](bool use_info_json) {
			std::vector<std::string> a;
			if (use_info_json) {
				a.push_back("--load-info-json");
				a.push_back("-");
			} else {
				a.push_back("--no-playlist");
			}
			a.push_back("--no-part");
			a.push_back("--no-mtime");
			a.push_back("--newline");
			a.push_back("--progress");
			a.push_back("--socket-timeout");
			a.push_back("15");
			a.push_back("--retries");
			a.push_back("3");
			a.push_back("--fragment-retries");
			a.push_back("3");
			if (!format_id.empty()) {
				a.push_back("-f");
				a.push_back(format_id);
			}
			if (!use_cookies_file && !opts.cookies_browser.empty()) {
				a.push_back("--cookies-from-browser");
				a.push_back(opts.cookies_browser);
			}
			a.push_back("-o");
			a.push_back("-");
			if (!use_info_json) {
				a.push_back("--");
				a.push_back(opts.url);
			}
			return a;
		};

		auto stderr_handler = [&](const std::string &line) {
			double pct = 0.0;
			std::string spd;
			if (parse_yt_dlp_progress(line, pct, spd) && pct_cb)
				pct_cb(pct, spd);
		};

		// Fast path: feed already-extracted info JSON via stdin (skips re-extracting!)
		ProcessResult pr = run_process_to_sink(
			yt_exe, make_args(true), extra_dirs, info_json_str, temp_out_file,
			active_cookies_file, track_ram_limit, reserve_bytes, track_cancel,
			stderr_handler, bytes_cb);

		// Fallback if an unusual extractor rejects --load-info-json
		if (!pr.cancelled && !pr.ram_limit_exceeded && !pr.disk_write_error &&
		    (pr.exit_code != 0 || pr.stdout_byte_count == 0)) {
			ram_log(LOG_INFO, "Retrying track '%s' via direct URL pipe",
				format_id.c_str());
			if (!temp_out_file.empty())
				remove_file_quiet(temp_out_file);
			if (bytes_cb)
				bytes_cb(0);
			pr = run_process_to_sink(
				yt_exe, make_args(false), extra_dirs, "", temp_out_file,
				active_cookies_file, track_ram_limit, reserve_bytes, track_cancel,
				stderr_handler, bytes_cb);
		}
		return pr;
	};

	report(RamItemStatus::Downloading, 0.0, 0,
	       std::string("Downloading to ") + dest_label + "...");

	if (tracks.size() == 2) {
		std::string v_tmp_file = use_temp_file ? make_temp_file_utf8(".v.tmp") : "";
		std::string a_tmp_file = use_temp_file ? make_temp_file_utf8(".a.tmp") : "";

		// Parallel video + audio download
		std::mutex prog_mtx;
		double pct[2] = {0.0, 0.0};
		size_t bytes[2] = {0, 0};
		std::string speed_str;
		auto last_report = std::chrono::steady_clock::now() - std::chrono::seconds(1);
		std::atomic<bool> joint_ram_exceeded{false};
		std::atomic<bool> sibling_failed{false};
		std::atomic<int> first_failed_track{-1}; // 0 = video, 1 = audio

		double w0 = (tracks[0].approx_bytes > 0 && tracks[1].approx_bytes > 0)
				    ? static_cast<double>(tracks[0].approx_bytes) /
					      static_cast<double>(tracks[0].approx_bytes + tracks[1].approx_bytes)
				    : 0.80;
		double w1 = 1.0 - w0;

		auto emit_combined = [&](bool force) {
			double total_pct = 0.0;
			size_t total_bytes = 0;
			std::string sp;
			{
				std::lock_guard<std::mutex> lock(prog_mtx);
				total_bytes = bytes[0] + bytes[1];
				if (!use_temp_file && opts.max_ram_bytes > 0 &&
				    total_bytes > opts.max_ram_bytes) {
					joint_ram_exceeded.store(true, std::memory_order_release);
					return;
				}
				auto now = std::chrono::steady_clock::now();
				if (!force && (now - last_report) < std::chrono::milliseconds(100))
					return;
				last_report = now;
				total_pct = pct[0] * w0 + pct[1] * w1;
				sp = speed_str;
			}
			char buf[192];
			if (!sp.empty()) {
				std::snprintf(buf, sizeof(buf),
					      "Downloading to %s: %.0f%% (%s @ %s)",
					      dest_label, total_pct,
					      format_bytes(total_bytes).c_str(), sp.c_str());
			} else {
				std::snprintf(buf, sizeof(buf),
					      "Downloading to %s: %.0f%% (%s)",
					      dest_label, total_pct,
					      format_bytes(total_bytes).c_str());
			}
			report(RamItemStatus::Downloading, total_pct, total_bytes, buf);
		};

		auto track_cancel = [&]() -> bool {
			return cancel_flag.load(std::memory_order_relaxed) ||
			       joint_ram_exceeded.load(std::memory_order_relaxed) ||
			       sibling_failed.load(std::memory_order_relaxed);
		};

		ProcessResult pr_video, pr_audio;
		size_t per_track_limit = use_temp_file ? 0 : opts.max_ram_bytes;
		size_t v_reserve = (!use_temp_file && tracks[0].approx_bytes > 0)
					   ? static_cast<size_t>(tracks[0].approx_bytes) + 65536
					   : 0;
		size_t a_reserve = (!use_temp_file && tracks[1].approx_bytes > 0)
					   ? static_cast<size_t>(tracks[1].approx_bytes) + 65536
					   : 0;

		std::thread t_video([&] {
			pr_video = download_one_track(
				tracks[0].format_id, v_tmp_file, per_track_limit, v_reserve,
				track_cancel,
				[&](double p, const std::string &sp) {
					{
						std::lock_guard<std::mutex> lock(prog_mtx);
						pct[0] = p;
						if (!sp.empty())
							speed_str = sp;
					}
					emit_combined(p >= 100.0);
				},
				[&](size_t b) {
					{
						std::lock_guard<std::mutex> lock(prog_mtx);
						bytes[0] = b;
					}
					emit_combined(false);
				});
			if (!cancel_flag.load(std::memory_order_relaxed) &&
			    !joint_ram_exceeded.load(std::memory_order_relaxed) &&
			    !sibling_failed.load(std::memory_order_relaxed) &&
			    (pr_video.exit_code != 0 || pr_video.stdout_byte_count == 0 ||
			     pr_video.disk_write_error)) {
				int expected = -1;
				first_failed_track.compare_exchange_strong(expected, 0);
				sibling_failed.store(true, std::memory_order_release);
			}
		});

		std::thread t_audio([&] {
			pr_audio = download_one_track(
				tracks[1].format_id, a_tmp_file, per_track_limit, a_reserve,
				track_cancel,
				[&](double p, const std::string &) {
					{
						std::lock_guard<std::mutex> lock(prog_mtx);
						pct[1] = p;
					}
					emit_combined(p >= 100.0);
				},
				[&](size_t b) {
					{
						std::lock_guard<std::mutex> lock(prog_mtx);
						bytes[1] = b;
					}
					emit_combined(false);
				});
			if (!cancel_flag.load(std::memory_order_relaxed) &&
			    !joint_ram_exceeded.load(std::memory_order_relaxed) &&
			    !sibling_failed.load(std::memory_order_relaxed) &&
			    (pr_audio.exit_code != 0 || pr_audio.stdout_byte_count == 0 ||
			     pr_audio.disk_write_error)) {
				int expected = -1;
				first_failed_track.compare_exchange_strong(expected, 1);
				sibling_failed.store(true, std::memory_order_release);
			}
		});

		t_video.join();
		t_audio.join();

		auto cleanup_dual_tmps = [&]() {
			remove_file_quiet(v_tmp_file);
			remove_file_quiet(a_tmp_file);
		};

		if (cancel_flag.load()) {
			cleanup_dual_tmps();
			result.cancelled = true;
			result.error = "Cancelled";
			return result;
		}
		if (!use_temp_file &&
		    (joint_ram_exceeded.load() || pr_video.ram_limit_exceeded || pr_audio.ram_limit_exceeded ||
		     (opts.max_ram_bytes > 0 &&
		      pr_video.stdout_byte_count + pr_audio.stdout_byte_count > opts.max_ram_bytes))) {
			result.error = "Download exceeded Max RAM limit (" +
				       format_bytes(opts.max_ram_bytes) + ")";
			return result;
		}

		// Report the track that actually failed first when sibling fast-abort fired
		if (first_failed_track.load() == 1 ||
		    (pr_video.exit_code == 0 && pr_video.stdout_byte_count > 0 &&
		     (pr_audio.exit_code != 0 || pr_audio.stdout_byte_count == 0))) {
			cleanup_dual_tmps();
			result.error = clean_yt_dlp_error(pr_audio, "Failed to download audio stream");
			ram_log(LOG_ERROR, "Audio track '%s' failed (exit %lu): %s",
				tracks[1].format_id.c_str(),
				static_cast<unsigned long>(pr_audio.exit_code),
				result.error.c_str());
			return result;
		}
		if (pr_video.exit_code != 0 || pr_video.stdout_byte_count == 0) {
			cleanup_dual_tmps();
			result.error = clean_yt_dlp_error(pr_video, "Failed to download video stream");
			ram_log(LOG_ERROR, "Video track '%s' failed (exit %lu): %s",
				tracks[0].format_id.c_str(),
				static_cast<unsigned long>(pr_video.exit_code),
				result.error.c_str());
			return result;
		}
		if (pr_audio.exit_code != 0 || pr_audio.stdout_byte_count == 0) {
			cleanup_dual_tmps();
			result.error = clean_yt_dlp_error(pr_audio, "Failed to download audio stream");
			ram_log(LOG_ERROR, "Audio track '%s' failed (exit %lu): %s",
				tracks[1].format_id.c_str(),
				static_cast<unsigned long>(pr_audio.exit_code),
				result.error.c_str());
			return result;
		}

		size_t combined_bytes = pr_video.stdout_byte_count + pr_audio.stdout_byte_count;
		report(RamItemStatus::Remuxing, 99.0, combined_bytes,
		       use_temp_file ? "Merging video + audio in temporary storage..."
				     : "Merging video + audio in RAM...");

		auto out_buf = std::make_shared<RamMediaBuffer>();
		std::string remux_err;
		bool remux_ok = false;

		if (use_temp_file) {
			std::string out_mkv = make_temp_file_utf8(".mkv");
			remux_ok = remux_dual_files_to_mkv(v_tmp_file, a_tmp_file, out_mkv,
							   *out_buf, result.metadata, remux_err);
			cleanup_dual_tmps();
			if (!remux_ok)
				remove_file_quiet(out_mkv);
		} else {
			remux_ok = remux_dual_to_mkv(pr_video.stdout_bytes, pr_audio.stdout_bytes,
						     *out_buf, result.metadata, remux_err);
			std::vector<uint8_t>().swap(pr_video.stdout_bytes);
			std::vector<uint8_t>().swap(pr_audio.stdout_bytes);
		}

		if (!remux_ok) {
			result.error = "Merge failed: " + remux_err;
			return result;
		}

		// Pre-calculate All-Intra / Short-GOP video + 48kHz PCM audio in RAM at load time
		// so scrubbing & play/pause are 100% instant and butter-smooth.
		if (!use_temp_file && opts.precompute_ram) {
			PrecomputeOptions p_opts;
			p_opts.max_ram_bytes = opts.precompute_max_ram_bytes;
			p_opts.max_duration_sec = std::max(0.0, opts.precompute_max_minutes) * 60.0;
			bool pre_cancelled = false;
			std::string pre_note;
			precompute_ram_media(
				*out_buf, result.metadata, p_opts, cancel_flag,
				[&](const PrecomputeProgress &pp) {
					report(RamItemStatus::Remuxing, pp.percent, pp.bytes_used,
					       pp.status_text);
				},
				pre_cancelled, pre_note);
			if (pre_cancelled || cancel_flag.load(std::memory_order_relaxed)) {
				out_buf->release();
				result.cancelled = true;
				result.error = "Cancelled";
				return result;
			}
		}

		result.buffer = std::move(out_buf);
		result.ok = true;
		report(RamItemStatus::Ready, 100.0, result.buffer->size(),
		       use_temp_file ? "Ready in temporary storage"
				     : (result.buffer->is_precomputed()
						? "Ready in RAM (pre-calculated)"
						: "Ready in RAM"));
		return result;
	} else {
		std::string single_tmp = use_temp_file ? make_temp_file_utf8(".media") : "";

		// Single pre-merged stream
		std::mutex prog_mtx;
		double cur_pct = 0.0;
		size_t cur_bytes = 0;
		std::string cur_spd;
		auto last_report = std::chrono::steady_clock::now() - std::chrono::seconds(1);

		auto emit_single = [&](bool force) {
			double p = 0.0;
			size_t b = 0;
			std::string sp;
			{
				std::lock_guard<std::mutex> lock(prog_mtx);
				auto now = std::chrono::steady_clock::now();
				if (!force && (now - last_report) < std::chrono::milliseconds(100))
					return;
				last_report = now;
				p = cur_pct;
				b = cur_bytes;
				sp = cur_spd;
			}
			char buf[192];
			if (!sp.empty()) {
				std::snprintf(buf, sizeof(buf),
					      "Downloading to %s: %.0f%% (%s @ %s)",
					      dest_label, p, format_bytes(b).c_str(), sp.c_str());
			} else {
				std::snprintf(buf, sizeof(buf),
					      "Downloading to %s: %.0f%% (%s)",
					      dest_label, p, format_bytes(b).c_str());
			}
			report(RamItemStatus::Downloading, p, b, buf);
		};

		std::string fid = tracks.empty() ? "" : tracks[0].format_id;
		size_t single_limit = use_temp_file ? 0 : opts.max_ram_bytes;
		size_t single_reserve = (!use_temp_file && !tracks.empty() && tracks[0].approx_bytes > 0)
						? static_cast<size_t>(tracks[0].approx_bytes) + 65536
						: 0;
		ProcessResult pr = download_one_track(
			fid, single_tmp, single_limit, single_reserve, base_cancel,
			[&](double p, const std::string &sp) {
				{
					std::lock_guard<std::mutex> lock(prog_mtx);
					cur_pct = p;
					if (!sp.empty())
						cur_spd = sp;
				}
				emit_single(p >= 100.0);
			},
			[&](size_t b) {
				{
					std::lock_guard<std::mutex> lock(prog_mtx);
					cur_bytes = b;
				}
				emit_single(false);
			});

		if (cancel_flag.load() || pr.cancelled) {
			remove_file_quiet(single_tmp);
			result.cancelled = true;
			result.error = "Cancelled";
			return result;
		}
		if (!use_temp_file && pr.ram_limit_exceeded) {
			result.error = "Download exceeded Max RAM limit (" +
				       format_bytes(opts.max_ram_bytes) + ")";
			return result;
		}
		if (pr.exit_code != 0 || pr.stdout_byte_count == 0) {
			remove_file_quiet(single_tmp);
			result.error = clean_yt_dlp_error(pr, "yt-dlp failed to download video");
			ram_log(LOG_ERROR, "Single track '%s' failed (exit %lu): %s",
				fid.c_str(), static_cast<unsigned long>(pr.exit_code),
				result.error.c_str());
			return result;
		}

		report(RamItemStatus::Remuxing, 99.0, pr.stdout_byte_count,
		       use_temp_file ? "Preparing temporary video..." : "Preparing RAM buffer...");

		auto out_buf = std::make_shared<RamMediaBuffer>();
		std::string fin_err;
		bool fin_ok = false;

		if (use_temp_file) {
			std::string out_mkv = make_temp_file_utf8(".mkv");
			fin_ok = finalize_single_temp_file(single_tmp, out_mkv, *out_buf,
							   result.metadata, fin_err);
			if (!fin_ok) {
				remove_file_quiet(single_tmp);
				remove_file_quiet(out_mkv);
			}
		} else {
			fin_ok = finalize_single_ram_buffer(std::move(pr.stdout_bytes), *out_buf,
							    result.metadata, fin_err);
		}

		if (!fin_ok) {
			result.error = "Media probe failed: " + fin_err;
			return result;
		}

		if (!use_temp_file && opts.precompute_ram) {
			PrecomputeOptions p_opts;
			p_opts.max_ram_bytes = opts.precompute_max_ram_bytes;
			p_opts.max_duration_sec = std::max(0.0, opts.precompute_max_minutes) * 60.0;
			bool pre_cancelled = false;
			std::string pre_note;
			precompute_ram_media(
				*out_buf, result.metadata, p_opts, cancel_flag,
				[&](const PrecomputeProgress &pp) {
					report(RamItemStatus::Remuxing, pp.percent, pp.bytes_used,
					       pp.status_text);
				},
				pre_cancelled, pre_note);
			if (pre_cancelled || cancel_flag.load(std::memory_order_relaxed)) {
				out_buf->release();
				result.cancelled = true;
				result.error = "Cancelled";
				return result;
			}
		}

		result.buffer = std::move(out_buf);
		result.ok = true;
		report(RamItemStatus::Ready, 100.0, result.buffer->size(),
		       use_temp_file ? "Ready in temporary storage"
				     : (result.buffer->is_precomputed()
						? "Ready in RAM (pre-calculated)"
						: "Ready in RAM"));
		return result;
	}
}

bool RamDownloader::update_yt_dlp(
	const std::string &user_tools_dir,
	const std::atomic<bool> &cancel_flag,
	const std::function<void(const std::string &)> &status_cb,
	std::string &error_out)
{
	if (user_tools_dir.empty()) {
		error_out = "Tools directory is not configured";
		return false;
	}

	std::error_code ec;
	fs::path dir = path_from_utf8(user_tools_dir);
	fs::create_directories(dir, ec);
	if (ec) {
		error_out = "Cannot create tools folder: " + ec.message();
		return false;
	}

	auto notify = [&](const std::string &s) {
		if (status_cb)
			status_cb(s);
	};

#ifdef _WIN32
	fs::path tmp_path = dir / L"yt-dlp.exe.tmp";
	fs::path dst_path = dir / L"yt-dlp.exe";

	notify("Connecting to GitHub for latest yt-dlp...");

	HINTERNET session = WinHttpOpen(L"obs-ram-react/1.0",
					WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
					WINHTTP_NO_PROXY_NAME,
					WINHTTP_NO_PROXY_BYPASS, 0);
	if (!session) {
		error_out = "WinHttpOpen failed";
		return false;
	}

	// Prevent indefinite hangs on stalled or half-open TCP connections
	WinHttpSetTimeouts(session, 15000, 15000, 30000, 30000);

	auto close_handles = [&](HINTERNET h1, HINTERNET h2, HINTERNET h3) {
		if (h3) WinHttpCloseHandle(h3);
		if (h2) WinHttpCloseHandle(h2);
		if (h1) WinHttpCloseHandle(h1);
	};

	HINTERNET connect = WinHttpConnect(session, L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
	if (!connect) {
		close_handles(session, nullptr, nullptr);
		error_out = "WinHttpConnect failed";
		return false;
	}

	HINTERNET request = WinHttpOpenRequest(
		connect, L"GET",
		L"/yt-dlp/yt-dlp/releases/latest/download/yt-dlp.exe",
		nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
		WINHTTP_FLAG_SECURE);
	if (!request) {
		close_handles(session, connect, nullptr);
		error_out = "WinHttpOpenRequest failed";
		return false;
	}

	DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
	WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

	if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
				WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
	    !WinHttpReceiveResponse(request, nullptr)) {
		close_handles(session, connect, request);
		error_out = "Failed to download yt-dlp.exe from GitHub";
		return false;
	}

	DWORD status_code = 0;
	DWORD sc_size = sizeof(status_code);
	WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
			    WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &sc_size,
			    WINHTTP_NO_HEADER_INDEX);
	if (status_code != 200) {
		close_handles(session, connect, request);
		error_out = "GitHub returned HTTP " + std::to_string(status_code);
		return false;
	}

	uint64_t expected_len = 0;
	wchar_t cl_buf[64] = {};
	DWORD cl_size = sizeof(cl_buf);
	if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH,
				WINHTTP_HEADER_NAME_BY_INDEX, cl_buf, &cl_size,
				WINHTTP_NO_HEADER_INDEX)) {
		try {
			expected_len = std::stoull(std::wstring(cl_buf));
		} catch (...) {
			expected_len = 0;
		}
	}

	std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
	if (!ofs) {
		close_handles(session, connect, request);
		error_out = "Could not open temporary file for yt-dlp.exe";
		return false;
	}

	std::vector<char> buf(65536);
	size_t total = 0;
	bool saw_mz_header = false;
	bool transfer_error = false;
	auto last_notify = std::chrono::steady_clock::now() - std::chrono::seconds(1);

	while (true) {
		if (cancel_flag.load()) {
			ofs.close();
			fs::remove(tmp_path, ec);
			close_handles(session, connect, request);
			error_out = "Cancelled";
			return false;
		}
		DWORD avail = 0;
		if (!WinHttpQueryDataAvailable(request, &avail)) {
			transfer_error = true;
			error_out = "Network error while downloading yt-dlp.exe";
			break;
		}
		if (avail == 0)
			break;
		DWORD to_read = static_cast<DWORD>(std::min<size_t>(avail, buf.size()));
		DWORD read_n = 0;
		if (!WinHttpReadData(request, buf.data(), to_read, &read_n)) {
			transfer_error = true;
			error_out = "Connection interrupted while downloading yt-dlp.exe";
			break;
		}
		if (read_n == 0)
			break;
		if (total == 0 && read_n >= 2) {
			saw_mz_header = (buf[0] == 'M' && buf[1] == 'Z');
		}
		ofs.write(buf.data(), static_cast<std::streamsize>(read_n));
		if (!ofs) {
			transfer_error = true;
			error_out = "Disk write failed while saving yt-dlp.exe";
			break;
		}
		total += read_n;
		auto now = std::chrono::steady_clock::now();
		if (now - last_notify >= std::chrono::milliseconds(150)) {
			last_notify = now;
			notify("Downloading yt-dlp (" + format_bytes(total) + ")...");
		}
	}

	ofs.flush();
	bool stream_ok = ofs.good();
	ofs.close();
	close_handles(session, connect, request);

	if (transfer_error || !stream_ok) {
		fs::remove(tmp_path, ec);
		if (error_out.empty())
			error_out = "Failed writing downloaded yt-dlp.exe";
		return false;
	}
	if (!saw_mz_header || total < 1024 * 1024 ||
	    (expected_len > 0 && static_cast<uint64_t>(total) != expected_len)) {
		fs::remove(tmp_path, ec);
		error_out = "Downloaded yt-dlp.exe failed integrity check (incomplete or invalid binary)";
		return false;
	}

	if (!MoveFileExW(tmp_path.c_str(), dst_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
		DWORD err = GetLastError();
		fs::remove(tmp_path, ec);
		if (err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED) {
			error_out = "yt-dlp.exe is currently in use by an active download. Wait for downloads to finish and retry.";
		} else {
			error_out = "Failed to install downloaded yt-dlp.exe (Win32 error " +
				    std::to_string(err) + ")";
		}
		return false;
	}

	notify("Updated yt-dlp (" + format_bytes(total) + ")");
	return true;
#else
	fs::path tmp_path = dir / "yt-dlp.tmp";
	fs::path dst_path = dir / "yt-dlp";

	std::string curl_exe = search_in_path("curl");
	if (curl_exe.empty()) {
		error_out = "curl was not found on this system. Install curl or yt-dlp manually.";
		return false;
	}

#ifdef __APPLE__
	const std::string dl_url = "https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp_macos";
#else
	const std::string dl_url = "https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp_linux";
#endif

	notify("Downloading latest yt-dlp from GitHub...");
	std::vector<std::string> args = {
		"-fSL",
		"--connect-timeout",
		"15",
		"--max-time",
		"180",
		"-o",
		tmp_path.string(),
		dl_url,
	};
	auto should_cancel = [&]() -> bool { return cancel_flag.load(std::memory_order_relaxed); };
	ProcessResult pr = run_process_to_ram(curl_exe, args, {}, "", "", 1024 * 1024, 0,
					      should_cancel, nullptr, nullptr);
	if (pr.cancelled) {
		fs::remove(tmp_path, ec);
		error_out = "Cancelled";
		return false;
	}
	if (pr.exit_code != 0) {
		fs::remove(tmp_path, ec);
		error_out = "Failed to download yt-dlp from GitHub (curl exit " +
			    std::to_string(pr.exit_code) + ")";
		return false;
	}

	auto sz = fs::file_size(tmp_path, ec);
	if (ec || sz < 1024 * 1024) {
		fs::remove(tmp_path, ec);
		error_out = "Downloaded yt-dlp failed integrity check (incomplete binary)";
		return false;
	}

	::chmod(tmp_path.c_str(), 0755);
	fs::rename(tmp_path, dst_path, ec);
	if (ec) {
		fs::remove(tmp_path, ec);
		error_out = "Failed to install downloaded yt-dlp: " + ec.message();
		return false;
	}

	notify("Updated yt-dlp (" + format_bytes(static_cast<size_t>(sz)) + ")");
	return true;
#endif
}

} // namespace ramreact
