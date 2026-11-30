/**
 * @file src/quality/quality_controller.cpp
 * @brief Definitions for the Smart Quality Auto controller.
 */
// standard includes
#include <algorithm>
#include <cmath>

// local includes
#include "quality_controller.h"

namespace quality {
  using namespace std::chrono_literals;

  std::string_view to_string(mode_e mode) {
    switch (mode) {
      case mode_e::off:
        return "off";
      case mode_e::balanced:
        return "balanced";
      case mode_e::aggressive:
        return "aggressive";
    }
    return "unknown";
  }

  std::string_view to_string(reason_e reason) {
    switch (reason) {
      case reason_e::steady:
        return "steady";
      case reason_e::delay:
        return "delay";
      case reason_e::loss:
        return "loss";
      case reason_e::backpressure:
        return "backpressure";
      case reason_e::encoder_load:
        return "encoder_load";
      case reason_e::probe_up:
        return "probe_up";
      case reason_e::startup:
        return "startup";
    }
    return "unknown";
  }

  std::optional<mode_e> mode_from_string(std::string_view str) {
    if (str == "off" || str == "0" || str == "disabled") {
      return mode_e::off;
    }
    if (str == "balanced" || str == "1") {
      return mode_e::balanced;
    }
    if (str == "aggressive" || str == "2") {
      return mode_e::aggressive;
    }
    return std::nullopt;
  }

  const profile_t &profile_for(mode_e mode) {
    // Aggressive Low Latency: small queueing tolerance, big headroom, fastest preset, keeps FPS
    // until the lowest resolution is reached (dropping FPS adds frame-interval latency).
    static const profile_t aggressive {
      .headroom = 0.65,
      .q_delay_hi_ms = 3,
      .slope_hi_us_per_s = 300,
      .loss_hi = 0.02,
      .md_factor = 0.80,
      .severe_md_factor = 0.65,
      .ai_frac_per_s = 0.05,
      .inc_hold = 3s,
      .ladder_down_hold = 1500ms,
      .ladder_up_hold = 10s,
      .min_rung_interval = 3s,
      .fec_base = 10,
      .fec_max = 40,
      .preset_min = 1,
      .preset_max = 2,
      .ladder = {{1.0, 1}, {0.83, 1}, {0.67, 1}, {0.5, 1}, {0.5, 2}},
    };

    // Balanced: still latency first, but tolerates a bit more queueing and keeps sharper images
    // by halving the FPS before the lowest resolution.
    static const profile_t balanced {
      .headroom = 0.80,
      .q_delay_hi_ms = 8,
      .slope_hi_us_per_s = 800,
      .loss_hi = 0.05,
      .md_factor = 0.85,
      .severe_md_factor = 0.70,
      .ai_frac_per_s = 0.08,
      .inc_hold = 2s,
      .ladder_down_hold = 3s,
      .ladder_up_hold = 8s,
      .min_rung_interval = 3s,
      .fec_base = 15,
      .fec_max = 50,
      .preset_min = 1,
      .preset_max = 5,
      .ladder = {{1.0, 1}, {0.83, 1}, {0.67, 1}, {0.67, 2}, {0.5, 2}},
    };

    return mode == mode_e::aggressive ? aggressive : balanced;
  }

  double controller_t::bpp_floor(codec_e codec) {
    // Empirical floors for game content with low-latency CBR (P1-P4, no B-frames, no lookahead).
    // Below these values blocking becomes very visible; tune with VMAF on your content.
    switch (codec) {
      case codec_e::h264:
        return 0.10;
      case codec_e::hevc:
        return 0.07;
      case codec_e::av1:
        return 0.06;
    }
    return 0.10;
  }

  controller_t::controller_t(mode_e mode, const limits_t &limits, time_point now):
      mode_ {mode},
      profile_ {&profile_for(mode)},
      limits_ {limits},
      negotiated_max_video_kbps_ {limits.max_video_kbps},
      start_ {now},
      last_tick_ {now},
      last_decrease_ {},
      last_overuse_ {now},
      last_slow_ {now},
      last_rung_change_ {now},
      applied_fps_ {limits.client_fps} {
    limits_.min_video_kbps = std::min(limits_.min_video_kbps, limits_.max_video_kbps);
    build_ladder();

    if (mode_ == mode_e::off || !limits_.dynamic_fec) {
      fec_percent_ = limits_.default_fec_percent;
    } else {
      fec_percent_ = std::clamp(profile_->fec_base, limits_.fec_min, std::min(limits_.fec_max, profile_->fec_max));
    }

    preset_ = (mode_ == mode_e::off || !limits_.adaptive_preset) ? limits_.configured_preset : clamp_preset(limits_.configured_preset);

    video_kbps_ = initial_video_kbps();
    applied_video_kbps_ = video_kbps_;
    wire_kbps_ = video_kbps_ * (1.0 + fec_percent_ / 100.0);
  }

