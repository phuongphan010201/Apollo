/**
 * @file src/quality/network_monitor.cpp
 * @brief Definitions for the Smart Quality telemetry accumulator.
 */
// standard includes
#include <algorithm>
#include <cstring>
#include <vector>

// lib includes
#include <moonlight-common-c/src/ApolloExt.h>

// local includes
#include "network_monitor.h"

namespace quality {
  namespace {
    uint16_t be16(const uint8_t *p) {
      return (uint16_t) ((p[0] << 8) | p[1]);
    }

    uint32_t be32(const uint8_t *p) {
      return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
    }

    template<class Deque>
    void drop_older_than(Deque &q, time_point limit) {
      while (!q.empty() && q.front().first < limit) {
        q.pop_front();
      }
    }
  }  // namespace

  std::optional<fec_status_t> fec_status_t::parse(const void *data, std::size_t size) {
    // SS_FRAME_FEC_STATUS (moonlight-common-c Video.h), all fields big-endian:
    //  0 frameIndex(u32) 4 highestRecvSeq(u16) 6 nextContiguousSeq(u16) 8 missingBeforeHighest(u16)
    // 10 totalData(u16) 12 totalParity(u16) 14 recvData(u16) 16 recvParity(u16)
    // 18 fecPercentage(u8) 19 multiFecBlockIndex(u8) 20 multiFecBlockCount(u8)
    constexpr std::size_t wire_size = 21;
    if (!data || size < wire_size) {
      return std::nullopt;
    }

    auto p = static_cast<const uint8_t *>(data);
    fec_status_t s;
    s.frame_index = be32(p + 0);
    s.total_data_packets = be16(p + 10);
    s.total_parity_packets = be16(p + 12);
    s.received_data_packets = be16(p + 14);
    s.received_parity_packets = be16(p + 16);

    // Reject obviously corrupt reports instead of poisoning the loss statistics
    if (s.received_data_packets > s.total_data_packets || s.received_parity_packets > s.total_parity_packets) {
      return std::nullopt;
    }
    return s;
  }

  std::optional<client_report_t> client_report_t::parse(const void *data, std::size_t size) {
    if (!data || size < sizeof(APOLLO_NET_REPORT)) {
      return std::nullopt;
    }

    APOLLO_NET_REPORT raw;
    std::memcpy(&raw, data, sizeof(raw));
    if (raw.version != APOLLO_EXT_VERSION) {
      return std::nullopt;
    }

    client_report_t r;
    r.interval_ms = raw.intervalMs;
    r.rtt_ms = raw.rttUs / 1000.0;
    r.rtt_var_ms = raw.rttVarUs / 1000.0;
    r.jitter_ms = raw.jitterUs / 1000.0;
    r.owd_slope_us_per_s = raw.owdSlopeUsPerS;
    r.owd_queue_ms = raw.owdQueueUs / 1000.0;
    r.goodput_kbps = raw.goodputKbps;
    r.capacity_kbps = raw.capacityKbps;
    r.data_pkts_total = raw.dataPktsTotal;
    r.data_pkts_lost = std::min(raw.dataPktsLost, raw.dataPktsTotal);
    r.frames_received = raw.framesReceived;
    r.frames_lost_net = raw.framesLostNet;
    r.frames_dropped_client = raw.framesDroppedClient;
    r.decode_ms = raw.decodeUsP50x10 / 10.0;
    r.render_queue_depth = raw.renderQueueDepth;
    r.audio_out_latency_ms = raw.audioOutLatencyMs;
    r.wifi_link_mbps = raw.wifiLinkMbps;
    r.wifi_rssi_dbm = raw.wifiRssiDbm;
    r.on_wifi = raw.flags & APOLLO_NET_REPORT_FLAG_WIFI;
    r.bt_audio = raw.flags & APOLLO_NET_REPORT_FLAG_BT_AUDIO;
    return r;
  }

  void network_monitor_t::sliding_min_t::push(time_point t, double v) {
    while (!q_.empty() && q_.back().second >= v) {
      q_.pop_back();
    }
    q_.emplace_back(t, v);
  }

  std::optional<double> network_monitor_t::sliding_min_t::get(time_point now) {
    drop_older_than(q_, now - span_);
    if (q_.empty()) {
      return std::nullopt;
    }
    return q_.front().second;
  }

  double network_monitor_t::percentile(std::deque<std::pair<time_point, double>> &samples, time_point now, std::chrono::milliseconds span, double p) {
    drop_older_than(samples, now - span);
    if (samples.empty()) {
      return 0;
    }

    std::vector<double> v;
    v.reserve(samples.size());
    for (auto &s : samples) {
      v.push_back(s.second);
    }
    auto idx = (std::size_t) std::clamp<double>(p * (v.size() - 1) + 0.5, 0, v.size() - 1);
    std::nth_element(v.begin(), v.begin() + idx, v.end());
    return v[idx];
  }

  network_monitor_t::network_monitor_t(time_point now):
      window_start_ {now} {
  }

  void network_monitor_t::on_frame_sent(const frame_sent_t &frame, time_point now) {
    std::lock_guard lg {mtx_};
    win_wire_bytes_ += frame.wire_bytes;
    win_data_sent_ += frame.data_packets;
    win_frames_sent_++;
    win_send_blocked_max_ms_ = std::max(win_send_blocked_max_ms_, frame.send_blocked_ms);
    if (frame.processing_ms > 0) {
      processing_hist_.emplace_back(now, frame.processing_ms);
    }
  }

