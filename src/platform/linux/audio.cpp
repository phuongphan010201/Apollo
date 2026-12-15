/**
 * @file src/platform/linux/audio.cpp
 * @brief Definitions for audio control on Linux.
 */
// standard includes
#include <atomic>
#include <bitset>
#include <sstream>
#include <thread>

// lib includes
#include <boost/regex.hpp>
#include <pulse/error.h>
#include <pulse/pulseaudio.h>
#include <pulse/simple.h>

// local includes
#include "src/audio_router.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/thread_safe.h"

namespace platf {
  using namespace std::literals;

  constexpr pa_channel_position_t position_mapping[] {
    PA_CHANNEL_POSITION_FRONT_LEFT,
    PA_CHANNEL_POSITION_FRONT_RIGHT,
    PA_CHANNEL_POSITION_FRONT_CENTER,
    PA_CHANNEL_POSITION_LFE,
    PA_CHANNEL_POSITION_REAR_LEFT,
    PA_CHANNEL_POSITION_REAR_RIGHT,
    PA_CHANNEL_POSITION_SIDE_LEFT,
    PA_CHANNEL_POSITION_SIDE_RIGHT,
  };

  std::string to_string(const char *name, const std::uint8_t *mapping, int channels) {
    std::stringstream ss;

    ss << "rate=48000 sink_name="sv << name << " format=float channels="sv << channels << " channel_map="sv;
    std::for_each_n(mapping, channels - 1, [&ss](std::uint8_t pos) {
      ss << pa_channel_position_to_string(position_mapping[pos]) << ',';
    });

    ss << pa_channel_position_to_string(position_mapping[mapping[channels - 1]]);

    ss << " sink_properties=device.description="sv << name;
    auto result = ss.str();

    BOOST_LOG(debug) << "null-sink args: "sv << result;
    return result;
  }

  struct mic_attr_t: public mic_t {
    util::safe_ptr<pa_simple, pa_simple_free> mic;

    capture_e sample(std::vector<float> &sample_buf) override {
      auto sample_size = sample_buf.size();

      auto buf = sample_buf.data();
      int status;
      if (pa_simple_read(mic.get(), buf, sample_size * sizeof(float), &status)) {
        BOOST_LOG(error) << "pa_simple_read() failed: "sv << pa_strerror(status);

        return capture_e::error;
      }

      return capture_e::ok;
    }
  };

