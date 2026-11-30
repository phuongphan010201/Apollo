/**
 * @file tests/unit/test_quality_controller.cpp
 * @brief Test src/quality (Smart Quality Auto) against simulated network traces.
 */
// standard includes
#include <cmath>
#include <cstring>
#include <vector>

// lib includes
#include <gtest/gtest.h>
#include <moonlight-common-c/src/ApolloExt.h>

// local includes
#include <src/quality/network_monitor.h>
#include <src/quality/quality_controller.h>

using namespace quality;
using namespace std::chrono_literals;

namespace {
  /**
   * @brief Bottleneck link with a FIFO queue (e.g. a Wi-Fi AP) used to drive the controller.
   */
  struct sim_link_t {
    double capacity_kbps = 150000;
    double base_rtt_ms = 3;
    double max_queue_ms = 150;  ///< Queue size before tail drop (bufferbloat)
    double random_loss = 0;  ///< Additional random loss, 0..1
    double rtt_noise_ms = 0;  ///< Peak to peak jitter added to the RTT
    bool client_reports = true;  ///< Apollo-LL client (OWD + goodput) vs stock client (RTT only)
    bool report_capacity = false;

    double queue_bits = 0;
    double prev_q_ms = 0;
    int tick = 0;

    window_t step(double send_kbps, double dt) {
      window_t w;
      w.duration_s = dt;

      const double in_bits = send_kbps * 1000 * dt;
      const double out_bits = capacity_kbps * 1000 * dt;
      queue_bits = std::max(0.0, queue_bits + in_bits - out_bits);
      const double max_bits = capacity_kbps * 1000 * max_queue_ms / 1000;
      double dropped = 0;
      if (queue_bits > max_bits) {
        dropped = queue_bits - max_bits;
        queue_bits = max_bits;
      }

      const double q_ms = queue_bits / (capacity_kbps * 1000) * 1000;
      const double noise = rtt_noise_ms * ((tick++ % 2) ? 0.5 : -0.5);
      const double loss = std::clamp((in_bits > 0 ? dropped / in_bits : 0) + random_loss, 0.0, 1.0);

      w.rtt_valid = true;
      w.rtt_ms = base_rtt_ms + q_ms + std::max(0.0, noise);
      w.rtt_min_ms = base_rtt_ms;
      w.q_delay_ms = std::max(0.0, q_ms + noise);
      w.q_delay_from_owd = client_reports;
      w.owd_slope_us_per_s = client_reports ? (q_ms - prev_q_ms) / dt * 1000.0 : 0;
      prev_q_ms = q_ms;

      w.data_packets_sent = (uint32_t) (in_bits / (1392 * 8));
      w.data_packets_lost = (uint32_t) std::lround(w.data_packets_sent * loss);
      w.loss_pre_fec = loss;
      w.loss_pre_fec_p95 = loss;
      w.frames_sent = 6;
      w.frames_unrecoverable = loss > 0.15 ? 1 : 0;
      w.sent_kbps = send_kbps;
      w.has_client_report = client_reports;
      w.goodput_kbps = client_reports ? std::min(send_kbps, capacity_kbps) * (1 - loss) : 0;
      w.capacity_kbps = report_capacity ? capacity_kbps : 0;
      w.processing_ms_p95 = 3;
      return w;
    }
  };

  /**
   * @brief Applies controller decisions the way the encoder/broadcast threads would.
   */
  struct harness_t {
    controller_t ctl;
    sim_link_t link;
    time_point now;
    int video_kbps;
    int fps;
    int width;
    int height;
    int fec = 20;
    int reinits = 0;
    int geometry_changes = 0;
    double max_q_ms_after_settle = 0;

    harness_t(mode_e mode, const limits_t &limits, time_point start):
        ctl {mode, limits, start},
        now {start},
        video_kbps {ctl.initial_video_kbps()},
        fps {limits.client_fps},
        width {limits.client_width},
        height {limits.client_height} {
    }

    void run(std::chrono::milliseconds duration) {
      const auto end = now + duration;
      while (now < end) {
        const double send_kbps = video_kbps * (1.0 + fec / 100.0);
        now += 100ms;
        auto w = link.step(send_kbps, 0.1);
        auto d = ctl.tick(w, now);
        fec = d.fec_percent;
        if (d.rate) {
          video_kbps = d.rate->video_kbps;
          fps = d.rate->fps;
        }
        if (d.reinit) {
          reinits++;
          if (d.reinit->width != width || d.reinit->height != height) {
            geometry_changes++;
          }
          width = d.reinit->width;
          height = d.reinit->height;
          fps = d.reinit->fps;
          video_kbps = d.reinit->video_kbps;
        }
      }
    }

