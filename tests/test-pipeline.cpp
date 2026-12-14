#include "ram-cookie-helper.hpp"
#include "ram-downloader.hpp"
#include "ram-media-buffer.hpp"
#include "ram-player.hpp"
#include "ram-remuxer.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

namespace fs = std::filesystem;
using namespace ramreact;

namespace {

int g_failures = 0;

void check(bool cond, const std::string &msg)
{
	if (cond) {
		std::cout << "  [PASS] " << msg << "\n";
	} else {
		std::cerr << "  [FAIL] " << msg << "\n";
		++g_failures;
	}
}

bool test_youtube_ram_pipeline(const std::string &tools_dir)
{
	std::cout << "\n=== Test 1: YouTube Dual-Stream Download -> In-RAM Remux -> Playback ===\n";

	DownloadOptions opts;
	opts.url = "https://www.youtube.com/watch?v=jNQXAC9IVRw";
	opts.max_height = 720;
	opts.bundled_tools_dir = tools_dir;

	std::atomic<bool> cancel{false};
	int progress_events = 0;

	DownloadResult res = RamDownloader::download_to_ram(
		opts, cancel, [&](const DownloadProgress &dp) {
			++progress_events;
			if (progress_events == 1 || dp.stage == RamItemStatus::Remuxing ||
			    dp.stage == RamItemStatus::Ready) {
				std::cout << "    progress: " << dp.status_text << "\n";
			}
		});

	check(res.ok, "YouTube download succeeded: " + res.error);
	if (!res.ok)
		return false;

	check(res.buffer && !res.buffer->empty(),
	      "RAM buffer populated (" + format_bytes(res.buffer->size()) + ")");
	check(res.buffer && res.buffer->is_precomputed(),
	      "RAM video pre-calculated for instant scrubbing (encoder=" +
		      (res.buffer->precomputed ? res.buffer->precomputed->encoder_used : "none") +
		      ", GOP=" +
		      std::to_string(res.buffer->precomputed ? res.buffer->precomputed->gop_size : 0) +
		      ", frames=" +
		      std::to_string(res.buffer->precomputed ? res.buffer->precomputed->frames.size() : 0) +
		      ")");
	check(res.buffer && res.buffer->bytes.empty(),
	      "Original compressed bytes freed after pre-calculation");
	check(res.metadata.title.find("Me at the zoo") != std::string::npos,
	      "Metadata title parsed: " + res.metadata.title);
	check(res.metadata.width > 0 && res.metadata.height > 0,
	      "Video dimensions probed: " + std::to_string(res.metadata.width) + "x" +
		      std::to_string(res.metadata.height));
	check(res.metadata.duration_sec > 15.0,
	      "Duration probed: " + std::to_string(res.metadata.duration_sec) + "s");
	check(progress_events > 0, "Progress callbacks fired (" + std::to_string(progress_events) + ")");

	// Exercise RamPlayer: play, pause/resume, seek while paused, 1.5x speed w/ atempo,
	// rapid scrub to end, and verify strict audio timestamp monotonicity & no late spikes!
	std::atomic<int> video_frames{0};
	std::atomic<int> audio_frames{0};
	std::atomic<int> audio_non_monotonic{0};
	std::atomic<int> audio_late_spikes{0};
	std::atomic<int> clear_calls{0};
	std::atomic<uint32_t> last_w{0};
	std::atomic<uint32_t> last_h{0};
	uint64_t prev_audio_ts = 0;

	auto steady_now_ns = []() -> uint64_t {
		return static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch())
				.count());
	};

	PlayerCallbacks cb;
	cb.get_time_ns = steady_now_ns;
	cb.on_video_frame = [&](const DecodedVideoFrame &vf) {
		++video_frames;
		last_w.store(vf.width);
		last_h.store(vf.height);
	};
	cb.on_audio_frame = [&](const DecodedAudioFrame &af) {
		if (af.frames > 0 && af.sample_rate == 48000) {
			++audio_frames;
			if (prev_audio_ts > 0 && af.timestamp_ns < prev_audio_ts)
				++audio_non_monotonic;
			prev_audio_ts = af.timestamp_ns;
			uint64_t now = steady_now_ns();
			if (af.timestamp_ns + 25000000ULL < now)
				++audio_late_spikes;
		}
	};
	cb.on_clear_frame = [&]() { ++clear_calls; };

	RamPlayer player(std::move(cb));
	bool loaded = player.load(res.buffer, true);
	check(loaded, "RamPlayer loaded RAM buffer");

	std::this_thread::sleep_for(std::chrono::milliseconds(900));
	int64_t pos_900 = player.position_ms();
	check(video_frames.load() >= 5,
	      "Decoded video frames at 1.0x (" + std::to_string(video_frames.load()) + ")");
	check(audio_frames.load() >= 5,
	      "Decoded 48kHz audio frames at 1.0x (" + std::to_string(audio_frames.load()) + ")");
	check(pos_900 >= 650 && pos_900 <= 1250,
	      "1.0x realtime pacing accurate after 900ms (pos=" + std::to_string(pos_900) + " ms)");
	check(last_w.load() > 0 && last_h.load() > 0,
	      "Output video frame size: " + std::to_string(last_w.load()) + "x" +
		      std::to_string(last_h.load()));

	// Test 1.5x speed with atempo filter
	int vf_before_speed = video_frames.load();
	int af_before_speed = audio_frames.load();
	int64_t pos_before_speed = player.position_ms();
	player.set_speed(1.5);
	std::this_thread::sleep_for(std::chrono::milliseconds(700));
	int64_t pos_after_speed = player.position_ms();
	check(video_frames.load() > vf_before_speed + 3,
	      "Decoded video frames at 1.5x speed");
	check(audio_frames.load() > af_before_speed + 3,
	      "Decoded atempo audio frames at 1.5x speed");
	check((pos_after_speed - pos_before_speed) >= 750,
	      "1.5x speed advanced media time faster than realtime (delta=" +
		      std::to_string(pos_after_speed - pos_before_speed) + " ms)");

	// Test Pause -> Resume continuity (no late audio timestamp jump!)
	player.pause();
	std::this_thread::sleep_for(std::chrono::milliseconds(150));
	check(player.state() == PlayerState::Paused, "Player entered Paused state");
	int af_before_resume = audio_frames.load();
	player.play();
	std::this_thread::sleep_for(std::chrono::milliseconds(400));
	check(audio_frames.load() > af_before_resume + 3, "Audio resumed cleanly after pause");

	// Test Pause + Rapid multi-seek while paused (live scrub preview frame!)
	player.pause();
	std::this_thread::sleep_for(std::chrono::milliseconds(120));
	check(player.state() == PlayerState::Paused, "Player re-entered Paused state");

	int vf_paused = video_frames.load();
	player.seek_ms(3000);
	player.seek_ms(6000);
	player.seek_ms(10000);
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	check(video_frames.load() > vf_paused,
	      "Rapid seek while paused emitted preview frame immediately");
	check(player.position_ms() >= 8000,
	      "Position updated after seek (" + std::to_string(player.position_ms()) + " ms)");

	// Test 20-step ultra-smooth scrubbing benchmark (simulating fast slider drag!)
	{
		player.set_scrubbing(true);
		int vf_start = video_frames.load();
		auto s0 = std::chrono::steady_clock::now();
		int64_t dur = std::max<int64_t>(1000, player.duration_ms());
		int rendered = 0;
		for (int i = 0; i < 20; ++i) {
			int64_t t_ms = (dur * ((i * 7 + 3) % 20)) / 20;
			int before = video_frames.load();
			player.seek_ms(t_ms);
			auto wait_start = std::chrono::steady_clock::now();
			while (video_frames.load() == before &&
			       std::chrono::duration_cast<std::chrono::milliseconds>(
				       std::chrono::steady_clock::now() - wait_start)
					       .count() < 100) {
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			if (video_frames.load() > before)
				++rendered;
		}
		double scrub_ms = std::chrono::duration<double, std::milli>(
					  std::chrono::steady_clock::now() - s0)
					  .count();
		double avg_ms = scrub_ms / 20.0;
		player.set_scrubbing(false);
		check(rendered >= 18 && avg_ms < 20.0,
		      "20 random scrubs rendered smoothly (" + std::to_string(rendered) +
			      "/20, avg=" + std::to_string(static_cast<int>(avg_ms)) +
			      " ms/frame, total=" + std::to_string(video_frames.load() - vf_start) +
			      " frames)");
	}

	// Test seek to very end while paused (must show final frame instead of dropping everything)
	int vf_before_end_seek = video_frames.load();
	player.seek_ms(player.duration_ms());
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	check(video_frames.load() > vf_before_end_seek,
	      "Seek to end while paused emitted final preview frame");

	check(audio_non_monotonic.load() == 0,
	      "Audio timestamps strictly monotonic (violations=" +
		      std::to_string(audio_non_monotonic.load()) + ")");
	check(audio_late_spikes.load() == 0,
	      "Zero late audio timestamp spikes (spikes=" +
		      std::to_string(audio_late_spikes.load()) + ")");

	// Test Unload + Delete (RAM release)
	player.unload();
	check(clear_calls.load() >= 1, "Unload triggered clear_frame callback");
	check(player.state() == PlayerState::None, "Player state reset to None");

	res.buffer->release();
	check(res.buffer->size() == 0, "RAM buffer released to 0 bytes");
	return true;
}

