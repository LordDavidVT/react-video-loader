#pragma once

#include <atomic>
#include <functional>
#include <string>

namespace ramreact {

enum class AutoCookieSource {
	None,
	FirefoxBrowser,  // Existing Firefox cookies via yt-dlp --cookies-from-browser firefox
	DownloadsImport, // Auto-imported recent valid Netscape YouTube cookies.txt from Downloads
	BrowserSignIn,   // Captured via one-time sign-in in normal Chromium browser window
};

struct DetectedBrowserInfo {
	std::string default_browser_name; // "Brave", "Chrome", "Edge", "Firefox", "Vivaldi", "Opera"
	std::string default_prog_id;      // Raw HKCU UserChoice ProgId
	bool has_firefox_profile = false;
	std::string chromium_exe_utf8;    // Preferred installed Chromium exe (prioritizes default browser)
	std::string chromium_name;        // Friendly name of chromium_exe_utf8
};

struct AutoCookieResult {
	bool ok = false;
	bool cancelled = false;
	AutoCookieSource source = AutoCookieSource::None;
	std::string cookies_file_utf8; // Populated for DownloadsImport / BrowserSignIn
	std::string cookies_browser;   // Populated ("firefox") for FirefoxBrowser
	int cookie_count = 0;
	std::string browser_used;
	std::string error;
};

class AutoCookieHelper {
public:
	// Inspect Windows default browser (UserChoice), Firefox profiles, and installed Chromium browsers.
	static DetectedBrowserInfo detect_user_browsers();

	// Detect an installed Chromium-based browser, prioritizing the user's Windows default browser.
	static std::string find_chromium_browser(std::string *friendly_name_out = nullptr);

	// Validate whether a Netscape cookies.txt file contains non-expired YouTube auth cookies.
	static bool validate_netscape_youtube_cookies(const std::string &file_utf8,
						      int *cookie_count_out = nullptr);

	// Scan the user's Downloads folder for a recent, valid Netscape YouTube cookies.txt file.
	// Skips any file whose contents are byte-identical to `existing_cookies_utf8`.
	static std::string find_youtube_cookies_in_downloads(
		const std::string &existing_cookies_utf8 = "",
		int *cookie_count_out = nullptr);

	// Smart 3-stage auto-setup:
	//   1. Silent Firefox detection via documented `yt-dlp --cookies-from-browser firefox`
	//   2. Silent auto-import of a recent valid Netscape YouTube cookies.txt from Downloads
	//   3. Fallback ONLY when Windows/Chromium blocks reading existing cookies:
	//      opens a normal full-sized window of the user's detected Chromium browser for a
	//      one-time YouTube sign-in, captures cookies via official CDP, saves & closes cleanly.
	static AutoCookieResult run_smart_youtube_cookie_setup(
		const std::string &yt_dlp_exe_utf8,
		const std::string &profile_dir_utf8,
		const std::string &output_cookies_utf8,
		const std::atomic<bool> &cancel_flag,
		const std::atomic<bool> &force_save_now,
		const std::function<void(const std::string &status)> &status_cb,
		const std::function<void(const std::string &browser_name)> &on_browser_fallback_cb =
			nullptr);

	// Headless self-test of the WinHTTP CDP client against the detected Chromium browser.
	static bool self_test_cdp_headless(std::string &detail_out);
};

} // namespace ramreact
