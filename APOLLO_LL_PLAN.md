# Apollo-LL: Smart Quality Auto + Audio Routing — Phân tích & Plan implement

> Phạm vi: Windows host (Apollo) + Android client (Artemis), LAN 5 GHz.
> Commit đã phân tích: Apollo `adc5c5a`, moonlight-common-c (fork ClassicOldSong) `c999436`, Artemis `HEAD` (11/2026).
> Quy ước: `file:line` là vị trí trong commit trên; code mẫu là pseudo-code C++/C/Java, chưa compile.

---

## 0. Phân tích nhanh kiến trúc hiện tại

### 0.1 Video pipeline (host)

```
captureThread (1 per display, chia sẻ giữa các session)          video.cpp:1150
   └─ DDA/WGC capture → img_event_t (frame_timestamp)
capture_async (1 per session)                                    video.cpp:2366
   └─ while(running): make_encode_device → encode_run(...)       video.cpp:2420-2446
        (frame_nr được giữ qua các lần lặp → RFI liên tục khi tạo lại encoder)
encode_run                                                       video.cpp:1910
   ├─ encode_frame_threshold = 1s / encodingFramerate (tính 1 lần) video.cpp:1946
   ├─ poll mail::idr / mail::invalidate_ref_frames              video.cpp:2003-2016
   └─ encode() → mail::video_packets
        ├─ NVENC standalone: src/nvenc/nvenc_base.cpp (CBR, ULL tuning, infinite GOP,
        │    VBV = 1 frame (:251), RFI (:574)). init_params/enc_config là biến LOCAL → không reconfigure được.
        └─ AMF / QSV: FFmpeg avcodec (avcodec_encode_session_t, video.cpp:315)
videoBroadcastThread                                             stream.cpp:1327
   ├─ FEC Reed-Solomon (nanors), % = config::stream.fec_percentage (GLOBAL) stream.cpp:1401
   ├─ pacing cố định "80% of 1 Gbps"                              stream.cpp:1464
   ├─ RTP ts = capture time 90 kHz; header có frame_processing_latency (capture→send, 0.1 ms) :1395,1547
   └─ platf::send_batch (≤64 KB/batch)
```

**Kết luận video:**
- Bitrate cố định cả session (CBR) → chưa có cơ chế đổi runtime. NVENC hỗ trợ `nvEncReconfigureEncoder` (không cần IDR) nhưng cần lưu `init_params`/`enc_config` thành member.
- Vòng lặp `capture_async` **đã** cho phép dựng lại encoder (đổi resolution/preset) mà giữ nguyên display capture + `frame_nr` → chỗ hook “soft reinit” lý tưởng. Virtual display (SudoVDA) **không bị đụng tới** vì chỉ encoder scale.
- FPS: chỉ cần đổi `encode_frame_threshold` runtime (logic drop frame "way too fast" có sẵn ở video.cpp:2035) + cập nhật framerate cho rate-control.
- FEC % và pacing là global/hard-code → chuyển thành per-session atomic.

### 0.2 Control / network (host ⇄ client)

- Control stream = ENet (UDP reliable/unsequenced). Bảng type: `stream.cpp:57`. Apollo extension đang dùng `0x3000-0x3002`.
- Handler `IDX_LOSS_STATS` chỉ log (stream.cpp:943) — client Sunshine-mode **không gửi** gói này nữa.
- **Phát hiện quan trọng:** client (moonlight-common-c `RtpVideoQueue.c:92`) đã gửi `SS_FRAME_FEC_STATUS` (type `0x5502` C→H, `Video.h:55`) mỗi khi frame phải dùng FEC hoặc mất frame — host Apollo **chưa có handler** → telemetry mất gói miễn phí, hoạt động với cả Moonlight/Artemis gốc.
- Client gửi periodic ping **reliable** mỗi 100 ms (`ControlStream.c:1442`) → ENet tính RTT (client có `LiGetEstimatedRttInfo`). Host đọc được `peer->roundTripTime` nhưng chỉ cập nhật khi host gửi gói reliable → cần `enet_peer_ping_interval(peer, 100)`.
- Request IDR / RFI từ client (stream.cpp:959/965) = tín hiệu mất frame không khôi phục được.
- Feature negotiation: host → client qua SDP `a=x-ss-general.featureFlags` (rtsp.cpp:791); client → host qua ANNOUNCE (rtsp.cpp:955 parse mọi `a=key:value` vào map, key lạ bị bỏ qua) → thêm `x-apollo-*` **an toàn hai chiều**.

### 0.3 Audio (host)

```
audio::capture (per session)                                     audio.cpp:130
  ├─ chọn sink: HOST_AUDIO=false → virtual sink (Steam Streaming Speakers)  audio.cpp:169
  ├─ control->set_sink() = ĐỔI DEFAULT DEVICE của Windows           audio.cpp:192
  ├─ mic_wasapi_t: WASAPI loopback trên default render device       windows/audio.cpp:318
  │    đổi default device → capture_e::reinit → tạo lại mic         audio.cpp:232
  └─ encodeThread: Opus RESTRICTED_LOWDELAY, CBR, packetDuration 5 ms  audio.cpp:96
HOST_AUDIO lấy từ localAudioPlayMode lúc /launch, cố định cả session  nvhttp.cpp:1240
```

**Kết luận audio:** routing hiện tại cố định theo session và thực hiện bằng cách đổi default device Windows → đổi giữa chừng sẽ gây gián đoạn (reinit capture, app phải re-route). Cần kiến trúc **mixer**: luôn capture từ virtual sink, host tự render lại ra loa thật → chuyển route chỉ là đổi gain.

### 0.4 Client (Artemis)

- `MediaCodecDecoderRenderer.java:544` đặt `KEY_MAX_WIDTH/HEIGHT = initial` khi decoder có adaptive playback → stream **nhỏ hơn** resolution ban đầu decode được mid-stream (SPS mới + IDR). Decoder không có adaptive playback → không được đổi resolution.
- Perf overlay có sẵn (`MediaCodecDecoderRenderer.java:~1790`): RTT (ENet), decode time, loss %, FPS, bandwidth (TrafficStats).
- `AndroidAudioRenderer.java`: AudioTrack `PERFORMANCE_MODE_LOW_LATENCY`, cap pending audio 40 ms (:191). Chưa có `setPreferredDevice`, chưa đo latency output.
- `Game.java:549-554`: đã có `WIFI_MODE_FULL_LOW_LATENCY` lock; `MediaCodecHelper.java:549`: đã dùng `KEY_LOW_LATENCY`.
- Apollo extension gửi qua `LiSendExecServerCmd` (`ControlStream.c:2054`) → template cho message mới.

### 0.5 Về WebRTC
Không chuyển sang WebRTC: Moonlight protocol đã là UDP + FEC + RFI + pacing, độ trễ thấp hơn (WebRTC có jitter buffer/pacer riêng) và đổi sang WebRTC sẽ phá compat Artemis/Moonlight. **Mượn ý tưởng của WebRTC GCC** (delay-gradient trendline + loss-based) để ước lượng băng thông trên protocol hiện có.

### 0.6 Mục tiêu latency thực tế
- “< 10–15 ms” khả thi cho **pipeline latency** = host processing (capture→send) + network + decode, ở 1080p/120 fps, NVENC P1, 5 GHz tốt (≈ 3–5 + 1–3 + 3–6 ms).
- **Glass-to-glass** (gồm vsync + scanout + panel của điện thoại) thực tế 20–35 ms @120 Hz. Plan đo cả hai (mục 5).

---

## 1. Danh sách file cần sửa / thêm

### 1.1 Apollo (host)

