#pragma once

#include "ram-media-buffer.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace ramreact {

enum class PlayerState {
	None,
	Playing,
	Paused,
	Stopped,
	Ended,
	Error
};

enum class PixelFormat {
	I420,
	NV12,
	I422,
	I444,
	BGRA
};

enum class ColorSpace {
	BT601,
	BT709
};

struct DecodedVideoFrame {
	uint32_t width = 0;
	uint32_t height = 0;
	PixelFormat format = PixelFormat::I420;
	ColorSpace color_space = ColorSpace::BT709;
	bool full_range = false;
	const uint8_t *data[4] = {};
	uint32_t linesize[4] = {};
	uint64_t timestamp_ns = 0;
};

struct DecodedAudioFrame {
	const uint8_t *data[2] = {}; // Planar float32 stereo (L, R)
	uint32_t frames = 0;
	uint32_t sample_rate = 48000;
	uint64_t timestamp_ns = 0;
};

struct PlayerCallbacks {
	std::function<uint64_t()> get_time_ns;
	std::function<void(const DecodedVideoFrame &)> on_video_frame;
	std::function<void(const DecodedAudioFrame &)> on_audio_frame;
	std::function<void()> on_clear_frame;
	std::function<void(PlayerState)> on_state_changed;
};

class RamPlayer {
public:
	explicit RamPlayer(PlayerCallbacks callbacks);
	~RamPlayer();

	RamPlayer(const RamPlayer &) = delete;
	RamPlayer &operator=(const RamPlayer &) = delete;

	// Load an in-RAM (pre-calculated or compressed) or temporary-file media buffer.
	bool load(std::shared_ptr<const RamMediaBuffer> buffer, bool auto_play = true);

	// Stop playback, clear the displayed frame, and release our reference to the media buffer.
	void unload();

	void play();
	void pause();
	void set_paused(bool paused);
	void stop();
	void restart();
	void seek_ms(int64_t target_ms);
	// Signal active slider drag so scrubbing renders silent 60fps video frames and resumes on release.
	void set_scrubbing(bool active);
	void set_speed(double speed); // Clamped to [0.25, 2.0]
	void set_loop(bool loop);
	void set_clear_on_stop(bool clear);

	PlayerState state() const noexcept { return state_.load(std::memory_order_acquire); }
	int64_t duration_ms() const noexcept { return duration_ms_.load(std::memory_order_acquire); }
	int64_t position_ms() const noexcept;
	double speed() const noexcept { return speed_.load(std::memory_order_acquire); }
	bool looping() const noexcept { return loop_.load(std::memory_order_acquire); }
	uint32_t width() const noexcept { return width_.load(std::memory_order_acquire); }
	uint32_t height() const noexcept { return height_.load(std::memory_order_acquire); }
	bool has_media() const noexcept;

private:
	void decode_loop(std::shared_ptr<const RamMediaBuffer> buffer, bool start_playing);
	void decode_loop_precomputed(std::shared_ptr<const PrecomputedMedia> pre, bool start_playing);
	void decode_loop_stream(std::shared_ptr<const RamMediaBuffer> buffer, bool start_playing);
	void stop_thread_locked();
	void set_state(PlayerState s);
	uint64_t now_ns() const;

	PlayerCallbacks cb_;

	std::mutex lifecycle_mtx_; // Serializes load() / unload() / destructor
	mutable std::mutex mtx_;
	std::condition_variable cv_;
	std::thread worker_;

	// Control commands polled by worker thread
	bool quit_flag_ = false;
	bool want_playing_ = false;
	bool want_stop_ = false;
	bool seek_pending_ = false;
	int64_t seek_target_ms_ = 0;
	bool scrubbing_ = false;
	bool speed_changed_ = false;
	double pending_speed_ = 1.0;
	std::atomic<bool> cmd_pending_{false};

	std::shared_ptr<const RamMediaBuffer> current_buffer_;

	// Lock-free readable status
	std::atomic<PlayerState> state_{PlayerState::None};
	std::atomic<int64_t> duration_ms_{0};
	std::atomic<int64_t> position_ms_{0};
	std::atomic<double> speed_{1.0};
	std::atomic<bool> loop_{false};
	std::atomic<bool> clear_on_stop_{true};
	std::atomic<uint32_t> width_{0};
	std::atomic<uint32_t> height_{0};

	// For smooth position interpolation while playing
	std::atomic<uint64_t> pos_anchor_wall_ns_{0};
	std::atomic<int64_t> pos_anchor_media_ms_{0};
};

} // namespace ramreact