    double wire_kbps() const {
      return video_kbps * (1.0 + fec / 100.0);
    }

    double queue_ms() const {
      return link.queue_bits / (link.capacity_kbps * 1000) * 1000;
    }
  };

  limits_t make_limits(int w = 1920, int h = 1080, int fps = 60, int max_kbps = 80000, bool dyn_res = true) {
    limits_t l;
    l.client_width = w;
    l.client_height = h;
    l.client_fps = fps;
    l.max_video_kbps = max_kbps;
    l.min_video_kbps = 3000;
    l.min_fps = 30;
    l.min_height = 540;
    l.dynamic_resolution = dyn_res;
    l.configured_preset = 4;
    l.codec = codec_e::hevc;
    return l;
  }

  const time_point T0 = time_point {} + 1000s;
}  // namespace

TEST(QualityController, CleanLanKeepsFullQuality) {
  harness_t h {mode_e::balanced, make_limits(), T0};
  h.run(30s);

  EXPECT_EQ(h.video_kbps, 80000);
  EXPECT_EQ(h.width, 1920);
  EXPECT_EQ(h.height, 1080);
  EXPECT_EQ(h.fps, 60);
  EXPECT_EQ(h.geometry_changes, 0);
  EXPECT_LT(h.queue_ms(), 1.0);
}

TEST(QualityController, AggressiveStartsWithHeadroomAndFastPreset) {
  controller_t ctl {mode_e::aggressive, make_limits(), T0};
  EXPECT_EQ(ctl.initial_video_kbps(), 68000);  // 85 % of 80 Mbps
  EXPECT_LE(ctl.initial_preset(), 2);
}

TEST(QualityController, CapacityDropDrainsQueueQuickly) {
  for (auto mode : {mode_e::balanced, mode_e::aggressive}) {
    harness_t h {mode, make_limits(1920, 1080, 60, 80000), T0};
    h.link.capacity_kbps = 150000;
    h.run(10s);

    // Wi-Fi degrades: 150 -> 30 Mbps
    h.link.capacity_kbps = 30000;
    h.run(1500ms);
    EXPECT_LE(h.wire_kbps(), 30000 * 1.05) << to_string(mode);

    h.run(1500ms);
    EXPECT_LT(h.queue_ms(), 10.0) << to_string(mode);

    // Stays stable afterwards: queue near empty, no stall-inducing loss
    double worst = 0;
    for (int i = 0; i < 100; i++) {
      h.run(100ms);
      worst = std::max(worst, h.queue_ms());
    }
    EXPECT_LT(worst, mode == mode_e::aggressive ? 15.0 : 25.0) << to_string(mode);
  }
}

TEST(QualityController, CapacityRecoveryConverges) {
  harness_t h {mode_e::balanced, make_limits(1920, 1080, 60, 80000), T0};
  h.link.capacity_kbps = 30000;
  h.run(10s);
  EXPECT_LT(h.wire_kbps(), 32000);

  h.link.capacity_kbps = 200000;
  h.run(20s);
  EXPECT_GE(h.video_kbps, 0.9 * 80000);
}

TEST(QualityController, LowBandwidthStepsDownResolutionThenFps) {
  // 1080p120 HEVC squeezed into ~8 Mbps: bits per pixel far below the floor
  harness_t h {mode_e::aggressive, make_limits(1920, 1080, 120, 100000), T0};
  h.link.capacity_kbps = 8000;
  h.run(40s);

  EXPECT_GT(h.geometry_changes, 0);
  EXPECT_LT(h.height, 1080);
  EXPECT_GE(h.height, 540);  // min_height
  EXPECT_EQ(h.height % 8, 0);
  EXPECT_EQ(h.width % 8, 0);
  // Aggressive keeps the full FPS until the smallest resolution is reached
  if (h.height > 540) {
    EXPECT_EQ(h.fps, 120);
  }
  EXPECT_LT(h.queue_ms(), 15.0);
}