| File | Loại | Nội dung |
|---|---|---|
| `src/quality/protocol.h` | **mới** | Struct packed cho message 0x3100–0x3106, parse `SS_FRAME_FEC_STATUS` (big-endian) |
| `src/quality/network_monitor.h/.cpp` | **mới** | Cửa sổ thống kê 100 ms, EWMA, sliding-min RTT 10 s, percentile p95, thread-safe ingest |
| `src/quality/quality_controller.h/.cpp` | **mới** | Thuật toán Smart Quality (profile Aggressive/Balanced, AIMD, ladder, FEC, pacing, preset) |
| `src/audio_router.h/.cpp` | **mới** | Route state, gain ramp, delay line, tách 2 nhánh (client/host) |
| `src/platform/windows/audio_render.cpp/.h` | **mới** | WASAPI render (IAudioClient3 low-latency, event-driven, MMCSS) + ring buffer + drift control |
| `src/stream.cpp` | sửa | Packet types mới, handler 0x5502/0x3100/0x3101/0x3103/0x3105, `session_t::quality`, tick controller trong control loop, FEC/pacing per-session, hook `on_frame_sent`, `send_quality_state()`, `send_audio_route_state()`, `enet_peer_ping_interval` |
| `src/stream.h` | sửa | `stream::config_t`: `apolloClientFlags`, `qualityMode`, `qualityMinFps`, `qualityMinHeight`, `audioRoute`, `audioHostVolume` |
| `src/rtsp.cpp` | sửa | DESCRIBE: `a=x-apollo-general.featureFlags`; ANNOUNCE: parse `x-apollo-*` (try_emplace default) |
| `src/video.h` | sửa | Append vào `video::config_t` (**chỉ append cuối!**): `int sqPresetOverride; int clientWidth; int clientHeight;`; thêm `virtual bool reconfigure_rate(int kbps, int fps)` vào `encode_session_t` |
| `src/video.cpp` | sửa | `encode_run`: poll event quality, FPS động, gọi `reconfigure_rate`, thoát để soft-reinit; `capture_async`: áp reinit cmd vào `config`, `make_port` dùng kích thước client gốc; nvenc/avcodec session implement `reconfigure_rate`; preset override |
| `src/nvenc/nvenc_base.h/.cpp` | sửa | Lưu `init_params_`/`enc_config_` thành member; `bool reconfigure_rate(uint32_t kbps, uint32_t fps)` dùng `nvEncReconfigureEncoder` |
| `src/globals.h` | sửa | `MAIL(quality_rate)`, `MAIL(quality_reinit)`, `MAIL(audio_route)` |
| `src/config.h/.cpp` | sửa | Option `sq_*`, `audio_routing`, `audio_default_route`, `audio_host_*` (mục 6) |
| `src/audio.h/.cpp` | sửa | Mixer mode: luôn dùng virtual sink, tách nhánh host render, nhận route event, fallback legacy |
| `src/platform/common.h` | sửa | Interface `host_render_t`; `audio_control_t::host_renderer(...)` (default trả `nullptr`) |
| `src/platform/windows/audio.cpp` | sửa | Implement `host_renderer`, ép volume virtual sink 100%/unmute (lưu & restore) |
| `src/platform/linux/audio.cpp`, `src/platform/macos/*` | sửa nhỏ | Không cần: dùng default `nullptr` của interface (giữ build xanh) |
| `src/confighttp.cpp` | sửa | `GET /api/quality/live` (JSON trạng thái controller từng session) — debug & web UI |
| `cmake/compile_definitions/common.cmake` | sửa | Thêm `src/quality/*.cpp`, `src/audio_router.cpp` |
| `cmake/compile_definitions/windows.cmake` | sửa | Thêm `src/platform/windows/audio_render.cpp` |
| `src_assets/common/assets/web/config.html` | sửa | Default cho key mới |
| `src_assets/common/assets/web/configs/tabs/SmartQuality.vue` | **mới** | Tab "Smart Quality" |
| `src_assets/common/assets/web/configs/tabs/AudioVideo.vue` | sửa | Nhóm "Audio Routing" |
| `src_assets/common/assets/web/public/assets/locale/en.json`, `vi.json` | sửa | Chuỗi UI |
| `third-party/moonlight-common-c` | bump | Trỏ tới commit fork có `ApolloExt.h` |
| `tests/unit/test_quality_controller.cpp` | **mới** | gtest mô phỏng trace mạng (thời gian giả lập) |
| `tests/unit/test_audio_router.cpp` | **mới** | Gain ramp, delay line, không click khi chuyển route |
| `docs/configuration.md` | sửa | Tài liệu option |

### 1.2 moonlight-common-c (fork dùng chung host + Artemis)

| File | Loại | Nội dung |
|---|---|---|
| `src/ApolloExt.h` | **mới** | Hằng số type `0x3100-0x3106`, feature flags, struct report/state (dùng chung 2 phía) |
| `src/NetQuality.c/.h` | **mới** | Estimator phía client: jitter RFC3550, OWD trendline, dispersion capacity, pre/post-FEC loss |
| `src/ControlStream.c` | sửa | Append type vào mọi bảng `packetTypes*` (gen cũ = -1); gửi NET_REPORT trong `lossStatsThreadFunc`; nhận QUALITY_STATE / AUDIO_ROUTE_STATE / TIME_SYNC; `LiSendQualityMode()`, `LiSendAudioRoute()` |
| `src/RtpVideoQueue.c` | sửa | Hook per-packet arrival + per-frame completion → NetQuality |
| `src/VideoDepacketizer.c` | sửa | Lấy `frame_processing_latency` + RTP ts cho NetQuality |
| `src/SdpGenerator.c` | sửa | Phát `a=x-apollo-*` khi client bật tính năng |
| `src/RtspConnection.c` | sửa | Parse `x-apollo-general.featureFlags` → `ApolloFeatureFlags` |
| `src/Limelight.h` | sửa | API mới + callback mới + field mới cuối `STREAM_CONFIGURATION` |
| `src/FakeCallbacks.c` | sửa | Default no-op cho callback mới |
| `src/Platform.c/.h` | sửa (nếu thiếu) | `PltGetMicroseconds()` (CLOCK_MONOTONIC) |

### 1.3 Artemis (Android)

| File | Loại | Nội dung |
|---|---|---|
| `app/src/main/jni/moonlight-core/Android.mk` | sửa | Thêm `NetQuality.c` |
| `app/src/main/jni/moonlight-core/simplejni.c` | sửa | Native: `sendQualityMode`, `sendAudioRoute`, `setClientMetrics`, `getApolloFeatureFlags` |
| `app/src/main/jni/moonlight-core/callbacks.c` | sửa | Bridge callback mới → Java; truyền field StreamConfiguration mới |
| `.../nvstream/jni/MoonBridge.java` | sửa | Native decl, callback, hằng số |
| `.../nvstream/StreamConfiguration.java` | sửa | `qualityMode`, `minFps`, `minHeight`, `audioRoute`, `hostVolume`, `clientFeatureFlags` |
| `.../nvstream/NvConnection.java`, `NvConnectionListener.java` | sửa | Pass-through + `onQualityStateChanged`, `onAudioRouteStateChanged` |
| `.../binding/net/NetworkMetricsCollector.java` | **mới** | RSSI, link speed (WifiInfo qua NetworkCapabilities), đẩy `setClientMetrics` mỗi 250 ms |
| `.../binding/audio/AudioRouteManager.java` | **mới** | Liệt kê output device, `AudioDeviceCallback`, chọn speaker/BT/wired |
| `.../binding/audio/AndroidAudioRenderer.java` | sửa | `setPreferredDevice`, volume riêng, đo latency (`getTimestamp`), cap pending audio thích ứng, mute mềm |
| `.../binding/video/MediaCodecDecoderRenderer.java`, `VideoStats.java` | sửa | Metric decode/render cho report; overlay mới; set flag dynamic-resolution theo `adaptivePlayback`; cập nhật res khi `INFO_OUTPUT_FORMAT_CHANGED` |
| `.../Game.java` | sửa | Wiring listener, collector, overlay |
| `.../GameMenu.java` | sửa | Toggle nhanh: Quality mode, Audio output, slider volume |
| `.../preferences/PreferenceConfiguration.java` | sửa | Pref mới |
| `app/src/main/res/xml/preferences.xml`, `res/values/strings.xml`, `res/values/arrays.xml`, `res/values-vi/strings.xml` | sửa | UI settings |
| `app/src/main/AndroidManifest.xml` | sửa (nếu thiếu) | `ACCESS_WIFI_STATE` (normal permission) |

---

## 2. Smart Quality Auto

### 2.1 Mở rộng protocol (backward-compatible)

Dùng dải `0x31xx` (tránh đụng `0x3003+` nếu upstream Apollo thêm extension mới).