  std::unique_ptr<mic_t> microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, std::string source_name) {
    auto mic = std::make_unique<mic_attr_t>();

    pa_sample_spec ss {PA_SAMPLE_FLOAT32, sample_rate, (std::uint8_t) channels};
    pa_channel_map pa_map;

    pa_map.channels = channels;
    std::for_each_n(pa_map.map, pa_map.channels, [mapping](auto &channel) mutable {
      channel = position_mapping[*mapping++];
    });

    pa_buffer_attr pa_attr = {
      .maxlength = uint32_t(-1),
      .tlength = uint32_t(-1),
      .prebuf = uint32_t(-1),
      .minreq = uint32_t(-1),
      .fragsize = uint32_t(frame_size * channels * sizeof(float))
    };

    int status;

    mic->mic.reset(
      pa_simple_new(nullptr, "sunshine", pa_stream_direction_t::PA_STREAM_RECORD, source_name.c_str(), "sunshine-record", &ss, &pa_map, &pa_attr, &status)
    );

    if (!mic->mic) {
      auto err_str = pa_strerror(status);
      BOOST_LOG(error) << "pa_simple_new() failed: "sv << err_str;
      return nullptr;
    }

    return mic;
  }

  /**
   * @brief Opalla audio routing: plays the host speaker path on a real sink.
   *
   * The capture thread pushes 5 ms blocks into a lock-free ring; this thread feeds a low latency
   * playback stream from it. pa_simple_write() blocks on the server's buffer, so the device clock
   * paces the loop. Works with PulseAudio and with PipeWire (pipewire-pulse).
   */
  class host_render_pulse_t: public host_render_t {
  public:
    host_render_pulse_t(int channels, std::uint32_t sample_rate):
        channels_ {channels},
        sample_rate_ {sample_rate},
        block_frames_ {std::max<std::uint32_t>(1, sample_rate / 200)},  // 5 ms
        ring_ {sample_rate / 5, channels} {  // 200 ms of headroom, normally ~10 ms are used
    }

    ~host_render_pulse_t() override {
      running_.store(false);
      if (thread_.joinable()) {
        thread_.join();
      }
      if (underruns_ || overflows_) {
        BOOST_LOG(info) << "Host audio render stats: "sv << underruns_ << " underruns, "sv << overflows_ << " overflows"sv;
      }
    }

    bool start(const std::string &sink_name, const std::uint8_t *mapping) {
      pa_sample_spec ss {PA_SAMPLE_FLOAT32, sample_rate_, (std::uint8_t) channels_};
      pa_channel_map pa_map;
      pa_map.channels = channels_;
      for (int x = 0; x < channels_; ++x) {
        // Same channel order as the capture stream, so the samples land on the right speakers
        pa_map.map[x] = position_mapping[mapping ? mapping[x] : x];
      }

      const auto block_bytes = std::uint32_t(block_frames_ * channels_ * sizeof(float));
      pa_buffer_attr attr {
        .maxlength = std::uint32_t(-1),
        .tlength = 2 * block_bytes,  // ~10 ms queued in the server
        .prebuf = block_bytes,
        .minreq = block_bytes,
        .fragsize = std::uint32_t(-1),
      };

      int status;
      stream_.reset(pa_simple_new(nullptr, "Opalla", PA_STREAM_PLAYBACK, sink_name.empty() ? nullptr : sink_name.c_str(), "opalla-host-speakers", &ss, &pa_map, &attr, &status));
      if (!stream_) {
        BOOST_LOG(error) << "Host audio render: pa_simple_new() failed for ["sv << sink_name << "]: "sv << pa_strerror(status);
        return false;
      }

      active_.store(true);
      thread_ = std::thread {&host_render_pulse_t::run, this};
      BOOST_LOG(info) << "Host audio render: "sv << channels_ << " ch on ["sv << sink_name << "], block "sv << block_frames_ * 1000.0 / sample_rate_ << " ms"sv;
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
    void run() {
      std::vector<float> buf(block_frames_ * channels_);
      const std::size_t target_fill = 2 * block_frames_;

      while (running_.load(std::memory_order_relaxed)) {
        // Clock drift between the virtual sink (capture) and this sink: keep the ring near its
        // target by dropping a single frame now and then, or resync after a stall.
        auto fill = ring_.size_frames();
        if (fill > target_fill * 4) {
          ring_.skip(fill - target_fill);
        } else if (fill > target_fill + block_frames_) {
          ring_.skip(1);
        }

        const auto got = ring_.read(buf.data(), block_frames_);
        if (got < block_frames_) {
          // Not enough audio: play silence rather than stalling the stream
          std::fill(buf.begin() + got * channels_, buf.end(), 0.0f);
          if (got > 0) {
            ++underruns_;
          }
        }

        int status;
        if (pa_simple_write(stream_.get(), buf.data(), buf.size() * sizeof(float), &status) < 0) {
          BOOST_LOG(warning) << "Host audio render: pa_simple_write() failed: "sv << pa_strerror(status);
          break;
        }

        const auto server_latency_us = pa_simple_get_latency(stream_.get(), &status);
        latency_ms_.store((int) (server_latency_us / 1000 + ring_.size_frames() * 1000 / sample_rate_), std::memory_order_relaxed);
      }

      active_.store(false);
    }

    int channels_;
    std::uint32_t sample_rate_;
    std::uint32_t block_frames_;
    ::audio::spsc_ring_t ring_;
    util::safe_ptr<pa_simple, pa_simple_free> stream_;
    std::thread thread_;
    std::atomic<bool> running_ {true};
    std::atomic<bool> active_ {false};
    std::atomic<int> latency_ms_ {0};
    std::atomic<std::uint64_t> underruns_ {0};
    std::atomic<std::uint64_t> overflows_ {0};
  };

  namespace pa {
    template<bool B, class T>
    struct add_const_helper;

    template<class T>
    struct add_const_helper<true, T> {
      using type = const std::remove_pointer_t<T> *;
    };

    template<class T>
    struct add_const_helper<false, T> {
      using type = const T *;
    };

    template<class T>
    using add_const_t = typename add_const_helper<std::is_pointer_v<T>, T>::type;

    template<class T>
    void pa_free(T *p) {
      pa_xfree(p);
    }

    using ctx_t = util::safe_ptr<pa_context, pa_context_unref>;
    using loop_t = util::safe_ptr<pa_mainloop, pa_mainloop_free>;
    using op_t = util::safe_ptr<pa_operation, pa_operation_unref>;
    using string_t = util::safe_ptr<char, pa_free<char>>;

    template<class T>
    using cb_simple_t = std::function<void(ctx_t::pointer, add_const_t<T> i)>;

    template<class T>
    void cb(ctx_t::pointer ctx, add_const_t<T> i, void *userdata) {
      auto &f = *(cb_simple_t<T> *) userdata;

      // Cannot similarly filter on eol here. Unless reported otherwise assume
      // we have no need for special filtering like cb?
      f(ctx, i);
    }

    template<class T>
    using cb_t = std::function<void(ctx_t::pointer, add_const_t<T> i, int eol)>;

    template<class T>
    void cb(ctx_t::pointer ctx, add_const_t<T> i, int eol, void *userdata) {
      auto &f = *(cb_t<T> *) userdata;

      // For some reason, pulseaudio calls this callback after disconnecting
      if (i && eol) {
        return;
      }

      f(ctx, i, eol);
    }

    void cb_i(ctx_t::pointer ctx, std::uint32_t i, void *userdata) {
      auto alarm = (safe::alarm_raw_t<int> *) userdata;

      alarm->ring(i);
    }

    void ctx_state_cb(ctx_t::pointer ctx, void *userdata) {
      auto &f = *(std::function<void(ctx_t::pointer)> *) userdata;

      f(ctx);
    }

    void success_cb(ctx_t::pointer ctx, int status, void *userdata) {
      assert(userdata != nullptr);

      auto alarm = (safe::alarm_raw_t<int> *) userdata;
      alarm->ring(status ? 0 : 1);
    }

    class server_t: public audio_control_t {
      enum ctx_event_e : int {
        ready,
        terminated,
        failed
      };

    public:
      loop_t loop;
      ctx_t ctx;
      std::string requested_sink;

      struct {
        std::uint32_t stereo = PA_INVALID_INDEX;
        std::uint32_t surround51 = PA_INVALID_INDEX;
        std::uint32_t surround71 = PA_INVALID_INDEX;
      } index;

      std::unique_ptr<safe::event_t<ctx_event_e>> events;
      std::unique_ptr<std::function<void(ctx_t::pointer)>> events_cb;

      std::thread worker;

      int init() {
        events = std::make_unique<safe::event_t<ctx_event_e>>();
        loop.reset(pa_mainloop_new());
        ctx.reset(pa_context_new(pa_mainloop_get_api(loop.get()), "sunshine"));

        events_cb = std::make_unique<std::function<void(ctx_t::pointer)>>([this](ctx_t::pointer ctx) {
          switch (pa_context_get_state(ctx)) {
            case PA_CONTEXT_READY:
              events->raise(ready);
              break;
            case PA_CONTEXT_TERMINATED:
              BOOST_LOG(debug) << "Pulseadio context terminated"sv;
              events->raise(terminated);
              break;
            case PA_CONTEXT_FAILED:
              BOOST_LOG(debug) << "Pulseadio context failed"sv;
              events->raise(failed);
              break;
            case PA_CONTEXT_CONNECTING:
              BOOST_LOG(debug) << "Connecting to pulseaudio"sv;
            case PA_CONTEXT_UNCONNECTED:
            case PA_CONTEXT_AUTHORIZING:
            case PA_CONTEXT_SETTING_NAME:
              break;
          }
        });

        pa_context_set_state_callback(ctx.get(), ctx_state_cb, events_cb.get());

        auto status = pa_context_connect(ctx.get(), nullptr, PA_CONTEXT_NOFLAGS, nullptr);
        if (status) {
          BOOST_LOG(error) << "Couldn't connect to pulseaudio: "sv << pa_strerror(status);
          return -1;
        }

        worker = std::thread {
          [](loop_t::pointer loop) {
            int retval;
            auto status = pa_mainloop_run(loop, &retval);

            if (status < 0) {
              BOOST_LOG(error) << "Couldn't run pulseaudio main loop"sv;
              return;
            }
          },
          loop.get()
        };

        auto event = events->pop();
        if (event == failed) {
          return -1;
        }

        return 0;
      }

      int load_null(const char *name, const std::uint8_t *channel_mapping, int channels) {
        auto alarm = safe::make_alarm<int>();

        op_t op {
          pa_context_load_module(
            ctx.get(),
            "module-null-sink",
            to_string(name, channel_mapping, channels).c_str(),
            cb_i,
            alarm.get()
          ),
        };

        alarm->wait();
        return *alarm->status();
      }

      int unload_null(std::uint32_t i) {
        if (i == PA_INVALID_INDEX) {
          return 0;
        }

        auto alarm = safe::make_alarm<int>();

        op_t op {
          pa_context_unload_module(ctx.get(), i, success_cb, alarm.get())
        };

        alarm->wait();

        if (*alarm->status()) {
          BOOST_LOG(error) << "Couldn't unload null-sink with index ["sv << i << "]: "sv << pa_strerror(pa_context_errno(ctx.get()));
          return -1;
        }

        return 0;
      }

      std::optional<sink_t> sink_info() override {
        constexpr auto stereo = "sink-sunshine-stereo";
        constexpr auto surround51 = "sink-sunshine-surround51";
        constexpr auto surround71 = "sink-sunshine-surround71";

        auto alarm = safe::make_alarm<int>();

        sink_t sink;

        // Count of all virtual sinks that are created by us
        int nullcount = 0;

        cb_t<pa_sink_info *> f = [&](ctx_t::pointer ctx, const pa_sink_info *sink_info, int eol) {
          if (!sink_info) {
            if (!eol) {
              BOOST_LOG(error) << "Couldn't get pulseaudio sink info: "sv << pa_strerror(pa_context_errno(ctx));

              alarm->ring(-1);
            }

            alarm->ring(0);
            return;
          }

          // Ensure Sunshine won't create a sink that already exists.
          if (!std::strcmp(sink_info->name, stereo)) {
            index.stereo = sink_info->owner_module;

            ++nullcount;
          } else if (!std::strcmp(sink_info->name, surround51)) {
            index.surround51 = sink_info->owner_module;

            ++nullcount;
          } else if (!std::strcmp(sink_info->name, surround71)) {
            index.surround71 = sink_info->owner_module;

            ++nullcount;
          }
        };

        op_t op {pa_context_get_sink_info_list(ctx.get(), cb<pa_sink_info *>, &f)};

        if (!op) {
          BOOST_LOG(error) << "Couldn't create card info operation: "sv << pa_strerror(pa_context_errno(ctx.get()));

          return std::nullopt;
        }

        alarm->wait();

        if (*alarm->status()) {
          return std::nullopt;
        }

        auto sink_name = get_default_sink_name();
        sink.host = sink_name;

        if (index.stereo == PA_INVALID_INDEX) {
          index.stereo = load_null(stereo, speaker::map_stereo, sizeof(speaker::map_stereo));
          if (index.stereo == PA_INVALID_INDEX) {
            BOOST_LOG(warning) << "Couldn't create virtual sink for stereo: "sv << pa_strerror(pa_context_errno(ctx.get()));
          } else {
            ++nullcount;
          }
        }

        if (index.surround51 == PA_INVALID_INDEX) {
          index.surround51 = load_null(surround51, speaker::map_surround51, sizeof(speaker::map_surround51));
          if (index.surround51 == PA_INVALID_INDEX) {
            BOOST_LOG(warning) << "Couldn't create virtual sink for surround-51: "sv << pa_strerror(pa_context_errno(ctx.get()));
          } else {
            ++nullcount;
          }
        }

        if (index.surround71 == PA_INVALID_INDEX) {
          index.surround71 = load_null(surround71, speaker::map_surround71, sizeof(speaker::map_surround71));
          if (index.surround71 == PA_INVALID_INDEX) {
            BOOST_LOG(warning) << "Couldn't create virtual sink for surround-71: "sv << pa_strerror(pa_context_errno(ctx.get()));
          } else {
            ++nullcount;
          }
        }

        if (sink_name.empty()) {
          BOOST_LOG(warning) << "Couldn't find an active default sink. Continuing with virtual audio only."sv;
        }

        if (nullcount == 3) {
          sink.null = std::make_optional(sink_t::null_t {stereo, surround51, surround71});
        }

        return std::make_optional(std::move(sink));
      }

      std::string get_default_sink_name() {
        std::string sink_name;
        auto alarm = safe::make_alarm<int>();

        cb_simple_t<pa_server_info *> server_f = [&](ctx_t::pointer ctx, const pa_server_info *server_info) {
          if (!server_info) {
            BOOST_LOG(error) << "Couldn't get pulseaudio server info: "sv << pa_strerror(pa_context_errno(ctx));
            alarm->ring(-1);
          }

          if (server_info->default_sink_name) {
            sink_name = server_info->default_sink_name;
          }
          alarm->ring(0);
        };

        op_t server_op {pa_context_get_server_info(ctx.get(), cb<pa_server_info *>, &server_f)};
        alarm->wait();
        // No need to check status. If it failed just return default name.
        return sink_name;
      }

      std::string get_monitor_name(const std::string &sink_name) {
        std::string monitor_name;
        auto alarm = safe::make_alarm<int>();

        if (sink_name.empty()) {
          return monitor_name;
        }

        cb_t<pa_sink_info *> sink_f = [&](ctx_t::pointer ctx, const pa_sink_info *sink_info, int eol) {
          if (!sink_info) {
            if (!eol) {
              BOOST_LOG(error) << "Couldn't get pulseaudio sink info for ["sv << sink_name
                               << "]: "sv << pa_strerror(pa_context_errno(ctx));
              alarm->ring(-1);
            }

            alarm->ring(0);
            return;
          }

          monitor_name = sink_info->monitor_source_name;
        };

        op_t sink_op {pa_context_get_sink_info_by_name(ctx.get(), sink_name.c_str(), cb<pa_sink_info *>, &sink_f)};

        alarm->wait();
        // No need to check status. If it failed just return default name.
        BOOST_LOG(info) << "Found default monitor by name: "sv << monitor_name;
        return monitor_name;
      }

      std::unique_ptr<mic_t> microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size) override {
        // Sink choice priority:
        // 1. Config sink
        // 2. Last sink swapped to (Usually virtual in this case)
        // 3. Default Sink
        // An attempt was made to always use default to match the switching mechanic,
        // but this happens right after the swap so the default returned by PA was not
        // the new one just set!
        auto sink_name = config::audio.sink;

        // Opalla mixer mode renders the host speakers from this capture. Capturing a configured
        // real sink would then capture our own playback (feedback loop): capture the virtual sink.
        if (config::audio_routing.mode == "mixer"sv && requested_sink.starts_with("sink-sunshine-"sv)) {
          sink_name = requested_sink;
        }

        if (sink_name.empty()) {
          sink_name = requested_sink;
        }
        if (sink_name.empty()) {
          sink_name = get_default_sink_name();
        }

        return ::platf::microphone(mapping, channels, sample_rate, frame_size, get_monitor_name(sink_name));
      }

      bool is_sink_available(const std::string &sink) override {
        BOOST_LOG(warning) << "audio_control_t::is_sink_available() unimplemented: "sv << sink;
        return true;
      }

      // ---- Opalla audio routing ----

      bool supports_host_render() const override {
        return true;
      }

      std::unique_ptr<host_render_t> host_renderer(const std::string &sink, const std::uint8_t *mapping, int channels, std::uint32_t sample_rate) override {
        auto renderer = std::make_unique<host_render_pulse_t>(channels, sample_rate);
        if (!renderer->start(sink, mapping)) {
          return nullptr;
        }
        return renderer;
      }

      /**
       * @brief Restores a sink's volume and mute state when destroyed.
       */
      class sink_volume_guard_t: public deinit_t {
      public:
        sink_volume_guard_t(server_t *server, std::string sink, pa_cvolume volume, int mute):
            server_ {server},
            sink_ {std::move(sink)},
            volume_ {volume},
            mute_ {mute} {
        }

        ~sink_volume_guard_t() override {
          server_->set_sink_volume(sink_, &volume_, mute_);
        }

      private:
        server_t *server_;
        std::string sink_;
        pa_cvolume volume_;
        int mute_;
      };

      int set_sink_volume(const std::string &sink, const pa_cvolume *volume, int mute) {
        auto alarm = safe::make_alarm<int>();
        op_t op {pa_context_set_sink_volume_by_name(ctx.get(), sink.c_str(), volume, success_cb, alarm.get())};
        if (!op) {
          return -1;
        }
        alarm->wait();

        auto mute_alarm = safe::make_alarm<int>();
        op_t mute_op {pa_context_set_sink_mute_by_name(ctx.get(), sink.c_str(), mute, success_cb, mute_alarm.get())};
        if (!mute_op) {
          return -1;
        }
        mute_alarm->wait();
        return *alarm->status() || *mute_alarm->status();
      }

      std::unique_ptr<deinit_t> normalize_sink_volume(const std::string &sink) override {
        pa_cvolume volume {};
        int mute = 0;
        bool found = false;
        auto alarm = safe::make_alarm<int>();

        cb_t<pa_sink_info *> sink_f = [&](ctx_t::pointer ctx, const pa_sink_info *sink_info, int eol) {
          if (!sink_info) {
            alarm->ring(found ? 0 : -1);
            return;
          }
          volume = sink_info->volume;
          mute = sink_info->mute;
          found = true;
        };

        op_t op {pa_context_get_sink_info_by_name(ctx.get(), sink.c_str(), cb<pa_sink_info *>, &sink_f)};
        if (!op) {
          return nullptr;
        }
        alarm->wait();
        if (!found || (pa_cvolume_max(&volume) >= PA_VOLUME_NORM && !mute)) {
          return nullptr;  // Unknown sink, or nothing to change
        }

        pa_cvolume full;
        pa_cvolume_set(&full, volume.channels, PA_VOLUME_NORM);
        if (set_sink_volume(sink, &full, 0)) {
          return nullptr;
        }

        BOOST_LOG(info) << "Virtual sink volume forced to 100% (was "sv << pa_cvolume_max(&volume) * 100 / PA_VOLUME_NORM << '%' << (mute ? ", muted"sv : ""sv) << ')';
        return std::make_unique<sink_volume_guard_t>(this, sink, volume, mute);
      }

      int set_sink(const std::string &sink) override {
        auto alarm = safe::make_alarm<int>();

        BOOST_LOG(info) << "Setting default sink to: ["sv << sink << "]"sv;
        op_t op {
          pa_context_set_default_sink(
            ctx.get(),
            sink.c_str(),
            success_cb,
            alarm.get()
          ),
        };

        if (!op) {
          BOOST_LOG(error) << "Couldn't create set default-sink operation: "sv << pa_strerror(pa_context_errno(ctx.get()));
          return -1;
        }

        alarm->wait();
        if (*alarm->status()) {
          BOOST_LOG(error) << "Couldn't set default-sink ["sv << sink << "]: "sv << pa_strerror(pa_context_errno(ctx.get()));

          return -1;
        }

        requested_sink = sink;

        return 0;
      }

      ~server_t() override {
        unload_null(index.stereo);
        unload_null(index.surround51);
        unload_null(index.surround71);

        if (worker.joinable()) {
          pa_context_disconnect(ctx.get());

          KITTY_WHILE_LOOP(auto event = events->pop(), event != terminated && event != failed, {
            event = events->pop();
          })

          pa_mainloop_quit(loop.get(), 0);
          worker.join();
        }
      }
    };
  }  // namespace pa

  std::unique_ptr<audio_control_t> audio_control() {
    auto audio = std::make_unique<pa::server_t>();

    if (audio->init()) {
      return nullptr;
    }

    return audio;
  }
}  // namespace platf
