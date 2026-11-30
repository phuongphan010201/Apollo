/**
 * @file src/audio_router.cpp
 * @brief Definitions for the Apollo-LL audio router.
 */
// standard includes
#include <algorithm>
#include <cstring>

// local includes
#include "audio_router.h"

namespace audio {
  std::string_view to_string(route_e route) {
    switch (route) {
      case route_e::both:
        return "both";
      case route_e::client_only:
        return "client";
      case route_e::host_only:
        return "host";
    }
    return "unknown";
  }

  std::optional<route_e> route_from_string(std::string_view str) {
    if (str == "both" || str == "0") {
      return route_e::both;
    }
    if (str == "client" || str == "1") {
      return route_e::client_only;
    }
    if (str == "host" || str == "2") {
      return route_e::host_only;
    }
    return std::nullopt;
  }

  // ------------------------------------------------------------------------------------------
  // spsc_ring_t
  // ------------------------------------------------------------------------------------------
  spsc_ring_t::spsc_ring_t(std::size_t capacity_frames, int channels):
      buf_(capacity_frames * channels),
      capacity_ {capacity_frames},
      channels_ {channels} {
  }

  std::size_t spsc_ring_t::write(const float *data, std::size_t frames) {
    const auto head = head_.load(std::memory_order_relaxed);
    const auto tail = tail_.load(std::memory_order_acquire);
    const auto free_frames = capacity_ - (head - tail);
    frames = std::min(frames, free_frames);

    for (std::size_t i = 0; i < frames; ++i) {
      const auto idx = ((head + i) % capacity_) * channels_;
      std::memcpy(&buf_[idx], data + i * channels_, channels_ * sizeof(float));
    }
    head_.store(head + frames, std::memory_order_release);
    return frames;
  }

  std::size_t spsc_ring_t::read(float *data, std::size_t frames) {
    const auto tail = tail_.load(std::memory_order_relaxed);
    const auto head = head_.load(std::memory_order_acquire);
    frames = std::min(frames, head - tail);

    for (std::size_t i = 0; i < frames; ++i) {
      const auto idx = ((tail + i) % capacity_) * channels_;
      std::memcpy(data + i * channels_, &buf_[idx], channels_ * sizeof(float));
    }
    tail_.store(tail + frames, std::memory_order_release);
    return frames;
  }

  std::size_t spsc_ring_t::skip(std::size_t frames) {
    const auto tail = tail_.load(std::memory_order_relaxed);
    const auto head = head_.load(std::memory_order_acquire);
    frames = std::min(frames, head - tail);
    tail_.store(tail + frames, std::memory_order_release);
    return frames;
  }