bool test_non_youtube_direct_video(const std::string &tools_dir)
{
	std::cout << "\n=== Test 2: Non-YouTube Direct MP4 URL -> In-RAM Pipeline ===\n";

	DownloadOptions opts;
	opts.url = "https://interactive-examples.mdn.mozilla.net/media/cc0-videos/flower.mp4";
	opts.max_height = 1080;
	opts.bundled_tools_dir = tools_dir;

	std::atomic<bool> cancel{false};
	DownloadResult res = RamDownloader::download_to_ram(opts, cancel, nullptr);

	check(res.ok, "Non-YouTube direct MP4 download succeeded: " + res.error);
	if (!res.ok)
		return false;

	check(res.buffer && res.buffer->size() > 100000,
	      "Direct MP4 RAM buffer size: " + format_bytes(res.buffer->size()));
	check(res.metadata.width > 0 && res.metadata.height > 0,
	      "Direct MP4 dimensions: " + std::to_string(res.metadata.width) + "x" +
		      std::to_string(res.metadata.height));

	std::atomic<int> vframes{0};
	PlayerCallbacks cb;
	cb.on_video_frame = [&](const DecodedVideoFrame &) { ++vframes; };

	RamPlayer player(std::move(cb));
	player.load(res.buffer, true);
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
	check(vframes.load() >= 3,
	      "Decoded direct MP4 frames from RAM (" + std::to_string(vframes.load()) + ")");
	player.unload();
	res.buffer->release();
	return true;
}