  int controller_t::initial_video_kbps() const {
    if (mode_ == mode_e::aggressive) {
      return std::max(limits_.min_video_kbps, (int) std::lround(limits_.max_video_kbps * 0.85));
    }
    return limits_.max_video_kbps;
  }

  void controller_t::build_ladder() {
    ladder_.clear();
    const int min_h = std::min(limits_.min_height, limits_.client_height);
    const int min_f = std::min(limits_.min_fps, limits_.client_fps);

    for (auto r : profile_->ladder) {
      if (!limits_.dynamic_resolution) {
        r.scale = 1.0;  // The client can't follow resolution changes: keep only the FPS steps
      }

      const int h = r.scale >= 1.0 ? limits_.client_height : ((int) (limits_.client_height * r.scale) & ~7);
      const int f = std::max(1, (limits_.client_fps + r.fps_divisor / 2) / r.fps_divisor);
      if (h < min_h || f < min_f) {
        continue;
      }
      if (!ladder_.empty() && ladder_.back().scale == r.scale && ladder_.back().fps_divisor == r.fps_divisor) {
        continue;
      }
      ladder_.push_back(r);
    }

    if (ladder_.empty()) {
      ladder_.push_back({1.0, 1});
    }
    rung_ = std::min(rung_, ladder_.size() - 1);
  }

  int controller_t::rung_width(std::size_t idx) const {
    const auto &r = ladder_[std::min(idx, ladder_.size() - 1)];
    if (r.scale >= 1.0) {
      return limits_.client_width;
    }
    return std::max(64, (int) (limits_.client_width * r.scale) & ~7);
  }

  int controller_t::rung_height(std::size_t idx) const {
    const auto &r = ladder_[std::min(idx, ladder_.size() - 1)];
    if (r.scale >= 1.0) {
      return limits_.client_height;
    }
    return std::max(64, (int) (limits_.client_height * r.scale) & ~7);
  }

  int controller_t::rung_fps(std::size_t idx) const {
    const auto &r = ladder_[std::min(idx, ladder_.size() - 1)];
    return std::max(1, (limits_.client_fps + r.fps_divisor / 2) / r.fps_divisor);
  }

  double controller_t::ceiling_wire_kbps() const {
    return limits_.max_video_kbps * (1.0 + fec_percent_ / 100.0);
  }

  double controller_t::min_wire_kbps() const {
    return limits_.min_video_kbps * (1.0 + fec_percent_ / 100.0);
  }

  double controller_t::frame_interval_ms() const {
    return 1000.0 / rung_fps(rung_);
  }

  int controller_t::clamp_preset(int preset) const {
    // Never go slower than what the user configured, nor outside the mode's range.
    const int hi = std::max(profile_->preset_min, std::min(profile_->preset_max, limits_.configured_preset));
    return std::clamp(preset, profile_->preset_min, hi);
  }

  void controller_t::set_mode(mode_e mode, time_point now) {
    if (mode == mode_) {
      return;
    }

    const auto previous = mode_;
    mode_ = mode;
    profile_ = &profile_for(mode);
    build_ladder();

    if (mode_ == mode_e::off) {
      // Back to the negotiated, fixed settings
      fec_percent_ = limits_.default_fec_percent;
      pacing_mbps_ = 800;
      video_kbps_ = limits_.max_video_kbps;
      wire_kbps_ = ceiling_wire_kbps();
      restore_pending_ = true;
    } else {
      if (previous == mode_e::off && limits_.dynamic_fec) {
        fec_percent_ = std::clamp(profile_->fec_base, limits_.fec_min, std::min(limits_.fec_max, profile_->fec_max));
      }
      wire_kbps_ = std::min(wire_kbps_, ceiling_wire_kbps());
      over_ticks_ = 0;
      below_since_.reset();
      // Allow the slow loop to adjust the preset/rung right away for the new profile
      last_rung_change_ = now - profile_->min_rung_interval;
    }
    reason_ = reason_e::steady;
  }

