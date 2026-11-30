/**
 * @file src/quality/quality_controller.h
 * @brief Smart Quality Auto: adapts bitrate, FEC, pacing, FPS, resolution and encoder preset to the
 *        measured network conditions, favouring latency over visual quality.
 *
 * Design (see APOLLO_LL_PLAN.md, section 2.3):
 *  - Fast loop (every tick, ~100 ms): AIMD on the wire bitrate (video + FEC) driven by queueing
 *    delay, loss and socket back-pressure. Bitrate is the cheap actuator: NVENC can change it on the
 *    fly without an IDR frame. The controller never lets the bitrate exceed what the link carries,
 *    so queues stay empty and latency stays low.
 *  - Slow loop (every second): picks the resolution/FPS "rung" so that the current bitrate still
 *    gives enough bits per pixel, and the encoder preset from the host encode time. Those actuators
 *    cost an IDR frame, so they use hysteresis and a minimum interval.
 *
 * The controller is a pure state machine: time is injected and decisions are returned, which keeps
 * it deterministic and unit testable.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

// local includes
#include "network_monitor.h"

namespace quality {
  enum class mode_e : uint8_t {
    off = 0,  ///< Fixed parameters (stock behaviour)
    balanced = 1,  ///< Latency first, but keeps more quality headroom
    aggressive = 2,  ///< Absolute latency priority ("Aggressive Low Latency")
  };

  enum class reason_e : uint8_t {
    steady = 0,
    delay = 1,
    loss = 2,
    backpressure = 3,
    encoder_load = 4,
    probe_up = 5,
    startup = 6,
  };

  enum class codec_e : uint8_t {
    h264,
    hevc,
    av1,
  };

  std::string_view to_string(mode_e mode);
  std::string_view to_string(reason_e reason);
  std::optional<mode_e> mode_from_string(std::string_view str);

  /// One step of the quality ladder.
  struct rung_t {
    double scale;  ///< Resolution scale relative to the client resolution
    int fps_divisor;  ///< FPS = client FPS / divisor (integer divisors avoid judder)
  };

  /// Tunables of a mode.
  struct profile_t {
    double headroom;  ///< Fraction of the estimated capacity the wire bitrate may use
    double q_delay_hi_ms;  ///< Queueing delay that counts as congestion
    double slope_hi_us_per_s;  ///< OWD trendline slope that counts as congestion
    double loss_hi;  ///< Pre-FEC loss that counts as congestion
    double md_factor;  ///< Multiplicative decrease on congestion
    double severe_md_factor;  ///< Multiplicative decrease on unrecoverable loss / huge queue
    double ai_frac_per_s;  ///< Additive increase, fraction of the current bitrate per second
    std::chrono::milliseconds inc_hold;  ///< No increase for this long after a decrease
    std::chrono::milliseconds ladder_down_hold;  ///< Bits-per-pixel must stay low this long before stepping down
    std::chrono::milliseconds ladder_up_hold;  ///< No congestion for this long before stepping up
    std::chrono::milliseconds min_rung_interval;  ///< Minimum time between two IDR-causing changes
    int fec_base;  ///< FEC percentage without loss
    int fec_max;
    int preset_min;  ///< Fastest preset level (1 = NVENC P1)
    int preset_max;  ///< Slowest preset level allowed in this mode
    std::vector<rung_t> ladder;  ///< Ordered from best quality to most degraded
  };

  const profile_t &profile_for(mode_e mode);

  /// Session constraints, mostly coming from the client request and the host configuration.
  struct limits_t {
    int client_width = 1920;
    int client_height = 1080;
    int client_fps = 60;
    int max_video_kbps = 20000;  ///< Encoder bitrate negotiated at session start (ceiling)
    int min_video_kbps = 3000;
    int min_fps = 30;
    int min_height = 540;
    bool dynamic_resolution = false;  ///< Client decoder supports mid-stream resolution decreases
    bool dynamic_fec = true;
    int fec_min = 5;
    int fec_max = 50;
    bool adaptive_pacing = true;
    bool adaptive_preset = true;
    int default_fec_percent = 20;  ///< config::stream.fec_percentage
    int configured_preset = 4;  ///< Preset level from the host configuration (1..7)
    codec_e codec = codec_e::hevc;
  };

  /// Change bitrate and/or FPS without recreating the encoder.
  struct rate_cmd_t {
    int video_kbps;
    int fps;
  };

  /// Recreate the encoder (costs one IDR frame).
  struct reinit_cmd_t {
    int width;
    int height;
    int fps;
    int preset;  ///< Abstract preset level, 1 = fastest
    int video_kbps;
  };

  struct decision_t {
    std::optional<rate_cmd_t> rate;
    std::optional<reinit_cmd_t> reinit;
    int fec_percent = 20;
    int pacing_mbps = 800;
    bool state_changed = false;  ///< Something user visible changed (send QUALITY_STATE)
  };

  /// Snapshot for the client overlay / web UI.
  struct state_t {
    mode_e mode = mode_e::off;
    reason_e reason = reason_e::startup;
    int video_kbps = 0;
    int wire_kbps = 0;
    int capacity_kbps = 0;
    int fec_percent = 0;
    int pacing_mbps = 0;
    int width = 0;
    int height = 0;
    int fps = 0;
    int rung = 0;
    int preset = 0;
    double loss_pre_fec = 0;
    double q_delay_ms = 0;
    double rtt_ms = 0;
    double processing_ms_p95 = 0;
    bool using_client_reports = false;
  };

  class controller_t {
  public:
    controller_t(mode_e mode, const limits_t &limits, time_point now);

    /**
     * @brief Run one control step. Call every ~100 ms with the monitor's latest window.
     */
    decision_t tick(const window_t &w, time_point now);

    /**
     * @brief Switch mode during the session. Switching to `off` restores the negotiated settings.
     */
    void set_mode(mode_e mode, time_point now);

    /**
     * @brief Update limits from a QUALITY_SET message (0 = keep the current value).
     */
    void update_limits(int min_fps, int min_height, int max_video_kbps);

    state_t state() const;

    mode_e mode() const {
      return mode_;
    }

    /// Preset level the encoder should be created with at session start (avoids an early reinit).
    int initial_preset() const {
      return preset_;
    }

    /// Initial encoder bitrate (aggressive mode starts with some headroom).
    int initial_video_kbps() const;

    // Ladder geometry (public for tests and logging)
    std::size_t rung_count() const {
      return ladder_.size();
    }

    int rung_width(std::size_t idx) const;
    int rung_height(std::size_t idx) const;
    int rung_fps(std::size_t idx) const;

    /// Bits per pixel per frame needed for an acceptable picture at low-latency settings.
    static double bpp_floor(codec_e codec);

  private:
    void build_ladder();
    double ceiling_wire_kbps() const;
    double min_wire_kbps() const;
    double frame_interval_ms() const;
    void slow_tick(const window_t &w, time_point now, decision_t &d);
    int clamp_preset(int preset) const;

    mode_e mode_;
    const profile_t *profile_;
    limits_t limits_;
    int negotiated_max_video_kbps_;  ///< Upper bound for update_limits()
    bool restore_pending_ = false;  ///< Switched to `off`: emit a decision restoring the negotiated settings
    std::vector<rung_t> ladder_;

    // Fast loop state
    double wire_kbps_;
    double video_kbps_;
    double applied_video_kbps_;
    double breakpoint_kbps_ = 0;  ///< Wire bitrate at which congestion last started
    int fec_percent_;
    int pacing_mbps_ = 800;
    int over_ticks_ = 0;  ///< Consecutive ticks with delay over the threshold
    reason_e reason_ = reason_e::startup;
    time_point start_;
    time_point last_tick_;
    time_point last_decrease_;
    time_point last_overuse_;

    // Slow loop state
    time_point last_slow_;
    time_point last_rung_change_;
    std::optional<time_point> below_since_;
    std::size_t rung_ = 0;
    int preset_;
    int applied_fps_;

    // Last window (for state())
    window_t last_window_;
    state_t last_published_;
  };
}  // namespace quality