bool test_temp_storage_pipeline(const std::string &tools_dir)
{
	std::cout << "\n=== Test 2b: YouTube -> Temporary Storage (Zero Full-File RAM) -> Playback -> Delete ===\n";

	DownloadOptions opts;
	opts.url = "https://www.youtube.com/watch?v=jNQXAC9IVRw";
	opts.storage_mode = StorageMode::TempFile;
	opts.max_height = 720;
	opts.bundled_tools_dir = tools_dir;

	std::atomic<bool> cancel{false};
	DownloadResult res = RamDownloader::download_to_ram(opts, cancel, nullptr);

	check(res.ok, "Temp-storage YouTube download succeeded: " + res.error);
	if (!res.ok)
		return false;

	check(res.buffer && res.buffer->mode == StorageMode::TempFile,
	      "Buffer uses StorageMode::TempFile");
	check(res.buffer->ram_footprint() == 0,
	      "RAM footprint is 0 bytes in temp storage mode");
	check(res.buffer->disk_footprint() > 100000,
	      "Temp file populated on disk (" + format_bytes(res.buffer->disk_footprint()) + ")");

	std::string temp_path = res.buffer->temp_file_path;
	std::error_code ec;
	check(fs::exists(fs::u8path(temp_path), ec), "Temp file exists at: " + temp_path);

	std::atomic<int> vframes{0};
	std::atomic<int> aframes{0};
	PlayerCallbacks cb;
	cb.on_video_frame = [&](const DecodedVideoFrame &) { ++vframes; };
	cb.on_audio_frame = [&](const DecodedAudioFrame &) { ++aframes; };

	RamPlayer player(std::move(cb));
	check(player.load(res.buffer, true), "RamPlayer loaded temp-storage file");
	std::this_thread::sleep_for(std::chrono::milliseconds(700));
	check(vframes.load() >= 5,
	      "Decoded video frames from temp file (" + std::to_string(vframes.load()) + ")");
	check(aframes.load() >= 5,
	      "Decoded audio frames from temp file (" + std::to_string(aframes.load()) + ")");

	// Unload closes FFmpeg file handle; release() must delete temp file from disk
	player.unload();
	res.buffer->release();
	check(!fs::exists(fs::u8path(temp_path), ec),
	      "Temp file deleted cleanly from disk on Delete");

	// Verify no isolated per-process work_p* directories leaked
	int leaked_work_dirs = 0;
	fs::path tmp_root = fs::temp_directory_path(ec) / L"obs-ram-react";
	if (!ec && fs::exists(tmp_root, ec)) {
		for (const auto &entry : fs::directory_iterator(tmp_root, ec)) {
			if (entry.path().filename().wstring().rfind(L"work_p", 0) == 0)
				++leaked_work_dirs;
		}
	}
	check(leaked_work_dirs == 0,
	      "Zero leaked isolated work directories (" + std::to_string(leaked_work_dirs) + ")");
	return true;
}