| Type | Hướng | ENet flag | Tần suất | Nội dung |
|---|---|---|---|---|
| `0x3100` NET_REPORT | C→H | UNSEQUENCED | 100 ms | Số đo mạng + client metrics |
| `0x3101` QUALITY_SET | C→H | RELIABLE | khi user đổi | mode, minFps, minHeight, maxKbps |
| `0x3102` QUALITY_STATE | H→C | RELIABLE | khi đổi + 1 Hz | target bitrate, encode WxH, fps, FEC %, preset, lý do |
| `0x3103` AUDIO_ROUTE_SET | C→H | RELIABLE | khi user đổi | route, host volume, host sync delay |
| `0x3104` AUDIO_ROUTE_STATE | H→C | RELIABLE | ack | route hiệu lực, mixer khả dụng, host render latency, audio_ts0 |
| `0x3105/0x3106` TIME_SYNC req/resp | C⇄H | UNSEQUENCED | 1 Hz (debug) | NTP-style offset để đo capture→present |

Negotiation:
- Host DESCRIBE: `a=x-apollo-general.featureFlags:<u32>`
  `APOLLO_FF_SMART_QUALITY=0x01`, `APOLLO_FF_AUDIO_ROUTING=0x02`, `APOLLO_FF_AUDIO_SEAMLESS=0x04` (có virtual sink), `APOLLO_FF_TIME_SYNC=0x08`.
- Client ANNOUNCE: `a=x-apollo-general.clientFeatureFlags:<u32>`
  `APOLLO_CFF_NET_REPORT=0x01`, `APOLLO_CFF_DYNAMIC_RESOLUTION=0x02` (decoder có adaptive playback), `APOLLO_CFF_QUALITY_STATE=0x04`, `APOLLO_CFF_AUDIO_ROUTE=0x08`
  + `x-apollo-quality.mode`, `x-apollo-quality.minFps`, `x-apollo-quality.minHeight`, `x-apollo-audio.route`, `x-apollo-audio.hostVolume`.

Ma trận compat:

| Host \ Client | Moonlight/Artemis gốc | Artemis-LL |
|---|---|---|
| Apollo gốc | như cũ | client thấy không có `x-apollo` flag → ẩn tính năng, chạy như Artemis thường |
| Apollo-LL | `sq_default_mode` (mặc định **off**). Nếu bật: chỉ dùng telemetry host-side (FEC status, IDR/RFI, ENet RTT); đổi bitrate/FEC/FPS/pacing; **không** đổi resolution | đầy đủ |

```c
// moonlight-common-c/src/ApolloExt.h  (shared, little-endian, packed)
#define APOLLO_PTYPE_NET_REPORT        0x3100
#define APOLLO_PTYPE_QUALITY_SET       0x3101
#define APOLLO_PTYPE_QUALITY_STATE     0x3102
#define APOLLO_PTYPE_AUDIO_ROUTE_SET   0x3103
#define APOLLO_PTYPE_AUDIO_ROUTE_STATE 0x3104
#define APOLLO_PTYPE_TIME_SYNC_REQ     0x3105
#define APOLLO_PTYPE_TIME_SYNC_RESP    0x3106

#pragma pack(push, 1)
typedef struct {
    uint8_t  version;              // = 1; host bỏ qua version lạ
    uint8_t  flags;                // bit0 on_wifi, bit1 bt_audio_active, bit2 thermal_throttling
    uint16_t intervalMs;           // độ dài cửa sổ đo
    uint32_t rttUs, rttVarUs;      // ENet RTT phía client (LiGetEstimatedRttInfo)
    uint32_t jitterUs;             // RFC3550 interarrival jitter (video frame)
    int32_t  owdSlopeUsPerS;       // độ dốc trendline one-way-delay; >0 = hàng đợi đang dâng
    uint32_t owdQueueUs;           // OWD hiện tại - OWD min 10 s (ước lượng queueing delay)
    uint32_t goodputKbps;          // video bytes nhận được / cửa sổ
    uint32_t capacityKbps;         // ước lượng dispersion; 0 = chưa biết / >= pacing rate
    uint16_t dataPktsTotal, dataPktsLost;   // pre-FEC (theo sequence number)
    uint16_t framesReceived, framesLostNet, framesDroppedClient;
    uint16_t decodeUsP50x10;       // decode time p50, đơn vị 0.1 ms
    uint16_t renderQueueDepth;
    uint16_t audioOutLatencyMs;    // AudioTrack thực đo
    uint16_t wifiLinkMbps;         // rx link speed
    int8_t   wifiRssiDbm;
    uint8_t  reserved[3];
} APOLLO_NET_REPORT_V1;

typedef struct {
    uint8_t  version, mode;        // mode: 0 off, 1 balanced, 2 aggressive
    uint8_t  reason;               // 0 steady,1 delay,2 loss,3 backpressure,4 encoder_load,5 probe_up
    uint8_t  fecPercent;
    uint32_t targetVideoKbps, wireKbps, capacityEstKbps;
    uint16_t encodeWidth, encodeHeight, fps, rung;
    uint8_t  presetLevel, flags;   // flags bit0 = reinit_pending
    uint16_t hostLossPermille;     // loss host suy ra từ FEC status
    uint16_t hostEncodeMsP95x10;
} APOLLO_QUALITY_STATE_V1;
#pragma pack(pop)
```

### 2.2 Đo network quality

**Nguồn tín hiệu (host gom tất cả vào `network_monitor`):**

| Tín hiệu | Nguồn | Cần client mới? | Ghi chú |
|---|---|---|---|
| RTT, RTT var | ENet `peer->roundTripTime` (host, đọc **trong control thread** vì ENet không thread-safe) + `rttUs` trong report | Không | `enet_peer_ping_interval(peer,100)` khi connect để host-side RTT cập nhật 10 Hz |
| Queueing delay | `rtt - min_rtt(10s)` (thô, ms) **hoặc** `owdQueueUs`/`owdSlope` từ report (mịn, µs) | Không / Có | Tín hiệu sớm nhất của nghẽn Wi-Fi (bufferbloat trước khi mất gói) |
| Pre-FEC loss | `SS_FRAME_FEC_STATUS` 0x5502: `totalData - receivedData`, chia cho số data shard host đã gửi trong cửa sổ | Không | Lower bound; report mới cho số chính xác theo seq |
| Post-FEC loss | FEC status với `received < needed`, + IDR request, + RFI request | Không | Tín hiệu nặng nhất |
| Jitter | `jitterUs` (report); fallback `rtt_var` | Có | |
| Băng thông khả dụng | `capacityKbps` (dispersion) + `goodputKbps` | Có | Không cần probe traffic |
| Backpressure | thời gian block của `platf::send_batch` | Không | Socket buffer đầy = Wi-Fi bão hòa |
| Tải encoder | `frame_processing_latency` p95 (host) | Không | Dùng để chọn preset |
| Wi-Fi RSSI/link | report | Có | Phòng ngừa: RSSI < -70 dBm → hạ trần |

**Thuật toán đo phía client (`NetQuality.c`):**

```c
// Gọi từ RtpVideoQueue khi nhận mỗi packet video
void NqOnVideoPacket(uint32_t frameIndex, uint16_t seq, int bytes, uint64_t nowUs);
// Gọi khi frame hoàn tất (hoặc bị bỏ)
void NqOnFrameDone(uint32_t frameIndex, uint32_t rtpTs90k, uint16_t hostLatency01ms,
                   int dataPkts, int dataLost, bool unrecoverable);

static void onFrame(FrameAcc* f) {
    // 1) Thời điểm gửi theo đồng hồ host: capture + processing (đã có sẵn trong header)
    double sendUs   = f->rtpTs90k * (1e6 / 90000.0) + f->hostLatency01ms * 100.0;
    double owdUs    = (double)f->lastArrivalUs - sendUs;          // có offset đồng hồ chưa biết – chỉ dùng hiệu
    owdMin10s       = slidingMin(owdMin10s, owdUs, f->lastArrivalUs, 10s);
    report.owdQueueUs = owdUs - owdMin10s;

    // 2) Trendline (kiểu WebRTC GCC): hồi quy tuyến tính delay tích lũy đã làm mượt theo thời gian
    double d = owdUs - prevOwdUs;  prevOwdUs = owdUs;
    accDelay += d;  smoothDelay = 0.9 * smoothDelay + 0.1 * accDelay;
    ring_push(&trend, f->lastArrivalUs / 1000.0, smoothDelay);    // N = 20 frame
    report.owdSlopeUsPerS = linreg_slope(&trend) * 1000.0;

    // 3) Jitter RFC3550 trên frame (D = chênh arrival - chênh send)
    double D = fabs((f->lastArrivalUs - prevArrivalUs) - (sendUs - prevSendUs));
    jitterUs += (D - jitterUs) / 16.0;

    // 4) Dispersion capacity: chỉ frame đủ lớn để đo tin cậy
    if (f->packets >= 16 && f->lastArrivalUs > f->firstArrivalUs) {
        double kbps = (f->bytes - f->firstPktBytes) * 8.0 / (f->lastArrivalUs - f->firstArrivalUs) * 1000.0;
        window_push(&dispersion, kbps);     // report = median cửa sổ 1 s
        // Nếu median ≈ pacing rate của host (≥ 90%) → link không phải bottleneck → báo 0 (unknown)
    }
    // 5) Loss
    report.dataPktsTotal += f->dataPkts;  report.dataPktsLost += f->dataLost;
    if (f->unrecoverable) report.framesLostNet++;
}
```

