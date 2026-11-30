/**
 * @file tests/unit/test_audio_router.cpp
 * @brief Test src/audio_router (Apollo-LL seamless audio routing).
 */
// standard includes
#include <cmath>
#include <thread>
#include <vector>

// lib includes
#include <gtest/gtest.h>

// local includes
#include <src/audio_router.h>

using namespace audio;

namespace {
  constexpr int RATE = 48000;
  constexpr int CH = 2;
  constexpr int BLOCK = 240;  // 5 ms packets

  std::vector<float> constant_block(float v) {
    return std::vector<float>(BLOCK * CH, v);
  }
}  // namespace

TEST(AudioRouter, RouteStrings) {
  EXPECT_EQ(route_from_string("both"), route_e::both);
  EXPECT_EQ(route_from_string("client"), route_e::client_only);
  EXPECT_EQ(route_from_string("host"), route_e::host_only);
  EXPECT_FALSE(route_from_string("nope").has_value());
  EXPECT_EQ(to_string(route_e::client_only), "client");
}

TEST(AudioRouter, SwitchToClientOnlyRampsWithoutClicks) {
  router_t r;
  r.set_route(route_e::both, 100, 0);

  std::vector<float> host;
  auto sink = [&](const float *d, std::size_t frames) {
    host.insert(host.end(), d, d + frames * CH);
  };

  auto block = constant_block(1.0f);
  r.process(block.data(), BLOCK, CH, RATE, sink);  // initial state, no ramp
  EXPECT_FLOAT_EQ(host.back(), 1.0f);

  host.clear();
  r.set_route(route_e::client_only);
  for (int i = 0; i < 4; i++) {
    r.process(block.data(), BLOCK, CH, RATE, sink);
  }

  // The renderer keeps receiving samples (silence) so un-muting is instantaneous
  ASSERT_EQ(host.size(), (std::size_t) 4 * BLOCK * CH);
  EXPECT_FLOAT_EQ(host.back(), 0.0f);

  // Monotonic ramp: no sample-to-sample jump larger than one ramp step (10 ms = 480 frames)
  double max_step = 0;
  for (std::size_t i = CH; i < host.size(); i += CH) {
    max_step = std::max(max_step, (double) std::abs(host[i] - host[i - CH]));
  }
  EXPECT_LE(max_step, 1.0 / 480 + 1e-6);
}

TEST(AudioRouter, HostVolumeAppliesToHostPathOnly) {
  router_t r;
  r.set_route(route_e::both, 40, 0);
  auto block = constant_block(0.5f);
  float last = -1;
  r.process(block.data(), BLOCK, CH, RATE, [&](const float *d, std::size_t frames) {
    last = d[frames * CH - 1];
  });
  EXPECT_NEAR(last, 0.2f, 1e-6);
  EXPECT_FLOAT_EQ(block.back(), 0.5f);  // client path untouched
  EXPECT_EQ(r.status().host_volume, 40);
}

TEST(AudioRouter, HostDelayLine) {
  router_t r;
  r.set_route(route_e::host_only, 100, 10);  // 10 ms = 480 frames

  std::vector<float> host;
  auto sink = [&](const float *d, std::size_t frames) {
    host.insert(host.end(), d, d + frames * CH);
  };

  // Impulse at frame 0
  std::vector<float> block(BLOCK * CH, 0.0f);
  block[0] = block[1] = 1.0f;
  r.process(block.data(), BLOCK, CH, RATE, sink);
  block[0] = block[1] = 0.0f;
  for (int i = 0; i < 3; i++) {
    r.process(block.data(), BLOCK, CH, RATE, sink);
  }

  std::size_t impulse_frame = 0;
  for (std::size_t i = 0; i < host.size(); i += CH) {
    if (host[i] > 0.5f) {
      impulse_frame = i / CH;
      break;
    }
  }
  EXPECT_EQ(impulse_frame, 480u);
}

TEST(AudioRouter, SpscRingThreaded) {
  spsc_ring_t ring {1024, CH};
  constexpr int total = 48000;
  std::vector<float> received;
  received.reserve(total * CH);

  std::thread producer([&] {
    float frame[CH];
    for (int i = 0; i < total;) {
      frame[0] = frame[1] = (float) i;
      if (ring.write(frame, 1) == 1) {
        ++i;
      } else {
        std::this_thread::yield();
      }
    }
  });

  float buf[64 * CH];
  while ((int) received.size() < total * CH) {
    auto n = ring.read(buf, 64);
    received.insert(received.end(), buf, buf + n * CH);
    if (!n) {
      std::this_thread::yield();
    }
  }
  producer.join();

  for (int i = 0; i < total; i++) {
    ASSERT_EQ(received[i * CH], (float) i);
  }
  EXPECT_EQ(ring.size_frames(), 0u);
}

TEST(AudioRouter, SpscRingDropsWhenFull) {
  spsc_ring_t ring {8, CH};
  std::vector<float> data(16 * CH, 1.0f);
  EXPECT_EQ(ring.write(data.data(), 16), 8u);
  EXPECT_EQ(ring.size_frames(), 8u);
  EXPECT_EQ(ring.skip(3), 3u);
  EXPECT_EQ(ring.size_frames(), 5u);
}