bool test_cancellation(const std::string &tools_dir)
{
	std::cout << "\n=== Test 3: Download Cancellation ===\n";

	DownloadOptions opts;
	opts.url = "https://www.youtube.com/watch?v=jNQXAC9IVRw";
	opts.max_height = 1080;
	opts.bundled_tools_dir = tools_dir;

	std::atomic<bool> cancel{false};
	std::thread killer([&] {
		std::this_thread::sleep_for(std::chrono::milliseconds(250));
		cancel.store(true);
	});

	auto t0 = std::chrono::steady_clock::now();
	DownloadResult res = RamDownloader::download_to_ram(opts, cancel, nullptr);
	auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
			  std::chrono::steady_clock::now() - t0)
			  .count();
	killer.join();

	check(res.cancelled && !res.ok,
	      "Download cancelled cleanly in " + std::to_string(ms) + " ms");
	check(!res.buffer, "No RAM buffer retained after cancellation");
	return true;
}

bool test_plugin_dll_load(const std::string &dll_path, const std::string &obs_bin_dir)
{
#ifdef _WIN32
	std::cout << "\n=== Test 4: OBS 33 Plugin DLL Load & Export Verification ===\n";

	std::wstring w_obs_bin = fs::absolute(obs_bin_dir).make_preferred().wstring();
	SetDllDirectoryW(w_obs_bin.c_str());

	std::wstring w_dll = fs::absolute(dll_path).make_preferred().wstring();
	HMODULE h = LoadLibraryW(w_dll.c_str());
	if (!h) {
		DWORD err = GetLastError();
		check(false, "LoadLibraryW failed for " + dll_path + " (Win32 error " +
				     std::to_string(err) + ")");
		return false;
	}
	check(true, "obs-ram-react.dll loaded cleanly against OBS 33 runtime DLLs!");

	using VerFn = uint32_t (*)();
	using NameFn = const char *(*)();

	auto ver_fn = reinterpret_cast<VerFn>(GetProcAddress(h, "obs_module_ver"));
	auto name_fn = reinterpret_cast<NameFn>(GetProcAddress(h, "obs_module_name"));
	auto load_fn = GetProcAddress(h, "obs_module_load");
	auto unload_fn = GetProcAddress(h, "obs_module_unload");
	auto set_ptr_fn = GetProcAddress(h, "obs_module_set_pointer");

	check(ver_fn != nullptr, "Export obs_module_ver present");
	check(load_fn != nullptr, "Export obs_module_load present");
	check(unload_fn != nullptr, "Export obs_module_unload present");
	check(set_ptr_fn != nullptr, "Export obs_module_set_pointer present");

	if (ver_fn) {
		uint32_t v = ver_fn();
		uint32_t maj = (v >> 24) & 0xFF;
		uint32_t min = (v >> 16) & 0xFF;
		uint32_t pat = v & 0xFFFF;
		check(maj >= 30,
		      "obs_module_ver reports " + std::to_string(maj) + "." + std::to_string(min) +
			      "." + std::to_string(pat));
	}
	if (name_fn) {
		std::string nm = name_fn();
		check(nm == "React Video Loader", "obs_module_name reports: " + nm);
	}

	FreeLibrary(h);
#else
	(void)dll_path;
	(void)obs_bin_dir;
#endif
	return true;
}

} // namespace