Report được đóng gói và gửi trong `lossStatsThreadFunc` (đã chạy mỗi 100 ms ở chế độ Sunshine), chỉ khi `ApolloFeatureFlags & APOLLO_FF_SMART_QUALITY`. Các field từ Java (decode, render queue, audio latency, Wi-Fi) được đẩy qua `LiSetClientMetrics()` mỗi 250 ms.

### 2.3 Thuật toán điều chỉnh (host, `quality_controller`)

**Nguyên tắc:**
- **Bitrate là actuator nhanh** (NVENC reconfigure, không IDR, có hiệu lực ở frame kế) → bám theo năng lực mạng mỗi 100 ms, không bao giờ vượt quá năng lực (không để hàng đợi dâng).
- **Resolution / FPS / preset là actuator chậm** (cần IDR / tạo lại encoder) → chọn sao cho bitrate hiện tại vẫn đủ “bits-per-pixel” tối thiểu ⇒ khi mạng xấu, hạ resolution/FPS để hình không vỡ thay vì đẩy bitrate quá khả năng (đúng yêu cầu “hạ resolution/FPS trước, giữ bitrate vừa đủ để không buffer”).
- Hạ FPS **làm tăng latency** (khoảng cách frame) nên Aggressive hạ resolution trước, FPS sau cùng; FPS chỉ nhảy theo **ước số** của refresh client (120→60→40, 60→30) để không judder.

```cpp
// src/quality/quality_controller.h  (rút gọn)
namespace quality {
  enum class mode_e : uint8_t { off = 0, balanced = 1, aggressive = 2 };

  struct profile_t {
    double headroom;            // phần capacity được dùng
    double q_delay_hi_ms;       // queueing delay coi là overuse
    double slope_hi_us_per_s;   // OWD trendline coi là overuse
    double loss_hi;             // pre-FEC loss coi là overuse
    double md_factor;           // multiplicative decrease
    double ai_frac_per_s;       // additive increase (tỉ lệ / giây)
    std::chrono::milliseconds inc_hold, ladder_down_hold, ladder_up_hold;
    int fec_base, fec_max;
    int preset_start, preset_max;   // NVENC P1..P7 (AMF/QSV ánh xạ 3 mức)
    std::vector<rung_t> ladder;     // {scale, fps_divisor}
  };

  inline const profile_t AGGRESSIVE {
    .headroom = 0.65, .q_delay_hi_ms = 3, .slope_hi_us_per_s = 300, .loss_hi = 0.02,
    .md_factor = 0.80, .ai_frac_per_s = 0.05,
    .inc_hold = 3s, .ladder_down_hold = 1500ms, .ladder_up_hold = 10s,
    .fec_base = 10, .fec_max = 40, .preset_start = 1, .preset_max = 2,
    .ladder = {{1.0,1}, {0.83,1}, {0.67,1}, {0.5,1}, {0.5,2}},
  };
  inline const profile_t BALANCED {
    .headroom = 0.80, .q_delay_hi_ms = 8, .slope_hi_us_per_s = 800, .loss_hi = 0.05,
    .md_factor = 0.85, .ai_frac_per_s = 0.08,
    .inc_hold = 2s, .ladder_down_hold = 3s, .ladder_up_hold = 8s,
    .fec_base = 15, .fec_max = 50, .preset_start = 4, .preset_max = 5,
    .ladder = {{1.0,1}, {0.83,1}, {0.67,1}, {0.67,2}, {0.5,2}},
  };
}
```

**Vòng nhanh — mỗi 100 ms (gọi từ control thread):**

```cpp
void controller_t::tick(time_point now) {
  const window_t s = monitor_.aggregate(now);          // 100 ms + EWMA
  rtt_min_.push(now, s.rtt_ms);                        // sliding min 10 s

  // ---- 1. Phân loại trạng thái mạng ----
  const double q_delay = s.has_report ? s.owd_queue_ms : (s.rtt_ms - rtt_min_.get());
  const bool delay_over = s.has_report
      ? (s.owd_slope > P.slope_hi_us_per_s && q_delay > P.q_delay_hi_ms * 0.5)
      : (q_delay > P.q_delay_hi_ms && rtt_rising_for(2));        // 2 tick liên tiếp
  const bool loss_over  = s.loss_pre_fec > P.loss_hi || s.frames_unrecoverable > 0 || s.idr_requests > 0;
  const bool backpress  = s.send_block_ms > 2.0;
  const bool overuse    = delay_over || loss_over || backpress;
  const bool severe     = s.frames_unrecoverable > 0 || q_delay > 3 * P.q_delay_hi_ms;
  const bool underuse   = !overuse && q_delay < 0.5 * P.q_delay_hi_ms && s.loss_pre_fec < 0.25 * P.loss_hi;

  // ---- 2. Wire bitrate (đã gồm FEC) : AIMD có nhớ điểm gãy ----
  if (overuse && now - last_decrease_ >= std::max(200ms, 2 * s.rtt)) {
    double target = wire_kbps_ * (severe ? 0.70 : P.md_factor);
    if (s.goodput_kbps > 0) target = std::min(target, 0.90 * s.goodput_kbps); // không cao hơn cái thực sự tới nơi
    breakpoint_kbps_ = ewma(breakpoint_kbps_, wire_kbps_, 0.3);               // nhớ mức gây nghẽn
    wire_kbps_ = std::max(target, min_wire_kbps_);
    last_decrease_ = now;  reason_ = loss_over ? reason_e::loss : (backpress ? reason_e::backpressure : reason_e::delay);
  } else if (underuse && now - last_decrease_ >= P.inc_hold) {
    double ceiling = client_max_kbps_;
    if (s.capacity_kbps > 0) ceiling = std::min(ceiling, P.headroom * s.capacity_kbps);
    if (s.wifi_link_mbps > 0) ceiling = std::min(ceiling, 0.35 * s.wifi_link_mbps * 1000); // PHY → goodput UDP thực tế
    if (s.wifi_rssi_dbm < -70) ceiling *= 0.7;                                           // phòng ngừa
    // Xa điểm gãy → tăng nhanh; gần điểm gãy → tăng chậm (tránh dao động)
    double rate = (wire_kbps_ < 0.85 * breakpoint_kbps_) ? 2 * P.ai_frac_per_s : P.ai_frac_per_s;
    wire_kbps_ = std::min(ceiling, wire_kbps_ * (1.0 + rate * 0.1));                     // tick = 0.1 s
    reason_ = reason_e::probe_up;
  }

  // ---- 3. FEC thích ứng theo loss (rẻ hơn IDR, không thêm RTT) ----
  fec_pct_ = std::clamp(int(P.fec_base + 4.0 * s.loss_pre_fec_p95 * 100), P.fec_base, P.fec_max);
  video_kbps_ = wire_kbps_ / (1.0 + fec_pct_ / 100.0);          // FEC ăn vào ngân sách wire

  // ---- 4. Pacing theo capacity (tránh burst làm tràn queue của AP) ----
  pacing_mbps_ = capacity_known() ? std::clamp(1.1 * capacity_mbps(), 50.0, 800.0) : 800.0;

  // ---- 5. Phát lệnh (chỉ khi đổi > 3% để tránh churn) ----
  if (std::abs(video_kbps_ - applied_kbps_) > 0.03 * applied_kbps_) {
    sink_->set_rate({int(video_kbps_), current_fps()});        // → mail::quality_rate
    applied_kbps_ = video_kbps_;
  }
  sink_->set_fec(fec_pct_); sink_->set_pacing(pacing_mbps_);   // atomics per-session

  if (now - last_slow_ >= 1s) { slow_tick(now, s); last_slow_ = now; }
  if (state_changed_or_1hz(now)) sink_->send_state(make_state());   // 0x3102 nếu client hỗ trợ
}
```