  std::size_t spsc_ring_t::size_frames() const {
    return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire);
  }

  // ------------------------------------------------------------------------------------------
  // gain_ramp_t
  // ------------------------------------------------------------------------------------------
  void gain_ramp_t::set_target(float gain, int ramp_frames) {
    if (gain == target_) {
      return;
    }
    target_ = gain;
    if (ramp_frames <= 0) {
      current_ = gain;
      remaining_ = 0;
      step_ = 0;
      return;
    }
    remaining_ = ramp_frames;
    step_ = (target_ - current_) / ramp_frames;
  }

  float gain_ramp_t::next() {
    if (remaining_ > 0) {
      current_ += step_;
      if (--remaining_ == 0) {
        current_ = target_;
      }
    }
    return current_;
  }

  // ------------------------------------------------------------------------------------------
  // delay_line_t
  // ------------------------------------------------------------------------------------------
  void delay_line_t::configure(int channels, int max_frames) {
    channels_ = channels;
    max_frames_ = max_frames;
    buf_.assign((std::size_t) (max_frames + 1) * channels, 0.0f);
    pos_ = 0;
    delay_ = std::min(delay_, max_frames_);
  }

  void delay_line_t::set_delay(int frames) {
    delay_ = std::clamp(frames, 0, max_frames_);
  }

  void delay_line_t::process(float *data, std::size_t frames) {
    if (delay_ <= 0 || buf_.empty()) {
      return;
    }

    const std::size_t len = (std::size_t) max_frames_ + 1;
    for (std::size_t i = 0; i < frames; ++i) {
      const std::size_t write_idx = pos_ % len;
      const std::size_t read_idx = (pos_ + len - (std::size_t) delay_) % len;
      for (int c = 0; c < channels_; ++c) {
        buf_[write_idx * channels_ + c] = data[i * channels_ + c];
        data[i * channels_ + c] = buf_[read_idx * channels_ + c];
      }
      ++pos_;
    }
  }

  // ------------------------------------------------------------------------------------------
  // router_t
  // ------------------------------------------------------------------------------------------
  void router_t::set_route(route_e route, int host_volume, int host_delay_ms) {
    route_.store(route, std::memory_order_relaxed);
    if (host_volume >= 0) {
      host_volume_.store(std::clamp(host_volume, 0, 100), std::memory_order_relaxed);
    }
    if (host_delay_ms >= 0) {
      host_delay_ms_.store(std::clamp(host_delay_ms, 0, max_delay_ms), std::memory_order_relaxed);
    }
  }

  void router_t::process(const float *in, std::size_t frames, int channels, int sample_rate, const std::function<void(const float *, std::size_t)> &host_sink) {
    if (!host_sink || frames == 0 || channels <= 0) {
      return;
    }

    std::lock_guard lg {dsp_mtx_};

    // Target gain of the host path: muted when only the client should play
    const auto route = route_.load(std::memory_order_relaxed);
    const float target = route == route_e::client_only ? 0.0f : host_volume_.load(std::memory_order_relaxed) / 100.0f;
    if (!ramp_initialized_) {
      ramp_.set_target(target, 0);
      ramp_initialized_ = true;
    } else {
      ramp_.set_target(target, ramp_ms * sample_rate / 1000);
    }

    if (delay_channels_ != channels) {
      delay_.configure(channels, max_delay_ms * sample_rate / 1000);
      delay_channels_ = channels;
    }
    delay_.set_delay(host_delay_ms_.load(std::memory_order_relaxed) * sample_rate / 1000);

    scratch_.resize(frames * channels);
    for (std::size_t i = 0; i < frames; ++i) {
      const float g = ramp_.next();
      for (int c = 0; c < channels; ++c) {
        scratch_[i * channels + c] = in[i * channels + c] * g;
      }
    }
    delay_.process(scratch_.data(), frames);

    // Keep feeding the renderer even when silent: un-muting is then instantaneous
    host_sink(scratch_.data(), frames);
  }

  void router_t::set_output_status(bool mixer_active, bool host_render_active, int host_render_latency_ms) {
    mixer_active_.store(mixer_active, std::memory_order_relaxed);
    host_render_active_.store(host_render_active, std::memory_order_relaxed);
    host_render_latency_ms_.store(host_render_latency_ms, std::memory_order_relaxed);
  }

  route_status_t router_t::status() const {
    route_status_t s;
    s.route = route_.load(std::memory_order_relaxed);
    s.host_volume = host_volume_.load(std::memory_order_relaxed);
    s.host_delay_ms = host_delay_ms_.load(std::memory_order_relaxed);
    s.mixer_active = mixer_active_.load(std::memory_order_relaxed);
    s.host_render_active = host_render_active_.load(std::memory_order_relaxed);
    s.host_render_latency_ms = host_render_latency_ms_.load(std::memory_order_relaxed);
    return s;
  }

  void router_t::reset_dsp() {
    std::lock_guard lg {dsp_mtx_};
    ramp_initialized_ = false;
    delay_channels_ = 0;
  }

  router_t &router() {
    static router_t instance;
    return instance;
  }
}  // namespace audio
