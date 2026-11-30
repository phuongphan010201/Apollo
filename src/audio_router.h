/**
 * @file src/audio_router.h
 * @brief Seamless audio routing between the client and the host speakers (Apollo-LL).
 *
 * Architecture ("virtual sink + host mixer"):
 *
 *   apps -> virtual sink (Steam Streaming Speakers / config virtual_sink) -> WASAPI loopback capture
 *        -> router_t::process()
 *             +-> client path: unchanged, Opus encode -> network -> client (volume/mute on the client)
 *             +-> host path:   gain ramp -> optional delay line -> host_render_t -> real host speakers
 *
 * Changing the route only changes gains, the capture device never changes, so the stream is never
 * interrupted. This file is platform agnostic and unit tested; the WASAPI renderer lives in
 * src/platform/windows/audio_render.cpp.
 */
#pragma once

// standard includes
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

namespace audio {
  /// Which side plays the audio. Values match APOLLO_AUDIO_ROUTE_*.
  enum class route_e : uint8_t {
    both = 0,
    client_only = 1,
    host_only = 2,
  };

  std::string_view to_string(route_e route);
  std::optional<route_e> route_from_string(std::string_view str);

  /**
   * @brief Lock-free single producer / single consumer ring buffer of interleaved float frames.
   *        Producer: audio capture thread. Consumer: host render thread.
   */
  class spsc_ring_t {
  public:
    spsc_ring_t(std::size_t capacity_frames, int channels);

    /// Write up to @p frames frames, returns the number written (drops the rest when full).
    std::size_t write(const float *data, std::size_t frames);
    /// Read up to @p frames frames, returns the number read.
    std::size_t read(float *data, std::size_t frames);
    /// Discard up to @p frames frames (consumer side), returns the number discarded.
    std::size_t skip(std::size_t frames);
    std::size_t size_frames() const;

    std::size_t capacity_frames() const {
      return capacity_;
    }

    int channels() const {
      return channels_;
    }

  private:
    std::vector<float> buf_;
    std::size_t capacity_;
    int channels_;
    std::atomic<std::size_t> head_ {0};  ///< Total frames written
    std::atomic<std::size_t> tail_ {0};  ///< Total frames read
  };

  /**
   * @brief Per-frame linear gain ramp: avoids clicks when a route or volume changes.
   */
  class gain_ramp_t {
  public:
    void set_target(float gain, int ramp_frames);
    float next();

    float current() const {
      return current_;
    }

    float target() const {
      return target_;
    }

  private:
    float current_ = 1.0f;
    float target_ = 1.0f;
    float step_ = 0.0f;
    int remaining_ = 0;
  };

  /**
   * @brief Fixed delay line, used to delay the host speakers so they line up with the client.
   */
  class delay_line_t {
  public:
    void configure(int channels, int max_frames);
    /// Delay changes take effect immediately (a short discontinuity is acceptable: only happens on user action).
    void set_delay(int frames);
    void process(float *data, std::size_t frames);

    int delay_frames() const {
      return delay_;
    }

  private:
    std::vector<float> buf_;
    int channels_ = 2;
    int max_frames_ = 0;
    int delay_ = 0;
    std::size_t pos_ = 0;
  };

  /// Snapshot of the router for AUDIO_ROUTE_STATE / web UI.
  struct route_status_t {
    route_e route = route_e::both;
    int host_volume = 100;
    int host_delay_ms = 0;
    bool mixer_active = false;  ///< Capturing the virtual sink and rendering the host speakers ourselves
    bool host_render_active = false;
    int host_render_latency_ms = 0;
  };

  /**
   * @brief Process-wide audio router.
   *        `set_route()` is called from the control thread, `process()` from the capture thread.
   */
  class router_t {
  public:
    static constexpr int ramp_ms = 10;
    static constexpr int max_delay_ms = 500;

    /**
     * @brief Select the route.
     * @param host_volume 0-100, negative = keep.
     * @param host_delay_ms Extra delay for the host speakers, negative = keep.
     */
    void set_route(route_e route, int host_volume = -1, int host_delay_ms = -1);

    /**
     * @brief Split one captured block. The client path is left untouched (the caller encodes @p in);
     *        the host path is gain-ramped, delayed and handed to @p host_sink.
     * @param in Interleaved float samples.
     * @param frames Number of frames in @p in.
     * @param host_sink Receives the host speaker samples. Not called when there is no host output.
     */
    void process(const float *in, std::size_t frames, int channels, int sample_rate, const std::function<void(const float *, std::size_t)> &host_sink);

    void set_output_status(bool mixer_active, bool host_render_active, int host_render_latency_ms);
    route_status_t status() const;

    /// Reset gains/delay state between sessions (route preferences are kept).
    void reset_dsp();

  private:
    std::atomic<route_e> route_ {route_e::both};
    std::atomic<int> host_volume_ {100};
    std::atomic<int> host_delay_ms_ {0};
    std::atomic<bool> mixer_active_ {false};
    std::atomic<bool> host_render_active_ {false};
    std::atomic<int> host_render_latency_ms_ {0};

    // Capture thread state
    std::mutex dsp_mtx_;  ///< Only contended by reset_dsp()
    gain_ramp_t ramp_;
    delay_line_t delay_;
    int delay_channels_ = 0;
    std::vector<float> scratch_;
    bool ramp_initialized_ = false;
  };

  /// The process-wide router instance.
  router_t &router();
}  // namespace audio