**Vòng chậm — mỗi 1 s (ladder resolution/FPS + preset):**

```cpp
void controller_t::slow_tick(time_point now, const window_t &s) {
  const double floor = bpp_floor(codec_);          // H.264 0.10, HEVC 0.07, AV1 0.06 (tune bằng VMAF)
  auto bpp = [&](const rung_t &r) { return video_kbps_ * 1000.0 / (w(r) * h(r) * fps(r)); };

  // Ladder (hysteresis 2 chiều + khoảng cách tối thiểu giữa 2 lần đổi vì mỗi lần = 1 IDR)
  const bool can_change = now - last_rung_change_ >= 3s;
  if (bpp(ladder_[rung_]) < floor) { if (!below_since_) below_since_ = now; } else below_since_.reset();

  int next = rung_;
  if (below_since_ && now - *below_since_ >= P.ladder_down_hold && rung_ + 1 < ladder_.size())
    next = rung_ + 1;
  else if (rung_ > 0 && bpp(ladder_[rung_ - 1]) >= 1.3 * floor && no_overuse_for(now, P.ladder_up_hold))
    next = rung_ - 1;
  next = clamp_by_limits(next);   // min_height, min_fps, client có APOLLO_CFF_DYNAMIC_RESOLUTION không

  // Preset theo tải GPU: encode p95 phải < 50% khoảng frame
  const double frame_ms = 1000.0 / fps(ladder_[next]);
  int preset = preset_;
  if (s.encode_ms_p95 > 0.5 * frame_ms && preset > 1) preset--;                       // nhanh hơn
  else if (mode_ == mode_e::balanced && s.encode_ms_p95 < 0.2 * frame_ms
           && stable_for(now, 30s) && preset < P.preset_max) preset++;                  // đẹp hơn

  const bool res_changed = scale(ladder_[next]) != scale(ladder_[rung_]);
  const bool fps_changed = ladder_[next].fps_div != ladder_[rung_].fps_div;
  if (can_change && (res_changed || preset != preset_)) {
    sink_->request_reinit({w(ladder_[next]), h(ladder_[next]), fps(ladder_[next]), preset, int(video_kbps_)});
    last_rung_change_ = now;                              // gộp res + preset = 1 IDR
  } else if (fps_changed) {
    sink_->set_rate({int(video_kbps_), fps(ladder_[next])});   // FPS đổi KHÔNG cần reinit
  }
  rung_ = next; preset_ = preset;
}
```

Quy tắc kích thước: giữ nguyên aspect ratio của client, làm tròn bội số 8 (`w = round8(clientW * scale)`), không bao giờ vượt resolution ban đầu (vì `KEY_MAX_WIDTH/HEIGHT` phía client = initial).

**Khởi động:** wire = bitrate client yêu cầu (đây cũng là trần), cap thêm theo `wifiLinkMbps` nếu có; Aggressive bắt đầu ở 85% để có headroom ngay từ frame đầu.

### 2.4 Áp dụng vào encoder (actuator)

```cpp
// src/nvenc/nvenc_base.cpp — lưu init_params_/enc_config_ trong create_encoder(), sau đó:
bool nvenc_base::reconfigure_rate(uint32_t kbps, uint32_t fps) {
  if (!encoder) return false;
  enc_config_.rcParams.averageBitRate = kbps * 1000;
  if (get_encoder_cap(NV_ENC_CAPS_SUPPORT_CUSTOM_VBV_BUF_SIZE)) {
    auto vbv = kbps * 1000 / fps;                                   // giữ VBV = 1 frame (latency)
    vbv += vbv * config_.vbv_percentage_increase / 100;
    enc_config_.rcParams.vbvBufferSize = enc_config_.rcParams.vbvInitialDelay = vbv;
  }
  init_params_.frameRateNum = fps; init_params_.frameRateDen = 1;
  init_params_.encodeConfig = &enc_config_;

  NV_ENC_RECONFIGURE_PARAMS p = {min_struct_version(NV_ENC_RECONFIGURE_PARAMS_VER)};
  p.reInitEncodeParams = init_params_;
  p.resetEncoder = 0;   // giữ DPB → RFI vẫn hoạt động
  p.forceIDR = 0;       // không phát IDR
  if (nvenc_failed(nvenc->nvEncReconfigureEncoder(encoder, &p))) {
    BOOST_LOG(warning) << "NvEnc: reconfigure failed: " << last_nvenc_error_string;
    return false;       // caller → soft reinit
  }
  return true;
}
```

- **AMF/QSV (FFmpeg):** `avcodec_encode_session_t::reconfigure_rate` cập nhật `ctx->bit_rate`, `rc_max_rate`, `rc_buffer_size`. QSV: FFmpeg ≥ 6.0 tự reset tham số BRC ở frame kế (cần **verify** với bản FFmpeg trong `third-party/build-deps`). AMF: nếu bản FFmpeg không hỗ trợ đổi runtime → trả `false` → soft reinit, nhưng chỉ khi chênh > 15% và cách lần trước ≥ 2 s. (Hậu MVP: viết AMF standalone như `src/nvenc`.)
- **FPS:** trong `encode_run`, khi nhận `rate_cmd.fps` khác hiện tại → tính lại `encode_frame_threshold`, `frame_variation_threshold`, `min_frame_diff`; logic drop frame có sẵn tự giảm FPS. Gọi `reconfigure_rate` để rate-control dùng ngân sách bitrate/fps đúng.
- **Resolution / preset (soft reinit):** `encode_run` thấy `mail::quality_reinit` → `break` → `capture_async` áp lệnh vào `config` (`width/height/framerate/encodingFramerate/bitrate/sqPresetOverride`) rồi lặp lại `make_encode_device` + `encode_run` (đã có sẵn, `frame_nr` giữ nguyên). Chi phí ≈ 20–80 ms + 1 IDR. `make_port()` dùng `clientWidth/clientHeight` gốc để mapping touch/chuột không đổi. Encoder có `ASYNC_TEARDOWN` → teardown chạy thread riêng, không chặn.
- **FEC / pacing:** thay `config::stream.fec_percentage` (stream.cpp:1401) bằng `session->quality.fec_percentage.load(relaxed)`; thay `std::giga::num * 80 / 100` (stream.cpp:1464) bằng `session->quality.pacing_mbps.load() * 1'000'000`.

```cpp
// video.cpp — trong vòng lặp encode_run, cạnh chỗ poll idr_events
if (auto cmd = sq_rate_events->pop(0ms)) {
  if (cmd->fps != cur_fps) { cur_fps = cmd->fps; recompute_frame_thresholds(cur_fps); }
  if (!session->reconfigure_rate(cmd->kbps, cur_fps) && significant_change(cmd->kbps)) {
    sq_reinit_events->raise(reinit_cmd_t::bitrate_only(cmd->kbps, cur_fps));
  }
}
if (sq_reinit_events->peek()) break;     // capture_async sẽ dựng lại encoder
```

### 2.5 Hiển thị realtime trên client
Overlay Artemis (thêm dòng “Smart Quality”):
`SQ: AGG | 42.5 Mbps (wire 51) | 1600x900@120 | FEC 15% | RTT 3.1±0.4 ms | Jitter 0.8 ms | Loss 0.2% | Q-delay 1.2 ms | Cap ~310 Mbps | Pipeline 9.8 ms`
- Nguồn: `APOLLO_QUALITY_STATE` (host) + số đo local (NetQuality, VideoStats).
- “Pipeline” = capture→present nhờ TIME_SYNC (mục 5.2).
- Màu: xanh (steady), vàng (probe/giảm nhẹ), đỏ (loss/severe).

---

## 3. Audio Routing

### 3.1 Kiến trúc đề xuất: “virtual sink + host mixer” (seamless)