  void network_monitor_t::on_fec_status(const fec_status_t &status, time_point) {
    std::lock_guard lg {mtx_};
    // Only data shards are counted: parity shards that arrive after the frame was finalized are
    // not reported by the client, so their loss count would be meaningless (lower bound).
    win_data_lost_ += status.total_data_packets - status.received_data_packets;
    if (status.unrecoverable()) {
      win_unrecoverable_++;
    }
  }

  void network_monitor_t::on_idr_request(time_point) {
    std::lock_guard lg {mtx_};
    win_idr_++;
  }

  void network_monitor_t::on_rfi_request(time_point) {
    std::lock_guard lg {mtx_};
    win_rfi_++;
  }

  void network_monitor_t::on_rtt(double rtt_ms, double rtt_var_ms, time_point now) {
    std::lock_guard lg {mtx_};
    if (rtt_ms <= 0) {
      return;
    }
    rtt_ms_ = rtt_ms;
    rtt_var_ms_ = rtt_var_ms;
    rtt_min_.push(now, rtt_ms);
  }

  void network_monitor_t::on_client_report(const client_report_t &report, time_point now) {
    std::lock_guard lg {mtx_};
    report_ = report;
    report_time_ = now;
    win_report_data_total_ += report.data_pkts_total;
    win_report_data_lost_ += report.data_pkts_lost;
    win_report_frames_lost_ += report.frames_lost_net;
    if (report.rtt_ms > 0) {
      // The client RTT is refreshed every 100 ms by its reliable periodic ping, which makes it a
      // better sample than the host side ENet estimate.
      rtt_ms_ = report.rtt_ms;
      rtt_var_ms_ = report.rtt_var_ms;
      rtt_min_.push(now, report.rtt_ms);
    }
  }

  window_t network_monitor_t::aggregate(time_point now) {
    std::lock_guard lg {mtx_};

    window_t w;
    w.duration_s = std::max(0.001, std::chrono::duration<double>(now - window_start_).count());

    // --- RTT and queueing delay ---
    if (rtt_ms_) {
      w.rtt_valid = true;
      w.rtt_ms = *rtt_ms_;
      w.rtt_var_ms = rtt_var_ms_;
      w.rtt_min_ms = rtt_min_.get(now).value_or(*rtt_ms_);
      w.q_delay_ms = std::max(0.0, w.rtt_ms - w.rtt_min_ms);
    }

    const bool report_fresh = report_ && now - report_time_ <= report_max_age;
    if (report_fresh) {
      w.has_client_report = true;
      w.q_delay_ms = report_->owd_queue_ms;
      w.q_delay_from_owd = true;
      w.owd_slope_us_per_s = report_->owd_slope_us_per_s;
      w.jitter_ms = report_->jitter_ms;
      w.goodput_kbps = report_->goodput_kbps;
      w.capacity_kbps = report_->capacity_kbps;
      w.decode_ms = report_->decode_ms;
      w.audio_out_latency_ms = report_->audio_out_latency_ms;
      w.wifi_link_mbps = report_->wifi_link_mbps;
      w.wifi_rssi_dbm = report_->wifi_rssi_dbm;
    } else {
      w.jitter_ms = rtt_var_ms_;
    }

    // --- Loss: prefer the client's sequence-number based count, fall back to FEC status ---
    w.frames_sent = win_frames_sent_;
    w.idr_requests = win_idr_;
    w.rfi_requests = win_rfi_;
    if (report_fresh && win_report_data_total_ > 0) {
      w.data_packets_sent = win_report_data_total_;
      w.data_packets_lost = win_report_data_lost_;
      w.frames_unrecoverable = std::max(win_unrecoverable_, win_report_frames_lost_);
    } else {
      w.data_packets_sent = win_data_sent_;
      w.data_packets_lost = std::min(win_data_lost_, win_data_sent_ ? win_data_sent_ : win_data_lost_);
      w.frames_unrecoverable = win_unrecoverable_;
    }
    w.loss_pre_fec = w.data_packets_sent ? std::clamp((double) w.data_packets_lost / w.data_packets_sent, 0.0, 1.0) : 0.0;
    if (w.data_packets_sent > 0) {
      loss_hist_.emplace_back(now, w.loss_pre_fec);
    }
    w.loss_pre_fec_p95 = percentile(loss_hist_, now, std::chrono::seconds {2}, 0.95);

    // --- Throughput / host load ---
    w.sent_kbps = win_wire_bytes_ * 8.0 / 1000.0 / w.duration_s;
    w.send_blocked_ms_max = win_send_blocked_max_ms_;
    w.processing_ms_p95 = percentile(processing_hist_, now, std::chrono::seconds {1}, 0.95);

    // --- Reset per-window counters ---
    window_start_ = now;
    win_wire_bytes_ = 0;
    win_data_sent_ = 0;
    win_frames_sent_ = 0;
    win_data_lost_ = 0;
    win_unrecoverable_ = 0;
    win_idr_ = 0;
    win_rfi_ = 0;
    win_send_blocked_max_ms_ = 0;
    win_report_data_total_ = 0;
    win_report_data_lost_ = 0;
    win_report_frames_lost_ = 0;

    return w;
  }
}  // namespace quality