TEST(QualityController, StockClientNeverChangesResolution) {
  // No APOLLO_CFF_DYNAMIC_RESOLUTION and no client reports (stock Moonlight/Artemis)
  harness_t h {mode_e::balanced, make_limits(1920, 1080, 60, 50000, false), T0};
  h.link.client_reports = false;
  h.link.capacity_kbps = 4000;
  h.run(60s);

  EXPECT_EQ(h.geometry_changes, 0);
  EXPECT_EQ(h.width, 1920);
  EXPECT_EQ(h.height, 1080);
  EXPECT_EQ(h.fps, 30);  // FPS step is still allowed (60 / 2)
  EXPECT_LE(h.wire_kbps(), 4000 * 1.1);
}

TEST(QualityController, RandomLossRaisesFecNotResolution) {
  harness_t h {mode_e::balanced, make_limits(), T0};
  h.link.random_loss = 0.02;  // 2 % loss without congestion
  h.run(20s);

  EXPECT_GT(h.fec, 15);  // above the balanced base
  EXPECT_EQ(h.geometry_changes, 0);
  EXPECT_GE(h.video_kbps, 0.75 * 80000);
}

TEST(QualityController, JitterDoesNotCauseOscillation) {
  harness_t h {mode_e::balanced, make_limits(), T0};
  h.link.client_reports = false;
  h.link.rtt_noise_ms = 4;  // well below the 8 ms balanced threshold
  h.run(60s);

  EXPECT_EQ(h.reinits, 0);
  EXPECT_EQ(h.video_kbps, 80000);
}

TEST(QualityController, EncoderOverloadSelectsFasterPreset) {
  auto limits = make_limits(3840, 2160, 120, 150000);
  limits.configured_preset = 2;
  controller_t ctl {mode_e::aggressive, limits, T0};
  EXPECT_EQ(ctl.initial_preset(), 2);

  window_t w;
  w.duration_s = 0.1;
  w.processing_ms_p95 = 6.5;  // > 50 % of the 8.3 ms frame interval at 120 fps
  std::optional<reinit_cmd_t> reinit;
  auto now = T0;
  for (int i = 0; i < 60 && !reinit; i++) {
    now += 100ms;
    auto d = ctl.tick(w, now);
    if (d.reinit) {
      reinit = d.reinit;
    }
  }
  ASSERT_TRUE(reinit.has_value());
  EXPECT_EQ(reinit->preset, 1);
  EXPECT_EQ(reinit->width, 3840);
}

TEST(QualityController, SwitchingOffRestoresNegotiatedSettings) {
  harness_t h {mode_e::aggressive, make_limits(1920, 1080, 60, 80000), T0};
  h.link.capacity_kbps = 5000;
  h.run(30s);
  ASSERT_LT(h.video_kbps, 80000);

  h.ctl.set_mode(mode_e::off, h.now);
  h.link.capacity_kbps = 200000;
  h.run(500ms);
  EXPECT_EQ(h.video_kbps, 80000);
  EXPECT_EQ(h.width, 1920);
  EXPECT_EQ(h.height, 1080);
  EXPECT_EQ(h.fps, 60);
  EXPECT_EQ(h.fec, 20);
}

TEST(QualityController, CapacityEstimateCapsProbing) {
  harness_t h {mode_e::balanced, make_limits(1920, 1080, 60, 150000), T0};
  h.link.capacity_kbps = 60000;
  h.link.report_capacity = true;
  h.run(20s);
  // Balanced headroom = 80 % of the measured capacity
  EXPECT_LE(h.wire_kbps(), 60000 * 0.8 * 1.02);
  EXPECT_LT(h.queue_ms(), 1.0);
}

TEST(QualityController, LadderRespectsLimits) {
  auto limits = make_limits(2400, 1080, 120, 50000);
  limits.min_height = 720;
  limits.min_fps = 60;
  controller_t ctl {mode_e::aggressive, limits, T0};
  for (std::size_t i = 0; i < ctl.rung_count(); i++) {
    EXPECT_GE(ctl.rung_height(i), 720);
    EXPECT_GE(ctl.rung_fps(i), 60);
    EXPECT_EQ(ctl.rung_width(i) % 8, i == 0 ? 0 : 0);
  }
  EXPECT_EQ(ctl.rung_width(0), 2400);
  EXPECT_EQ(ctl.rung_height(0), 1080);
}

// -------------------------------------------------------------------------------------------
// network_monitor_t
// -------------------------------------------------------------------------------------------

