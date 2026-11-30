/**
 * @file src/quality/network_monitor.h
 * @brief Collects network/host telemetry for Smart Quality Auto and aggregates it into windows.
 *
 * Inputs (all optional, the monitor degrades gracefully):
 *  - frames sent by the video broadcast thread (host side, always available)
 *  - SS_FRAME_FEC_STATUS messages that stock Moonlight/Artemis clients already send (0x5502)
 *  - IDR / reference-frame-invalidation requests (unrecoverable frames)
 *  - ENet RTT of the control peer
 *  - APOLLO_NET_REPORT from Apollo-LL clients (precise loss, OWD trendline, jitter, capacity)
 *
 * This file is platform agnostic and has no dependency on the rest of Apollo so it can be unit
 * tested in isolation. All entry points are thread safe: frames are reported from the video
 * broadcast thread while everything else comes from the control thread.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

namespace quality {
  using clock = std::chrono::steady_clock;
  using time_point = clock::time_point;

  /**
   * @brief Final FEC status of a frame that needed recovery or was lost (client -> host 0x5502).
   */
  struct fec_status_t {
    uint32_t frame_index = 0;
    uint16_t total_data_packets = 0;
    uint16_t received_data_packets = 0;
    uint16_t total_parity_packets = 0;
    uint16_t received_parity_packets = 0;

    /// A frame is lost when the received shards are not enough to rebuild the data shards.
    bool unrecoverable() const {
      return (uint32_t) received_data_packets + received_parity_packets < total_data_packets;
    }

    /**
     * @brief Parse the big-endian SS_FRAME_FEC_STATUS payload.
     * @return `std::nullopt` if the payload is too short.
     */
    static std::optional<fec_status_t> parse(const void *data, std::size_t size);
  };

  /**
   * @brief One video frame handed to the network by the broadcast thread.
   */
  struct frame_sent_t {
    int64_t frame_index = 0;
    uint32_t wire_bytes = 0;  ///< Payload + FEC + headers
    uint16_t data_packets = 0;
    uint16_t parity_packets = 0;
    double send_blocked_ms = 0;  ///< Time spent inside send_batch() (socket back-pressure), pacing sleeps excluded
    double processing_ms = 0;  ///< Capture -> send latency (0 if unknown, e.g. duplicated frame)
    bool idr = false;
  };

  /**
   * @brief Decoded APOLLO_NET_REPORT.
   */
  struct client_report_t {
    double interval_ms = 0;
    double rtt_ms = 0;
    double rtt_var_ms = 0;
    double jitter_ms = 0;
    double owd_slope_us_per_s = 0;
    double owd_queue_ms = 0;
    double goodput_kbps = 0;
    double capacity_kbps = 0;  ///< 0 = unknown
    uint32_t data_pkts_total = 0;
    uint32_t data_pkts_lost = 0;
    uint32_t frames_received = 0;
    uint32_t frames_lost_net = 0;
    uint32_t frames_dropped_client = 0;
    double decode_ms = 0;
    int render_queue_depth = 0;
    int audio_out_latency_ms = 0;
    int wifi_link_mbps = 0;  ///< 0 = unknown
    int wifi_rssi_dbm = 0;  ///< 0 = unknown
    bool on_wifi = false;
    bool bt_audio = false;

    /**
     * @brief Parse an APOLLO_NET_REPORT payload (accepts larger, newer payloads).
     * @return `std::nullopt` if the payload is too short or of an unknown major version.
     */
    static std::optional<client_report_t> parse(const void *data, std::size_t size);
  };

  /**
   * @brief Aggregated view of one controller tick (~100 ms).
   */
  struct window_t {
    double duration_s = 0;

    // Round trip time (ENet, host side or client side)
    bool rtt_valid = false;
    double rtt_ms = 0;
    double rtt_var_ms = 0;
    double rtt_min_ms = 0;  ///< Minimum over the last 10 s

    // Queueing delay: OWD based when the client reports it, RTT based otherwise
    double q_delay_ms = 0;
    bool q_delay_from_owd = false;
    double owd_slope_us_per_s = 0;
    double jitter_ms = 0;

    // Loss
    uint32_t data_packets_sent = 0;
    uint32_t data_packets_lost = 0;
    double loss_pre_fec = 0;  ///< This window, 0..1
    double loss_pre_fec_p95 = 0;  ///< 95th percentile of the window loss over ~2 s
    uint32_t frames_sent = 0;
    uint32_t frames_unrecoverable = 0;
    uint32_t idr_requests = 0;
    uint32_t rfi_requests = 0;

    // Throughput
    double sent_kbps = 0;  ///< What the host actually put on the wire (video + FEC)
    double goodput_kbps = 0;  ///< What reached the client, 0 = unknown
    double capacity_kbps = 0;  ///< Link capacity estimate, 0 = unknown
    double send_blocked_ms_max = 0;  ///< Worst per-frame socket back-pressure in the window

    // Host
    double processing_ms_p95 = 0;  ///< Capture -> send p95 over ~1 s

    // Client side extras (valid when has_client_report)
    bool has_client_report = false;
    double decode_ms = 0;
    int audio_out_latency_ms = 0;
    int wifi_link_mbps = 0;
    int wifi_rssi_dbm = 0;
  };

  /**
   * @brief Thread-safe telemetry accumulator.
   */
  class network_monitor_t {
  public:
    explicit network_monitor_t(time_point now);

    void on_frame_sent(const frame_sent_t &frame, time_point now);
    void on_fec_status(const fec_status_t &status, time_point now);
    void on_idr_request(time_point now);
    void on_rfi_request(time_point now);
    void on_rtt(double rtt_ms, double rtt_var_ms, time_point now);
    void on_client_report(const client_report_t &report, time_point now);

    /**
     * @brief Close the current window and return its aggregate. Resets the per-window counters.
     */
    window_t aggregate(time_point now);

    /// A client report older than this is ignored.
    static constexpr std::chrono::milliseconds report_max_age {500};

  private:
    /// Monotonic deque that answers "minimum over the last N seconds" in O(1) amortized.
    class sliding_min_t {
    public:
      explicit sliding_min_t(std::chrono::milliseconds span):
          span_ {span} {
      }

      void push(time_point t, double v);
      std::optional<double> get(time_point now);

    private:
      std::chrono::milliseconds span_;
      std::deque<std::pair<time_point, double>> q_;
    };

    static double percentile(std::deque<std::pair<time_point, double>> &samples, time_point now, std::chrono::milliseconds span, double p);

    std::mutex mtx_;
    time_point window_start_;

    // Per-window counters (reset by aggregate())
    uint64_t win_wire_bytes_ = 0;
    uint32_t win_data_sent_ = 0;
    uint32_t win_frames_sent_ = 0;
    uint32_t win_data_lost_ = 0;
    uint32_t win_unrecoverable_ = 0;
    uint32_t win_idr_ = 0;
    uint32_t win_rfi_ = 0;
    double win_send_blocked_max_ms_ = 0;

    // Client report accumulation (several reports may arrive per window)
    uint32_t win_report_data_total_ = 0;
    uint32_t win_report_data_lost_ = 0;
    uint32_t win_report_frames_lost_ = 0;

    // Latest values
    std::optional<double> rtt_ms_;
    double rtt_var_ms_ = 0;
    sliding_min_t rtt_min_ {std::chrono::seconds {10}};
    std::optional<client_report_t> report_;
    time_point report_time_ {};

    // Histories for percentiles
    std::deque<std::pair<time_point, double>> processing_hist_;
    std::deque<std::pair<time_point, double>> loss_hist_;
  };
}  // namespace quality