```
App/game ──► [Virtual sink: Steam Streaming Speakers hoặc config virtual_sink]
                    │ WASAPI loopback (mic_wasapi_t, đã có)
                    ▼
             audio_router (5 ms block, float 48 kHz)
            ┌───────┴───────────────────────────┐
            ▼                                   ▼
  Nhánh CLIENT (giữ nguyên)            Nhánh HOST (mới)
  Opus LOWDELAY → RTP → phone          gain_host (ramp 10 ms) → delay line (sync, tùy chọn)
  volume client = AudioTrack.setVolume → ring buffer (TPCircularBuffer, có sẵn trong third-party)
  thiết bị: speaker / BT / wired       → host_render_t: WASAPI IAudioClient3 (period nhỏ nhất driver hỗ trợ,
                                          event-driven, MMCSS "Pro Audio") → loa thật của PC
                                          (device = default device trước khi Apollo đổi sang virtual sink)
```

- **Chuyển route = đổi gain**, không đổi default device, không reinit capture, không đứt packet → seamless thật sự.
  - `Both`: host gain = hostVolume, client unmute.
  - `Phone only`: host gain ramp → 0 (render stream vẫn chạy, phát silence → bật lại tức thì).
  - `PC only`: client mute mềm (AudioTrack volume ramp → 0) nhưng **vẫn nhận/decode** để jitter buffer luôn “ấm”; host vẫn gửi audio.
  - `Bluetooth`: = route client với preferred device BT (thuộc phía client), kết hợp được với Both/Phone only.
- Mô hình dữ liệu: 2 trục trực giao `route ∈ {both, client, host}` × `clientDevice ∈ {auto, speaker, bluetooth, wired}`; UI hiển thị 4 preset theo yêu cầu.
- **Volume riêng từng đường:** host = software gain trong nhánh host (không đụng volume Windows); client = `AudioTrack.setVolume()` local (không round-trip mạng). Virtual sink được ép 100%/unmute khi bắt đầu session (lưu & restore khi kết thúc) để mức capture ổn định.
- **Clock drift** (virtual sink vs card thật khác clock): ring buffer target 2 period; lệch > ±1 period → drop/duplicate 1 sample có crossfade ngắn (MVP); hậu MVP: resampler tỉ lệ ±0.1% (speexdsp/libsamplerate).
- **Nhiều client cùng lúc:** sink là global → route host speaker theo “last writer wins”, log cảnh báo. MVP chấp nhận.

```cpp
// src/audio_router.h (rút gọn)
namespace audio {
  enum class route_e : uint8_t { both = 0, client_only = 1, host_only = 2 };

  class router_t {
  public:
    void set_route(route_e r, float host_volume, int host_delay_ms);   // gọi từ control thread
    // Gọi trên capture thread, mỗi block 5 ms. Không cấp phát, không lock.
    void process(const std::vector<float> &in, int channels) {
      if (!host_render_) return;
      const float target = (route_.load() == route_e::client_only) ? 0.0f : host_volume_.load();
      ramp_.set_target(target, /*ms*/ 10, 48000);          // tuyến tính, chống click
      scratch_.resize(in.size());
      for (size_t i = 0; i < in.size(); i += channels) {
        const float g = ramp_.next();
        for (int c = 0; c < channels; ++c) scratch_[i + c] = in[i + c] * g;
      }
      delay_.process(scratch_, host_delay_samples_.load()); // delay line cho sync loa PC với phone
      host_render_->push(scratch_.data(), scratch_.size()); // ring buffer lock-free
    }
  private:
    std::atomic<route_e> route_ {route_e::both};
    std::atomic<float> host_volume_ {1.0f};
    std::atomic<int> host_delay_samples_ {0};
    gain_ramp_t ramp_; delay_line_t delay_; std::vector<float> scratch_;
    std::shared_ptr<platf::host_render_t> host_render_;
  };
}
```

Tích hợp trong `audio::capture()` (audio.cpp):
1. `mixer_mode = config::audio.routing == "mixer" && ref->sink.null` → luôn chọn virtual sink (bỏ điều kiện `!HOST_AUDIO` ở audio.cpp:169-171), mở `host_renderer(ref->sink.host)`.
2. Route ban đầu: `x-apollo-audio.route` nếu có; nếu không: `HOST_AUDIO ? both : client_only` (giữ đúng ngữ nghĩa Moonlight cũ).
3. Sau `mic->sample(sample_buffer)` (audio.cpp:226): `router.process(sample_buffer, channels)` rồi `samples->raise(...)` như cũ.
4. Route event: handler 0x3103 (control thread) → `router.set_route(...)` + gửi 0x3104 ack.

**Fallback (không có virtual sink):** chỉ hỗ trợ `Both` và `PC only` (client mute local). `Phone only` bị disable trên UI kèm gợi ý cài Steam Streaming Speakers hoặc đặt `virtual_sink` (VB-Cable...). Không đổi default device giữa session để tránh gián đoạn.

### 3.2 Lip-sync

Nguyên tắc latency-first: **không delay video** để chờ audio (trừ khi user bật). Đồng bộ đạt được bằng cách giữ cả hai đường ngắn và đo được độ lệch.

1. **Đo lệch A/V không cần đồng bộ đồng hồ:** host gửi trong 0x3104 `audio_ts0_us` = thời điểm capture của audio sample 0 theo cùng epoch với video RTP. Client tính cho mỗi đường: `e2e = thời điểm phát/hiển thị (client clock) − thời điểm capture (host clock)`. Offset đồng hồ triệt tiêu khi lấy hiệu: `av_error = e2e_audio − e2e_video`.
   - Thời điểm phát audio = thời điểm write + latency AudioTrack đo bằng `AudioTrack.getTimestamp()` (`(framesWritten − framePosition)/rate + (now − ts.nanoTime)`).
   - Thời điểm hiển thị video = lúc `releaseOutputBuffer(render=true)` (+ ước lượng vsync).
2. **Điều khiển:** mục tiêu |av_error| ≤ 20 ms.
   - Audio trễ hơn (av_error > +20 ms): thu nhỏ cap pending audio (40 ms → thích ứng 10–40 ms theo jitter p95), bỏ packet 5 ms khi tồn đọng (Opus PLC che).
   - Audio sớm hơn (< −20 ms, hiếm): chèn tối đa 30 ms delay vào audio (không ảnh hưởng latency video).
   - **Bluetooth:** A2DP SBC/AAC thường +100–250 ms, LE Audio/aptX LL thấp hơn. Overlay cảnh báo “BT +180 ms”. Tùy chọn `Lip-sync compensation` (mặc định **off**, chỉ ở Balanced, **cấm** ở Aggressive): delay present video `min(av_error, 150 ms)`.
3. **Sync loa PC với phone (route Both, cùng phòng):** host delay = `client_audio_e2e − host_render_latency` (client báo trong NET_REPORT, host biết latency render từ `IAudioClient::GetStreamLatency` + mức ring buffer). Mặc định **off**.

### 3.3 Phía Android: chọn thiết bị & volume

```java
// AudioRouteManager.java (rút gọn)
public AudioDeviceInfo pick(int target) {   // TARGET_AUTO / SPEAKER / BLUETOOTH / WIRED
    for (AudioDeviceInfo d : am.getDevices(AudioManager.GET_DEVICES_OUTPUTS)) {
        switch (target) {
            case TARGET_SPEAKER:   if (d.getType() == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER) return d; break;
            case TARGET_BLUETOOTH: if (d.getType() == AudioDeviceInfo.TYPE_BLUETOOTH_A2DP
                    || (Build.VERSION.SDK_INT >= 31 && (d.getType() == AudioDeviceInfo.TYPE_BLE_HEADSET
                                                     || d.getType() == AudioDeviceInfo.TYPE_BLE_SPEAKER))) return d; break;
            case TARGET_WIRED:     if (d.getType() == AudioDeviceInfo.TYPE_WIRED_HEADPHONES
                    || d.getType() == AudioDeviceInfo.TYPE_USB_HEADSET) return d; break;
        }
    }
    return null;   // null = để Android tự route (auto)
}
// Không dùng BT SCO/HFP (mono 8–16 kHz).

// AndroidAudioRenderer.java
void applyRoute(int target, float volume, boolean muted) {
    track.setPreferredDevice(routeManager.pick(target));  // API 23, đổi trên track đang chạy
    track.setVolume(muted ? 0f : volume);                  // Android tự ramp, không click
}
```
- `AudioManager.registerAudioDeviceCallback` → cập nhật danh sách; BT ngắt giữa chừng → Android tự về speaker, UI hiển thị toast.
- `track.addOnRoutingChangedListener` → xác nhận thiết bị thực tế + đo lại latency.
- Lưu ý: khi chuyển sang BT, Android phải khởi động A2DP stream (≈ 100–300 ms im lặng là giới hạn OS, không tránh được); chuyển giữa speaker/wired và mute/unmute là liền mạch.