TEST(NetworkMonitor, ParsesBigEndianFecStatus) {
  // frame 0x01020304, total data 10, parity 4, received data 7, parity 4
  const uint8_t raw[21] = {
    0x01, 0x02, 0x03, 0x04,  // frameIndex
    0, 0, 0, 0, 0, 0,  // seq numbers
    0, 10,  // totalData
    0, 4,  // totalParity
    0, 7,  // recvData
    0, 4,  // recvParity
    20, 0, 1
  };
  auto s = fec_status_t::parse(raw, sizeof(raw));
  ASSERT_TRUE(s.has_value());
  EXPECT_EQ(s->frame_index, 0x01020304u);
  EXPECT_EQ(s->total_data_packets, 10);
  EXPECT_EQ(s->received_data_packets, 7);
  EXPECT_FALSE(s->unrecoverable());  // 7 + 4 >= 10

  EXPECT_FALSE(fec_status_t::parse(raw, 20).has_value());
}

TEST(NetworkMonitor, LossFromFecStatusAndRtt) {
  network_monitor_t m {T0};
  auto now = T0;
  for (int i = 0; i < 6; i++) {
    m.on_frame_sent({.frame_index = i, .wire_bytes = 100000, .data_packets = 50, .parity_packets = 10, .processing_ms = 4}, now);
  }
  fec_status_t lost;
  lost.total_data_packets = 50;
  lost.received_data_packets = 20;
  lost.total_parity_packets = 10;
  lost.received_parity_packets = 5;  // 25 < 50 -> unrecoverable
  m.on_fec_status(lost, now);
  m.on_rtt(3, 0.5, now);
  now += 50ms;
  m.on_rtt(9, 1, now);
  now += 50ms;

  auto w = m.aggregate(now);
  EXPECT_EQ(w.frames_sent, 6u);
  EXPECT_EQ(w.data_packets_sent, 300u);
  EXPECT_EQ(w.data_packets_lost, 30u);
  EXPECT_NEAR(w.loss_pre_fec, 0.1, 1e-9);
  EXPECT_EQ(w.frames_unrecoverable, 1u);
  EXPECT_DOUBLE_EQ(w.rtt_ms, 9);
  EXPECT_DOUBLE_EQ(w.rtt_min_ms, 3);
  EXPECT_DOUBLE_EQ(w.q_delay_ms, 6);
  EXPECT_NEAR(w.sent_kbps, 6 * 100000 * 8 / 1000.0 / 0.1, 1);
  EXPECT_DOUBLE_EQ(w.processing_ms_p95, 4);

  // Counters reset
  auto w2 = m.aggregate(now + 100ms);
  EXPECT_EQ(w2.frames_sent, 0u);
  EXPECT_EQ(w2.data_packets_lost, 0u);
}

TEST(NetworkMonitor, ClientReportTakesPrecedence) {
  APOLLO_NET_REPORT raw {};
  raw.version = APOLLO_EXT_VERSION;
  raw.flags = APOLLO_NET_REPORT_FLAG_WIFI;
  raw.intervalMs = 100;
  raw.rttUs = 2500;
  raw.owdQueueUs = 1200;
  raw.owdSlopeUsPerS = 450;
  raw.jitterUs = 800;
  raw.goodputKbps = 42000;
  raw.capacityKbps = 310000;
  raw.dataPktsTotal = 400;
  raw.dataPktsLost = 4;
  raw.wifiLinkMbps = 866;
  raw.wifiRssiDbm = -55;

  auto r = client_report_t::parse(&raw, sizeof(raw));
  ASSERT_TRUE(r.has_value());
  EXPECT_TRUE(r->on_wifi);

  // Newer clients may append fields: larger payloads must be accepted
  std::vector<uint8_t> bigger(sizeof(raw) + 16, 0);
  std::memcpy(bigger.data(), &raw, sizeof(raw));
  EXPECT_TRUE(client_report_t::parse(bigger.data(), bigger.size()).has_value());

  // Unknown major version is ignored
  raw.version = 99;
  EXPECT_FALSE(client_report_t::parse(&raw, sizeof(raw)).has_value());

  network_monitor_t m {T0};
  m.on_client_report(*r, T0);
  auto w = m.aggregate(T0 + 100ms);
  EXPECT_TRUE(w.has_client_report);
  EXPECT_TRUE(w.q_delay_from_owd);
  EXPECT_NEAR(w.q_delay_ms, 1.2, 1e-9);
  EXPECT_NEAR(w.loss_pre_fec, 0.01, 1e-9);
  EXPECT_DOUBLE_EQ(w.capacity_kbps, 310000);
  EXPECT_EQ(w.wifi_link_mbps, 866);

  // Stale reports are ignored
  auto w2 = m.aggregate(T0 + 2s);
  EXPECT_FALSE(w2.has_client_report);
}
