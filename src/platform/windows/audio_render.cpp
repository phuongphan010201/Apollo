/**
 * @file src/platform/windows/audio_render.cpp
 * @brief Low latency WASAPI renderer for the host speaker path of Apollo-LL audio routing.
 *
 * The capture thread pushes 5 ms blocks (48 kHz float) into a lock-free ring; a dedicated
 * MMCSS "Pro Audio" thread feeds the device from it. The device buffer is kept as empty as
 * possible (one engine period of padding) so the host speakers add as little latency as possible.
 */
// platform includes
#include <Audioclient.h>
#include <avrt.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <windows.h>

// standard includes
#include <algorithm>
#include <atomic>
#include <future>
#include <thread>

// local includes
#include "audio_render.h"
#include "src/audio_router.h"
#include "src/logging.h"

using namespace std::literals;

namespace platf::audio {
  namespace {
    /// Minimal COM smart pointer (the rest of the Windows audio code uses util::safe_ptr + INITGUID;
    /// this file uses __uuidof so it doesn't define the GUIDs a second time).
    template<class T>
    class com_ptr_t {
    public:
      com_ptr_t() = default;
      com_ptr_t(const com_ptr_t &) = delete;
      com_ptr_t &operator=(const com_ptr_t &) = delete;

      ~com_ptr_t() {
        reset();
      }

      void reset() {
        if (p_) {
          p_->Release();
          p_ = nullptr;
        }
      }

      T **put() {
        reset();
        return &p_;
      }

      T *get() const {
        return p_;
      }

      T *operator->() const {
        return p_;
      }

      explicit operator bool() const {
        return p_ != nullptr;
      }

    private:
      T *p_ = nullptr;
    };

    /// COM must be initialized on every thread that touches the audio objects.
    class co_init_guard_t {
    public:
      co_init_guard_t():
          hr_ {CoInitializeEx(nullptr, COINIT_MULTITHREADED)} {
      }

      ~co_init_guard_t() {
        if (SUCCEEDED(hr_)) {
          CoUninitialize();
        }
      }

    private:
      HRESULT hr_;
    };

    DWORD channel_mask_for(int channels) {
      switch (channels) {
        case 6:
          return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY | SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
        case 8:
          return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY | SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT | SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;
        default:
          return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
      }
    }

    WAVEFORMATEXTENSIBLE make_float_format(int channels, std::uint32_t sample_rate) {
      WAVEFORMATEXTENSIBLE fmt {};
      fmt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
      fmt.Format.nChannels = (WORD) channels;
      fmt.Format.nSamplesPerSec = sample_rate;
      fmt.Format.wBitsPerSample = 32;
      fmt.Format.nBlockAlign = (WORD) (channels * 4);
      fmt.Format.nAvgBytesPerSec = sample_rate * fmt.Format.nBlockAlign;
      fmt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
      fmt.Samples.wValidBitsPerSample = 32;
      fmt.dwChannelMask = channel_mask_for(channels);
      fmt.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
      return fmt;
    }

    class host_render_wasapi_t: public platf::host_render_t {
    public:
      host_render_wasapi_t(std::wstring device_id, int channels, std::uint32_t sample_rate):
          device_id_ {std::move(device_id)},
          channels_ {channels},
          sample_rate_ {sample_rate},
          ring_ {sample_rate / 5, channels} {  // 200 ms of headroom, normally ~10 ms are used
      }

      ~host_render_wasapi_t() override {
        running_.store(false);
        if (stop_event_) {
          SetEvent(stop_event_);
        }
        if (thread_.joinable()) {
          thread_.join();
        }
        if (stop_event_) {
          CloseHandle(stop_event_);
        }
        if (overflows_ || underruns_) {
          BOOST_LOG(info) << "Host audio render stats: "sv << underruns_ << " underruns, "sv << overflows_ << " overflows"sv;
        }
      }

      bool start() {
        stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stop_event_) {
          return false;
        }

        std::promise<bool> started;
        auto result = started.get_future();
        thread_ = std::thread {[this, started = std::move(started)]() mutable {
          run(started);
        }};

        if (!result.get()) {
          thread_.join();
          return false;
        }
        return true;
      }

      void push(const float *data, std::size_t frames) override {
        if (ring_.write(data, frames) < frames) {
          ++overflows_;
        }
      }

      int latency_ms() const override {
        return latency_ms_.load(std::memory_order_relaxed);
      }

      bool active() const override {
        return active_.load(std::memory_order_relaxed);
      }

    private:
      void run(std::promise<bool> &started) {
        co_init_guard_t co_init;

        if (!init()) {
          started.set_value(false);
          return;
        }

        active_.store(true);
        started.set_value(true);
        loop();
        active_.store(false);

        audio_client_->Stop();
        if (event_) {
          CloseHandle(event_);
          event_ = nullptr;
        }
      }