---

## 4. Thay đổi phía Artemis (client)

1. **Native core (moonlight-common-c + JNI):** `NetQuality.c`, gửi NET_REPORT, nhận QUALITY_STATE/AUDIO_ROUTE_STATE/TIME_SYNC, `LiSendQualityMode()`, `LiSendAudioRoute()`, `LiSetClientMetrics()`, parse/emit SDP `x-apollo-*`.
2. **StreamConfiguration / NvConnection:** truyền mode, minFps, minHeight, audioRoute, hostVolume, clientFeatureFlags (bật `APOLLO_CFF_DYNAMIC_RESOLUTION` chỉ khi `MediaCodecHelper.decoderSupportsAdaptivePlayback(...)` true).
3. **Khi Smart Quality bật:** client yêu cầu bitrate trần (pref `sq_max_bitrate`, mặc định = bitrate người dùng chọn); host tự hạ. Resolution yêu cầu = trần (virtual display tạo ở resolution này, không đổi).
4. **Decoder:** xử lý `INFO_OUTPUT_FORMAT_CHANGED` để cập nhật overlay/scale (surface vẫn giữ kích thước gốc, MediaCodec scale-to-fit).
5. **Metrics collector:** decode p50, render queue, frames dropped, audio latency, RSSI/link speed (API 29+: `WifiInfo.getRxLinkSpeedMbps()` qua `NetworkCapabilities.getTransportInfo()` trên API 31+).
6. **Overlay:** dòng Smart Quality (mục 2.5) + dòng Audio (`Route: Both → BT (Galaxy Buds) | A-lat 182 ms | AV +165 ms ⚠`).
7. **Settings (preferences.xml) — nhóm mới “Apollo Low Latency”:**
   - Smart Quality: Off / Balanced / Aggressive Low Latency; Min FPS; Min resolution; Max bitrate.
   - Audio output: Phone + PC (mặc định) / Phone only / PC only / Bluetooth (+ “Bluetooth + PC”); Volume phone; Volume PC; Sync loa PC với phone; Lip-sync compensation (BT).
   - Overlay: hiện network quality.
8. **Game menu (trong stream):** đổi nhanh Quality mode và Audio output (gửi 0x3101/0x3103 realtime), dialog 2 slider volume.
9. **Khuyến nghị mặc định cho Aggressive:** frame pacing “lowest latency”, giữ Wi-Fi low-latency lock (đã có), yêu cầu QoS/DSCP cho video/audio (Wi-Fi WMM AC_VI/AC_VO), packet size 1392.

Không host Apollo-LL (không có `x-apollo` flag) → các mục trên bị disable + mô tả “Host không hỗ trợ”.

---

## 5. Cách test latency

### 5.1 Baseline trước khi sửa
Đo đầy đủ mục 5.2–5.4 trên Apollo/Artemis gốc với cùng máy, cùng router, cùng game/scene → làm mốc so sánh. Không có baseline thì không chứng minh được cải thiện.

### 5.2 Latency theo từng stage (tự động, trong app)
| Stage | Cách đo |
|---|---|
| Host processing (capture→send) | `frame_processing_latency` có sẵn trong header (đã hiển thị ở Artemis) |
| Encode | log `encode_ms` p50/p95 trong CSV host |
| Network | RTT/2 (ENet) và OWD queue (NetQuality) |
| Decode | VideoStats (có sẵn) |
| Capture→present (pipeline E2E) | **TIME_SYNC** 0x3105/0x3106: offset = ((t2−t1)+(t3−t4))/2 (NTP), sai số ≈ bất đối xứng/2 < 1 ms trên LAN. `e2e = present_client − (capture_host + offset)` cho từng frame |
| Audio e2e / A-V error | mục 3.2 |

Xuất CSV: host `sq_log_csv` (mỗi tick 100 ms: rtt, q_delay, loss, wire/video kbps, fec, rung, fps, preset, encode_ms); client “Export stats CSV” trong overlay. Script Python vẽ timeline (matplotlib).

### 5.3 Glass-to-glass
- **Camera tốc độ cao:** quay chậm 240 fps (≈4.2 ms/khung) hoặc 960 fps cả màn hình host (mirror virtual display ra màn vật lý, hoặc dùng màn thật) và điện thoại cạnh nhau; nội dung = bộ đếm ms / ô trắng-đen nhấp nháy. Lấy ≥ 30 mẫu, báo p50/p95.
- **Photodiode (chính xác nhất):** Arduino/ESP32 + 2 photodiode (hoặc NVIDIA LDAT/OpenLDAT) dán lên ô nhấp nháy ở host và phone → sai số < 1 ms. Thêm app test “flash on input” vào Apollo apps để đo luôn input→photon (touch trên phone → flash → photodiode).
- So sánh: Aggressive vs Balanced vs Off, 60/120 Hz, H.264/HEVC/AV1.

### 5.4 Mô phỏng mạng xấu
- **Windows host:** `clumsy` (lag/drop/throttle/out-of-order) với filter `outbound and udp and udp.SrcPort >= 47998 and udp.SrcPort <= 48010`.
- **Linux bridge/AP (Raspberry Pi/mini PC):** `tc qdisc netem` + `tbf`:

```bash
sudo tc qdisc add dev eth0 root handle 1: netem delay 2ms 1ms loss 1%
```

```bash
sudo tc qdisc add dev eth0 parent 1: handle 2: tbf rate 40mbit burst 32kbit latency 50ms
```

- **Wi-Fi thật:** khoảng cách/tường, kênh đông, 2.4 vs 5 GHz, bật lò vi sóng; đo capacity bằng `iperf3 -u -b 300M -l 1400`.
- **Kịch bản & tiêu chí pass:**

| Kịch bản | Tiêu chí |
|---|---|
| 5 GHz sạch | pipeline p95 ≤ 12 ms (Aggressive, 1080p120), 0 freeze |
| Loss ngẫu nhiên 1–3% | FEC tự tăng, 0 IDR do loss, không giảm resolution |
| Burst loss (netem `loss gemodel`) | Hồi phục < 300 ms, freeze > 100 ms ≤ 1/phút |
| Capacity tụt 150 → 30 Mbps (step) | q-delay < 10 ms trong ≤ 500 ms, không stutter kéo dài |
| Capacity hồi 30 → 150 Mbps | Hội tụ lại ≥ 90% trần trong ≤ 15 s, không dao động |
| Jitter 5 ± 5 ms | Không đổi resolution liên tục (≤ 1 lần/10 s) |
| Bufferbloat (tbf queue lớn) | Phát hiện qua OWD slope trước khi mất gói |

- **Unit test:** `test_quality_controller.cpp` phát lại trace (capacity/loss/RTT theo thời gian) với đồng hồ giả lập → assert bitrate không vượt capacity×headroom quá 300 ms, số lần đổi rung, không dao động.

### 5.5 Audio
- **Lip-sync:** phát video test A/V (flash + beep cùng lúc, tạo bằng ffmpeg) trên host; quay điện thoại (hoặc photodiode + micro vào Arduino) → đo lệch flash vs beep trong Audacity.
- **Seamless switch:** thu output audio phone (USB-C DAC/line-in) khi chuyển route liên tục 50 lần → kiểm tra waveform không gap/click; `AudioTrack.getUnderrunCount()` không tăng; log host không có reinit capture.
- **Host render latency:** loopback cáp từ loa PC vào line-in, so với tín hiệu gốc.

---

## 6. Flag / config mới

### 6.1 Host (`sunshine.conf` / web UI)