int main(int argc, char **argv)
{
	if (argc >= 2 && std::string(argv[1]) == "--check-cookie-helper") {
		DetectedBrowserInfo info = AutoCookieHelper::detect_user_browsers();
		std::cout << "Default ProgId   : " << info.default_prog_id << "\n";
		std::cout << "Default Browser  : " << info.default_browser_name << "\n";
		std::cout << "Firefox Profile  : " << (info.has_firefox_profile ? "yes" : "no") << "\n";
		std::cout << "Chromium Browser : " << info.chromium_name << " -> " << info.chromium_exe_utf8
			  << "\n";

		if (!info.chromium_exe_utf8.empty()) {
			check(true, "Detected installed Chromium browser: " + info.chromium_name);
			if (!info.default_browser_name.empty() && info.default_browser_name != "Firefox") {
				check(info.chromium_name == info.default_browser_name,
				      "Prioritized user's default browser (" + info.default_browser_name + ")");
			}
		} else {
			std::cout << "  [INFO] No Chromium browser installed in this environment (skipping CDP test)\n";
		}

		// Unit-test Netscape YouTube cookie validator (valid, #HttpOnly_, expired, non-YT)
		fs::path tmp_dir = fs::temp_directory_path() / "obs-ram-react-cookie-test";
		std::error_code ec;
		fs::create_directories(tmp_dir, ec);
		fs::path f_valid = tmp_dir / "valid_cookies.txt";
		fs::path f_expired = tmp_dir / "expired_cookies.txt";
		fs::path f_non_yt = tmp_dir / "other_cookies.txt";

		{
			std::ofstream ofs(f_valid, std::ios::binary);
			ofs << "# Netscape HTTP Cookie File\n"
			    << ".youtube.com\tTRUE\t/\tTRUE\t4102444800\tSAPISID\tabc123\n"
			    << "#HttpOnly_.youtube.com\tTRUE\t/\tTRUE\t4102444800\tLOGIN_INFO\txyz789\n";
		}
		{
			std::ofstream ofs(f_expired, std::ios::binary);
			ofs << "# Netscape HTTP Cookie File\n"
			    << ".youtube.com\tTRUE\t/\tTRUE\t1000000000\tSAPISID\tabc123\n"
			    << ".youtube.com\tTRUE\t/\tTRUE\t1000000000\tSID\txyz789\n";
		}
		{
			std::ofstream ofs(f_non_yt, std::ios::binary);
			ofs << "# Netscape HTTP Cookie File\n"
			    << ".example.com\tTRUE\t/\tTRUE\t4102444800\tSAPISID\tabc123\n"
			    << ".example.com\tTRUE\t/\tTRUE\t4102444800\tSID\txyz789\n";
		}

		int cnt = 0;
		bool valid_ok = AutoCookieHelper::validate_netscape_youtube_cookies(f_valid.u8string(), &cnt);
		check(valid_ok && cnt == 2,
		      "Valid Netscape + #HttpOnly_ YouTube cookies accepted (count=" +
			      std::to_string(cnt) + ")");
		check(!AutoCookieHelper::validate_netscape_youtube_cookies(f_expired.u8string(), &cnt),
		      "Expired YouTube cookies rejected");
		check(!AutoCookieHelper::validate_netscape_youtube_cookies(f_non_yt.u8string(), &cnt),
		      "Non-YouTube cookies rejected");

		int dl_cnt = 0;
		std::string dl_found = AutoCookieHelper::find_youtube_cookies_in_downloads("", &dl_cnt);
		std::cout << "Downloads cookies: " << (dl_found.empty() ? "(none)" : dl_found) << "\n";

		if (!info.chromium_exe_utf8.empty()) {
			std::string cdp_detail;
			bool cdp_ok = AutoCookieHelper::self_test_cdp_headless(cdp_detail);
			check(cdp_ok, "Headless CDP self-test: " + cdp_detail);
		}

		fs::remove_all(tmp_dir, ec);
		return (g_failures == 0) ? 0 : 1;
	}

	if (argc >= 3 && std::string(argv[1]) == "--url") {
		DownloadOptions opts;
		opts.url = argv[2];
		opts.max_height = 1080;
		opts.bundled_tools_dir = (argc >= 4) ? argv[3] : ".deps/tools";
		std::atomic<bool> cancel{false};
		std::cout << "Testing URL: " << opts.url << "\n" << std::flush;
		DownloadResult res = RamDownloader::download_to_ram(
			opts, cancel, [](const DownloadProgress &dp) {
				std::cout << "  [" << static_cast<int>(dp.stage) << "] "
					  << dp.status_text << "\n" << std::flush;
			});
		if (!res.ok) {
			std::cerr << "FAILED: " << res.error << "\n";
			return 1;
		}
		std::cout << "SUCCESS: " << res.metadata.title << " ("
			  << res.metadata.width << "x" << res.metadata.height << ", "
			  << res.metadata.duration_sec << "s, "
			  << format_bytes(res.buffer->size()) << ")\n";
		if (argc >= 5 && std::string(argv[4]) == "--play") {
			auto t0 = std::chrono::steady_clock::now();
			auto now_ns = [&]() -> uint64_t {
				return static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::nanoseconds>(
						std::chrono::steady_clock::now().time_since_epoch())
						.count());
			};
			uint64_t start_ns = now_ns();
			std::atomic<int> vf_cnt{0}, af_cnt{0};
			PlayerCallbacks cb;
			cb.get_time_ns = now_ns;
			cb.on_video_frame = [&](const DecodedVideoFrame &vf) {
				int n = ++vf_cnt;
				if (n <= 20) {
					double w_ms = (now_ns() - start_ns) / 1e6;
					double ts_ms = (static_cast<int64_t>(vf.timestamp_ns) - static_cast<int64_t>(start_ns)) / 1e6;
					std::printf("  V#%02d wall=%7.1fms ts=%7.1fms (%ux%u fmt=%d)\n",
						    n, w_ms, ts_ms, vf.width, vf.height, static_cast<int>(vf.format));
				}
			};
			cb.on_audio_frame = [&](const DecodedAudioFrame &af) {
				int n = ++af_cnt;
				if (n <= 20) {
					double w_ms = (now_ns() - start_ns) / 1e6;
					double ts_ms = (static_cast<int64_t>(af.timestamp_ns) - static_cast<int64_t>(start_ns)) / 1e6;
					std::printf("  A#%02d wall=%7.1fms ts=%7.1fms (frames=%u)\n",
						    n, w_ms, ts_ms, af.frames);
				}
			};
			RamPlayer player(std::move(cb));
			player.load(res.buffer, true);
			std::this_thread::sleep_for(std::chrono::milliseconds(3000));
			std::printf("After 3000ms: V=%d A=%d pos=%lldms (precomputed=%s, GOP=%d)\n",
				    vf_cnt.load(), af_cnt.load(), static_cast<long long>(player.position_ms()),
				    res.buffer->is_precomputed() ? "YES" : "NO",
				    res.buffer->precomputed ? res.buffer->precomputed->gop_size : 0);

			// Benchmark 30 random seeks across the full 1080p video!
			player.pause();
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			auto s0 = std::chrono::steady_clock::now();
			int64_t dur = std::max<int64_t>(1000, player.duration_ms());
			int rendered = 0;
			for (int i = 0; i < 30; ++i) {
				int64_t t_ms = (dur * ((i * 11 + 5) % 30)) / 30;
				int before = vf_cnt.load();
				player.seek_ms(t_ms);
				auto ws = std::chrono::steady_clock::now();
				while (vf_cnt.load() == before &&
				       std::chrono::duration_cast<std::chrono::milliseconds>(
					       std::chrono::steady_clock::now() - ws)
						       .count() < 200) {
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				if (vf_cnt.load() > before)
					++rendered;
			}
			double total_ms = std::chrono::duration<double, std::milli>(
						  std::chrono::steady_clock::now() - s0)
						  .count();
			std::printf("30 random 1080p scrubs: %d/30 rendered in %.1f ms (avg %.2f ms/scrub = %.0f FPS!)\n",
				    rendered, total_ms, total_ms / 30.0, 30000.0 / total_ms);
			player.unload();
		}
		return 0;
	}

	std::string tools_dir = (argc > 1) ? argv[1] : ".deps/tools";
	std::string dll_path = (argc > 2) ? argv[2] : "build/Release/obs-ram-react.dll";
	std::string obs_bin = (argc > 3) ? argv[3] : "C:/Program Files/obs-studio/bin/64bit";

	std::cout << "Tools dir : " << tools_dir << "\n";
	std::cout << "Plugin DLL: " << dll_path << "\n";
	std::cout << "OBS bin   : " << obs_bin << "\n";

	test_youtube_ram_pipeline(tools_dir);
	test_non_youtube_direct_video(tools_dir);
	test_temp_storage_pipeline(tools_dir);
	test_cancellation(tools_dir);
	test_plugin_dll_load(dll_path, obs_bin);

	std::cout << "\n========================================\n";
	if (g_failures == 0) {
		std::cout << "ALL TESTS PASSED!\n";
		return 0;
	} else {
		std::cerr << g_failures << " TEST(S) FAILED!\n";
		return 1;
	}
}