      bool init() {
        com_ptr_t<IMMDeviceEnumerator> enumerator;
        auto hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void **) enumerator.put());
        if (FAILED(hr)) {
          BOOST_LOG(error) << "Host audio render: couldn't create device enumerator [0x"sv << util::hex(hr).to_string_view() << ']';
          return false;
        }

        hr = enumerator->GetDevice(device_id_.c_str(), device_.put());
        if (FAILED(hr)) {
          BOOST_LOG(error) << "Host audio render: device not found [0x"sv << util::hex(hr).to_string_view() << ']';
          return false;
        }

        auto fmt = make_float_format(channels_, sample_rate_);
        bool initialized = false;

        // Low latency path: IAudioClient3 lets us use the smallest engine period the driver
        // supports (often ~2.7 ms instead of 10 ms). It requires a format the engine accepts
        // without conversion, so fall back to the classic path when it fails.
        com_ptr_t<IAudioClient3> client3;
        if (SUCCEEDED(device_->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr, (void **) client3.put()))) {
          UINT32 default_period = 0, fundamental_period = 0, min_period = 0, max_period = 0;
          hr = client3->GetSharedModeEnginePeriod((WAVEFORMATEX *) &fmt, &default_period, &fundamental_period, &min_period, &max_period);
          if (SUCCEEDED(hr) && min_period > 0) {
            hr = client3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, min_period, (WAVEFORMATEX *) &fmt, nullptr);
            if (SUCCEEDED(hr)) {
              initialized = true;
              period_frames_ = min_period;
              client3->QueryInterface(__uuidof(IAudioClient), (void **) audio_client_.put());
            }
          }
        }

        if (!initialized) {
          hr = device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **) audio_client_.put());
          if (FAILED(hr)) {
            BOOST_LOG(error) << "Host audio render: couldn't activate audio client [0x"sv << util::hex(hr).to_string_view() << ']';
            return false;
          }

          constexpr REFERENCE_TIME buffer_duration = 10 * 10000;  // 10 ms in 100 ns units
          hr = audio_client_->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            buffer_duration,
            0,
            (WAVEFORMATEX *) &fmt,
            nullptr
          );
          if (FAILED(hr)) {
            BOOST_LOG(error) << "Host audio render: couldn't initialize audio client [0x"sv << util::hex(hr).to_string_view() << ']';
            return false;
          }
          period_frames_ = sample_rate_ / 100;
        }

        if (!audio_client_) {
          return false;
        }

        if (FAILED(audio_client_->GetBufferSize(&buffer_frames_))) {
          return false;
        }

        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event_ || FAILED(audio_client_->SetEventHandle(event_))) {
          return false;
        }

        if (FAILED(audio_client_->GetService(__uuidof(IAudioRenderClient), (void **) render_client_.put()))) {
          return false;
        }

        REFERENCE_TIME stream_latency = 0;
        audio_client_->GetStreamLatency(&stream_latency);
        device_latency_ms_ = (int) (stream_latency / 10000);

        // Start with one period of silence so the first callback doesn't underrun
        BYTE *data = nullptr;
        if (SUCCEEDED(render_client_->GetBuffer(period_frames_, &data))) {
          render_client_->ReleaseBuffer(period_frames_, AUDCLNT_BUFFERFLAGS_SILENT);
        }

        if (FAILED(audio_client_->Start())) {
          return false;
        }

        BOOST_LOG(info) << "Host audio render: "sv << channels_ << " ch, period "sv << period_frames_ * 1000.0 / sample_rate_
                        << " ms, buffer "sv << buffer_frames_ * 1000.0 / sample_rate_ << " ms ("sv
                        << (initialized ? "IAudioClient3 low latency"sv : "shared mode"sv) << ')';
        return true;
      }

      void loop() {
        DWORD task_index = 0;
        auto mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);

        // Keep about two engine periods queued in the ring: enough to absorb the 5 ms capture
        // blocks, small enough to stay low latency.
        const std::size_t target_fill = std::max<std::size_t>(2 * period_frames_, sample_rate_ / 200);
        HANDLE events[] = {event_, stop_event_};

        while (running_.load(std::memory_order_relaxed)) {
          const auto wait = WaitForMultipleObjects(2, events, FALSE, 200);
          if (wait == WAIT_OBJECT_0 + 1) {
            break;
          }

          UINT32 padding = 0;
          if (FAILED(audio_client_->GetCurrentPadding(&padding))) {
            BOOST_LOG(warning) << "Host audio render: device lost"sv;
            break;
          }

          // Clock drift between the virtual sink (capture clock) and this device: keep the ring
          // around its target by dropping a single frame now and then (inaudible), or resync
          // after a stall.
          auto fill = ring_.size_frames();
          if (fill > target_fill * 4) {
            ring_.skip(fill - target_fill);
          } else if (fill > target_fill + period_frames_) {
            ring_.skip(1);
          }
          fill = ring_.size_frames();

          const UINT32 room = buffer_frames_ - padding;
          UINT32 frames = std::min<UINT32>(room, (UINT32) fill);
          if (padding + frames < period_frames_) {
            // Not enough audio to cover the next period: pad with silence instead of underrunning
            frames = std::min<UINT32>(room, period_frames_ - padding);
          }
          if (frames == 0) {
            continue;
          }

          BYTE *data = nullptr;
          if (FAILED(render_client_->GetBuffer(frames, &data))) {
            BOOST_LOG(warning) << "Host audio render: GetBuffer failed"sv;
            break;
          }

          auto out = reinterpret_cast<float *>(data);
          const auto got = ring_.read(out, frames);
          if (got < frames) {
            std::fill(out + got * channels_, out + (std::size_t) frames * channels_, 0.0f);
            if (got > 0) {
              ++underruns_;
            }
          }
          render_client_->ReleaseBuffer(frames, 0);

          latency_ms_.store(device_latency_ms_ + (int) ((padding + frames + ring_.size_frames()) * 1000 / sample_rate_), std::memory_order_relaxed);
        }

        if (mmcss) {
          AvRevertMmThreadCharacteristics(mmcss);
        }
      }

      std::wstring device_id_;
      int channels_;
      std::uint32_t sample_rate_;
      ::audio::spsc_ring_t ring_;

      com_ptr_t<IMMDevice> device_;
      com_ptr_t<IAudioClient> audio_client_;
      com_ptr_t<IAudioRenderClient> render_client_;
      HANDLE event_ = nullptr;
      HANDLE stop_event_ = nullptr;
      UINT32 buffer_frames_ = 0;
      UINT32 period_frames_ = 480;
      int device_latency_ms_ = 0;

      std::thread thread_;
      std::atomic<bool> running_ {true};
      std::atomic<bool> active_ {false};
      std::atomic<int> latency_ms_ {0};
      std::atomic<std::uint64_t> overflows_ {0};
      std::atomic<std::uint64_t> underruns_ {0};
    };

    class endpoint_volume_guard_t: public platf::deinit_t {
    public:
      endpoint_volume_guard_t(std::wstring device_id, float previous_level, BOOL previous_mute):
          device_id_ {std::move(device_id)},
          previous_level_ {previous_level},
          previous_mute_ {previous_mute} {
      }

      ~endpoint_volume_guard_t() override {
        // May run on any thread: initialize COM locally and look the endpoint up again
        co_init_guard_t co_init;
        com_ptr_t<IMMDeviceEnumerator> enumerator;
        com_ptr_t<IMMDevice> device;
        com_ptr_t<IAudioEndpointVolume> volume;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void **) enumerator.put())) &&
            SUCCEEDED(enumerator->GetDevice(device_id_.c_str(), device.put())) &&
            SUCCEEDED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void **) volume.put()))) {
          volume->SetMasterVolumeLevelScalar(previous_level_, nullptr);
          volume->SetMute(previous_mute_, nullptr);
        }
      }

    private:
      std::wstring device_id_;
      float previous_level_;
      BOOL previous_mute_;
    };
  }  // namespace

  std::unique_ptr<platf::host_render_t> make_wasapi_host_renderer(const std::wstring &device_id, int channels, std::uint32_t sample_rate) {
    auto renderer = std::make_unique<host_render_wasapi_t>(device_id, channels, sample_rate);
    if (!renderer->start()) {
      return nullptr;
    }
    return renderer;
  }

  std::unique_ptr<platf::deinit_t> make_endpoint_volume_guard(const std::wstring &device_id) {
    co_init_guard_t co_init;
    com_ptr_t<IMMDeviceEnumerator> enumerator;
    com_ptr_t<IMMDevice> device;
    com_ptr_t<IAudioEndpointVolume> volume;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void **) enumerator.put())) ||
        FAILED(enumerator->GetDevice(device_id.c_str(), device.put())) ||
        FAILED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void **) volume.put()))) {
      return nullptr;
    }

    float level = 1.0f;
    BOOL mute = FALSE;
    volume->GetMasterVolumeLevelScalar(&level);
    volume->GetMute(&mute);
    if (level >= 0.999f && !mute) {
      return nullptr;  // Nothing to change or restore
    }

    volume->SetMasterVolumeLevelScalar(1.0f, nullptr);
    volume->SetMute(FALSE, nullptr);
    BOOST_LOG(info) << "Virtual sink volume forced to 100% (was "sv << (int) (level * 100) << '%' << (mute ? ", muted"sv : ""sv) << ')';
    return std::make_unique<endpoint_volume_guard_t>(device_id, level, mute);
  }
}  // namespace platf::audio