  void controller_t::update_limits(int min_fps, int min_height, int max_video_kbps) {
    if (min_fps > 0) {
      limits_.min_fps = min_fps;
    }
    if (min_height > 0) {
      limits_.min_height = min_height;
    }
    if (max_video_kbps > 0) {
      limits_.max_video_kbps = std::clamp(max_video_kbps, limits_.min_video_kbps, negotiated_max_video_kbps_);
      wire_kbps_ = std::min(wire_kbps_, ceiling_wire_kbps());
    }
    build_ladder();
  }

  decision_t controller_t::tick(const window_t &w, time_point now) {
    decision_t d;
    last_window_ = w;
    const double dt = std::clamp(std::chrono::duration<double>(now - last_tick_).count(), 0.01, 0.5);
    last_tick_ = now;

    if (mode_ == mode_e::off) {
      if (restore_pending_) {
        restore_pending_ = false;
        const int fps = limits_.client_fps;
        if (rung_ != 0 || preset_ != limits_.configured_preset) {
          rung_ = 0;
          preset_ = limits_.configured_preset;
          d.reinit = reinit_cmd_t {limits_.client_width, limits_.client_height, fps, preset_, limits_.max_video_kbps};
        } else {
          d.rate = rate_cmd_t {limits_.max_video_kbps, fps};
        }
        applied_video_kbps_ = limits_.max_video_kbps;
        applied_fps_ = fps;
        d.state_changed = true;
        last_published_ = state();
      }
      d.fec_percent = fec_percent_;
      d.pacing_mbps = pacing_mbps_;
      return d;
    }

    const auto &P = *profile_;
    const bool warmup = now - start_ < 2s;
    const double hi = P.q_delay_hi_ms;

    // ---------------------------------------------------------------------------------------
    // 1. Classify the network state
    // ---------------------------------------------------------------------------------------
    bool delay_now;
    if (w.q_delay_from_owd) {
      // Precise OWD from the client: a rising trend is the earliest congestion signal
      delay_now = w.q_delay_ms > hi || (w.owd_slope_us_per_s > P.slope_hi_us_per_s && w.q_delay_ms > 0.5 * hi);
    } else {
      // Coarse ENet RTT (ms resolution): only trust it once the 10 s minimum is established
      delay_now = w.rtt_valid && !warmup && w.q_delay_ms > hi;
    }
    over_ticks_ = delay_now ? over_ticks_ + 1 : 0;
    const bool huge_queue = delay_now && w.q_delay_ms > 3 * hi;
    const bool delay_over = over_ticks_ >= 2 || huge_queue;

    // Clients request an IDR frame while the decoder starts, ignore those
    const bool loss_events = w.frames_unrecoverable > 0 || w.rfi_requests > 0 || (!warmup && w.idr_requests > 0);
    const bool loss_over = w.loss_pre_fec > P.loss_hi || loss_events;
    const bool backpressure = w.send_blocked_ms_max > std::max(2.0, 0.25 * frame_interval_ms());

    const bool overuse = delay_over || loss_over || backpressure;
    const bool severe = w.frames_unrecoverable > 0 || huge_queue;
    const bool underuse = !overuse && w.q_delay_ms < 0.5 * hi && w.loss_pre_fec < 0.25 * P.loss_hi;
    if (overuse) {
      last_overuse_ = now;
    }

    // ---------------------------------------------------------------------------------------
    // 2. Wire bitrate (video + FEC): AIMD that remembers where congestion started
    // ---------------------------------------------------------------------------------------
    double ceiling = ceiling_wire_kbps();
    if (w.capacity_kbps > 0) {
      ceiling = std::min(ceiling, P.headroom * w.capacity_kbps);
    }
    if (w.wifi_link_mbps > 0) {
      // PHY rate -> real UDP goodput is roughly 60 % on 802.11ac/ax
      ceiling = std::min(ceiling, P.headroom * 0.6 * w.wifi_link_mbps * 1000.0);
    }
    if (w.wifi_rssi_dbm < -70) {
      ceiling *= 0.7;  // Weak signal: be pre-emptively conservative
    }
    ceiling = std::max(ceiling, min_wire_kbps());

    const auto rtt_gap = std::chrono::duration_cast<clock::duration>(std::chrono::duration<double, std::milli>(2.0 * w.rtt_ms));
    const auto min_decrease_gap = std::max<clock::duration>(200ms, rtt_gap);

    if (overuse && now - last_decrease_ >= min_decrease_gap) {
      double target = wire_kbps_ * (severe ? P.severe_md_factor : P.md_factor);

      // When the link (not the content) limits us, never ask for more than what actually arrived.
      // App-limited windows (static desktop) would otherwise slash the bitrate for no reason.
      const bool link_limited = w.sent_kbps >= 0.8 * wire_kbps_;
      if (link_limited) {
        const double delivered = w.goodput_kbps > 0 ? w.goodput_kbps : w.sent_kbps * (1.0 - w.loss_pre_fec);
        if (delivered > 0) {
          target = std::min(target, 0.9 * delivered);
        }
      }

      breakpoint_kbps_ = breakpoint_kbps_ > 0 ? 0.7 * breakpoint_kbps_ + 0.3 * wire_kbps_ : wire_kbps_;
      wire_kbps_ = std::max(target, min_wire_kbps());
      last_decrease_ = now;
      reason_ = loss_over ? reason_e::loss : (backpressure ? reason_e::backpressure : reason_e::delay);
    } else if (underuse && now - last_decrease_ >= P.inc_hold && wire_kbps_ < ceiling) {
      // Far below the last breaking point: ramp faster. Close to it: probe gently.
      const bool near_breakpoint = breakpoint_kbps_ > 0 && wire_kbps_ >= 0.85 * breakpoint_kbps_;
      const double rate = near_breakpoint ? P.ai_frac_per_s : 2.0 * P.ai_frac_per_s;
      wire_kbps_ = std::min(ceiling, wire_kbps_ * (1.0 + rate * dt));
      reason_ = reason_e::probe_up;
    } else if (!overuse && wire_kbps_ >= ceiling * 0.999) {
      reason_ = reason_e::steady;
    }

    // The ceiling can drop without congestion (capacity estimate, RSSI): follow it pre-emptively
    wire_kbps_ = std::min(wire_kbps_, ceiling);

    // ---------------------------------------------------------------------------------------
    // 3. FEC: recovering a loss with parity costs no round trip, unlike an IDR request
    // ---------------------------------------------------------------------------------------
    if (limits_.dynamic_fec) {
      const int fec_hi = std::max(0, std::min(limits_.fec_max, P.fec_max));
      const int base = std::clamp(P.fec_base, std::min(limits_.fec_min, fec_hi), fec_hi);
      // Loss that comes with a growing queue (or socket back-pressure) is congestion: parity would
      // only add more traffic to a saturated link. Only random loss (no queueing) is worth FEC.
      const bool congestion_loss = delay_now || backpressure;
      const int target = congestion_loss ? base : std::clamp((int) std::lround(base + 4.0 * w.loss_pre_fec_p95 * 100.0), base, fec_hi);
      if (target >= fec_percent_) {
        fec_percent_ = target;  // Increase immediately
      } else {
        // Decrease quickly under congestion, one point per tick otherwise (avoids flapping)
        fec_percent_ = std::max(target, fec_percent_ - (congestion_loss ? 5 : 1));
      }
    }

    // ---------------------------------------------------------------------------------------
    // 4. Encoder bitrate = wire budget minus FEC overhead
    // ---------------------------------------------------------------------------------------
    video_kbps_ = std::clamp(wire_kbps_ / (1.0 + fec_percent_ / 100.0), (double) limits_.min_video_kbps, (double) limits_.max_video_kbps);

    // ---------------------------------------------------------------------------------------
    // 5. Pacing: spread frame bursts at the link rate so the AP queue does not overflow
    // ---------------------------------------------------------------------------------------
    if (limits_.adaptive_pacing && w.capacity_kbps > 0) {
      pacing_mbps_ = std::clamp((int) std::lround(1.1 * w.capacity_kbps / 1000.0), 50, 800);
    } else {
      pacing_mbps_ = 800;
    }

    // ---------------------------------------------------------------------------------------
    // 6. Emit the bitrate change (ignore < 3 % changes to avoid encoder churn)
    // ---------------------------------------------------------------------------------------
    if (std::abs(video_kbps_ - applied_video_kbps_) > 0.03 * applied_video_kbps_) {
      d.rate = rate_cmd_t {(int) std::lround(video_kbps_), applied_fps_};
      applied_video_kbps_ = video_kbps_;
    }

    // ---------------------------------------------------------------------------------------
    // 7. Slow loop: ladder + preset
    // ---------------------------------------------------------------------------------------
    if (now - last_slow_ >= 1s) {
      slow_tick(w, now, d);
      last_slow_ = now;
    }

    d.fec_percent = fec_percent_;
    d.pacing_mbps = pacing_mbps_;

    // Tell the client when something it displays changed meaningfully
    const auto s = state();
    const auto &p = last_published_;
    d.state_changed = s.mode != p.mode || s.rung != p.rung || s.preset != p.preset || s.fps != p.fps ||
                      s.fec_percent != p.fec_percent || s.reason != p.reason ||
                      std::abs(s.video_kbps - p.video_kbps) > 0.05 * std::max(1, p.video_kbps);
    if (d.state_changed) {
      last_published_ = s;
    }
    return d;
  }