| Key | Giá trị (mặc định) | Ý nghĩa |
|---|---|---|
| `sq_enable` | bool (`enabled`) | Công tắc tổng Smart Quality trên host |
| `sq_default_mode` | `off` \| `balanced` \| `aggressive` (`off`) | Mode cho client không gửi mode (Moonlight/Artemis gốc) — off để giữ hành vi cũ |
| `sq_allow_client_override` | bool (`enabled`) | Cho client đổi mode |
| `sq_min_bitrate_kbps` | int (`3000`) | Sàn bitrate video |
| `sq_max_bitrate_kbps` | int (`0` = theo client) | Trần |
| `sq_min_fps` | int (`30`) | Sàn FPS |
| `sq_min_height` | int (`540`) | Sàn chiều cao encode |
| `sq_dynamic_resolution` | bool (`enabled`) | Cho phép đổi resolution (chỉ với client có `APOLLO_CFF_DYNAMIC_RESOLUTION`) |
| `sq_dynamic_fec` | bool (`enabled`) + `sq_fec_min` (`5`) / `sq_fec_max` (`50`) | FEC thích ứng |
| `sq_adaptive_pacing` | bool (`enabled`) | Pacing theo capacity |
| `sq_adaptive_preset` | bool (`enabled`) | Đổi preset theo tải encoder |
| `sq_log_csv` | path (rỗng) | Log từng tick |
| `audio_routing` | `mixer` \| `legacy` (`mixer`) | Mixer cần virtual sink, tự fallback legacy nếu thiếu |
| `audio_default_route` | `both` \| `client` \| `host` (`both`) | Route khi client không gửi |
| `audio_host_volume` | 0–100 (`100`) | Volume nhánh loa PC |
| `audio_host_render_device` | string (rỗng = default device gốc) | Loa PC đích |
| `audio_host_sync_delay` | `off` \| `auto` \| ms (`off`) | Delay loa PC để khớp phone |
| `audio_virtual_sink_full_volume` | bool (`enabled`) | Ép virtual sink 100% khi stream |

Khuyến nghị đi kèm cho Aggressive (option có sẵn): `nvenc_preset = 1`, `nvenc_twopass = disabled`, `nvenc_realtime_hags = enabled`, `nvenc_latency_over_power = enabled`; AMF usage ultralowlatency + quality speed; QSV preset veryfast; Apollo `double_refreshrate` cho virtual display (giảm thời gian chờ capture).

### 6.2 Protocol
- SDP host: `x-apollo-general.featureFlags` (`0x01` SMART_QUALITY, `0x02` AUDIO_ROUTING, `0x04` AUDIO_SEAMLESS, `0x08` TIME_SYNC).
- SDP client: `x-apollo-general.clientFeatureFlags` (`0x01` NET_REPORT, `0x02` DYNAMIC_RESOLUTION, `0x04` QUALITY_STATE, `0x08` AUDIO_ROUTE), `x-apollo-quality.mode|minFps|minHeight`, `x-apollo-audio.route|hostVolume`.
- Control types: `0x3100–0x3106` (mục 2.1). Struct có `version` byte; host/client bỏ qua version không biết.

### 6.3 Artemis prefs (SharedPreferences)

| Key | Giá trị |
|---|---|
| `list_smart_quality_mode` | `off` / `balanced` / `aggressive` |
| `seekbar_sq_min_fps`, `list_sq_min_resolution`, `seekbar_sq_max_bitrate` | giới hạn |
| `checkbox_sq_overlay` | hiện dòng network quality |
| `list_audio_route` | `both` / `phone` / `pc` / `bluetooth` / `bluetooth_pc` |
| `seekbar_volume_phone`, `seekbar_volume_pc` | 0–100 |
| `checkbox_audio_sync_pc` | sync loa PC với phone |
| `checkbox_lipsync_compensation` | delay video cho BT (Balanced) |

---

## 7. Plan implement từng bước

| # | Giai đoạn | Việc chính | Kiểm chứng | Ước lượng (1 dev) |
|---|---|---|---|---|
| 0 | Chuẩn bị | Fork Apollo, moonlight-common-c, Artemis; build Windows (MSYS2 UCRT64 theo docs Sunshine) + Android NDK; đo **baseline** | Build xanh, số baseline | 2 ngày |
| 1 | Telemetry host-only | `network_monitor`, handler 0x5502/IDR/RFI, ENet ping interval + RTT, `on_frame_sent`, backpressure, CSV, `/api/quality/live` | clumsy loss/lag hiện đúng trong CSV với Moonlight **gốc** | 3–4 ngày |
| 2 | Actuator | NVENC `reconfigure_rate`, FPS động, soft reinit res/preset, FEC/pacing per-session, avcodec path; endpoint debug ép giá trị | Đổi bitrate không IDR (log NvEnc), đổi res có 1 IDR, không crash 1000 lần đổi | 4–6 ngày |
| 3 | Controller | `quality_controller` + profile + gtest trace | Tất cả kịch bản 5.4 với client gốc (không đổi res) | 4–6 ngày |
| 4 | Protocol + Artemis | ApolloExt.h, NetQuality.c, SDP, 0x3100/0x3101/0x3102, overlay, settings, game menu, dynamic res, TIME_SYNC | Compat matrix 2.1 đủ 4 ô; overlay khớp CSV host | 5–7 ngày |
| 5 | Audio host | `host_render_t` WASAPI, `audio_router`, mixer mode, 0x3103/0x3104, volume, fallback | Chuyển route 50 lần không gap; không reinit capture | 4–6 ngày |
| 6 | Audio client | AudioRouteManager, preferred device, volume, đo latency, cap thích ứng, A/V error, host sync delay | Lip-sync ≤ 20 ms (speaker), cảnh báo đúng với BT | 3–4 ngày |
| 7 | Web UI + docs + test matrix | Tab SmartQuality.vue, AudioVideo.vue, locale en/vi, docs | Toàn bộ mục 5 trên 2–3 điện thoại (Snapdragon / Dimensity / Tensor) và NVIDIA + AMD + Intel | 3 ngày |

Tổng ≈ 5–7 tuần. Thứ tự này cho phép ship giá trị sớm: sau bước 3 đã có Smart Quality (bitrate/FEC/FPS/pacing) chạy với **mọi** client hiện tại.

---

## 8. Rủi ro & lưu ý

1. **Đổi resolution trên decoder lỗi adaptive playback** (một số MediaTek/Intel đã bị blacklist ở `MediaCodecHelper.java:125`) → chỉ đổi khi client gửi `APOLLO_CFF_DYNAMIC_RESOLUTION`; thêm kill-switch pref.
2. **IDR burst khi soft reinit** → pacing thích ứng + giới hạn ≥ 3 s giữa 2 lần đổi rung; cân nhắc intra-refresh (`nvenc_intra_refresh`) cho Aggressive.
3. **ENet RTT thô (ms, gồm thời gian service của client)** → dùng làm tín hiệu phụ; tín hiệu chính là OWD trendline (µs) khi có client mới.
4. **`video::config_t` chỉ được append** (comment ở video.h:24) — tuân thủ tuyệt đối.
5. **ENet không thread-safe** → mọi đọc `peer->*` và gửi control message làm trong control thread; controller nhận mẫu từ video thread qua mutex ngắn/ring buffer.
6. **AMF qua FFmpeg có thể không đổi bitrate runtime** → soft reinit có rate-limit; cần verify bản FFmpeg trong build-deps.
7. **NVENC reconfigure đổi framerate**: verify trên driver hiện hành; nếu lỗi → chỉ đổi bitrate (fps giữ ở rate-control, encode ít frame hơn ⇒ tính lại bitrate tương đương `kbps * client_fps / fps`).
8. **Multi-client**: route audio host là global; Smart Quality per-session (mỗi session encoder riêng) nhưng chia chung Wi-Fi → controller mỗi session tự lùi khi nghẽn (AIMD hội tụ công bằng).
9. **Va chạm type với upstream**: dùng `0x31xx`, ghi rõ trong `ApolloExt.h`; nếu upstream Apollo nhận PR thì thống nhất lại.

## 9. Tối ưu pipeline ngoài 2 tính năng (quick wins latency)
- Aggressive: NVENC P1 + ULL (đã có tuningInfo ULL ở nvenc_base.cpp:217), tắt two-pass, VBV 1 frame (đã có), HAGS realtime.
- `double_refreshrate` cho virtual display → giảm thời gian chờ frame capture trung bình ~½ chu kỳ.
- Pacing theo capacity thay cho 800 Mbps cố định (tránh tràn queue AP với IDR).
- QoS DSCP → WMM AC_VI/AC_VO trên Wi-Fi.
- Client: frame pacing “lowest latency”, KEY_LOW_LATENCY + Wi-Fi low-latency lock (đã có), ưu tiên màn 120 Hz.
- Hậu MVP: gửi theo slice (NVENC `enableSubFrameWrite` / slice offsets) để bắt đầu truyền trước khi frame encode xong (−1–2 ms @1080p).