  void controller_t::slow_tick(const window_t &w, time_point now, decision_t &d) {
    const auto &P = *profile_;
    const double floor = bpp_floor(limits_.codec);
    auto bpp = [&](std::size_t idx) {
      return video_kbps_ * 1000.0 / ((double) rung_width(idx) * rung_height(idx) * rung_fps(idx));
    };

    // --- Ladder ---
    if (bpp(rung_) < floor) {
      if (!below_since_) {
        below_since_ = now;
      }
    } else {
      below_since_.reset();
    }

    // Starving: bitrate is already at the floor and the network is still congested
    const bool starving = video_kbps_ <= limits_.min_video_kbps * 1.05 && now - last_overuse_ < 1s;

    std::size_t next = rung_;
    if (rung_ + 1 < ladder_.size() && below_since_ && (now - *below_since_ >= P.ladder_down_hold || starving)) {
      next = rung_ + 1;
    } else if (rung_ > 0 && bpp(rung_ - 1) >= 1.3 * floor && now - last_overuse_ >= P.ladder_up_hold) {
      next = rung_ - 1;
    }

    // --- Preset (host encoder load) ---
    int preset = preset_;
    if (limits_.adaptive_preset) {
      preset = clamp_preset(preset);
      const double fi = 1000.0 / rung_fps(next);
      if (w.processing_ms_p95 > 0.5 * fi && preset > P.preset_min) {
        preset--;
        reason_ = reason_e::encoder_load;
      } else if (mode_ == mode_e::balanced && w.processing_ms_p95 > 0 && w.processing_ms_p95 < 0.2 * fi &&
                 now - last_overuse_ >= 30s && now - last_rung_change_ >= 30s && preset < clamp_preset(P.preset_max)) {
        preset++;  // Plenty of encoder budget: trade it for quality
      }
    }

    if (next == rung_ && preset == preset_) {
      return;
    }

    // Every change below costs an IDR (resolution/preset) or at least a visible step (FPS)
    if (now - last_rung_change_ < P.min_rung_interval) {
      return;
    }

    const bool geometry_changed = rung_width(next) != rung_width(rung_) || rung_height(next) != rung_height(rung_);
    if (geometry_changed || preset != preset_) {
      d.reinit = reinit_cmd_t {rung_width(next), rung_height(next), rung_fps(next), preset, (int) std::lround(video_kbps_)};
      d.rate.reset();  // The reinit carries the bitrate
    } else {
      d.rate = rate_cmd_t {(int) std::lround(video_kbps_), rung_fps(next)};  // FPS only: no IDR needed
    }

    applied_video_kbps_ = video_kbps_;
    applied_fps_ = rung_fps(next);
    last_rung_change_ = now;
    rung_ = next;
    preset_ = preset;
    below_since_.reset();
  }

  state_t controller_t::state() const {
    state_t s;
    s.mode = mode_;
    s.reason = reason_;
    s.video_kbps = (int) std::lround(applied_video_kbps_);
    s.wire_kbps = (int) std::lround(wire_kbps_);
    s.capacity_kbps = (int) std::lround(last_window_.capacity_kbps);
    s.fec_percent = fec_percent_;
    s.pacing_mbps = pacing_mbps_;
    s.width = rung_width(rung_);
    s.height = rung_height(rung_);
    s.fps = applied_fps_;
    s.rung = (int) rung_;
    s.preset = preset_;
    s.loss_pre_fec = last_window_.loss_pre_fec;
    s.q_delay_ms = last_window_.q_delay_ms;
    s.rtt_ms = last_window_.rtt_ms;
    s.processing_ms_p95 = last_window_.processing_ms_p95;
    s.using_client_reports = last_window_.has_client_report;
    return s;
  }
}  // namespace quality
