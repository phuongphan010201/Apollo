/**
 * @file src/platform/windows/audio_render.h
 * @brief Low latency WASAPI renderer for the host speaker path of Apollo-LL audio routing.
 */
#pragma once

// standard includes
#include <cstdint>
#include <memory>
#include <string>

// local includes
#include "src/platform/common.h"

namespace platf::audio {
  /**
   * @brief Open a shared-mode, event driven WASAPI render stream on @p device_id.
   *        Uses IAudioClient3 minimum engine periods when the format allows it.
   * @return `nullptr` if the device can't be opened.
   */
  std::unique_ptr<platf::host_render_t> make_wasapi_host_renderer(const std::wstring &device_id, int channels, std::uint32_t sample_rate);

  /**
   * @brief Set an endpoint to 100 % volume and unmute it; the guard restores the previous state.
   * @return `nullptr` on failure.
   */
  std::unique_ptr<platf::deinit_t> make_endpoint_volume_guard(const std::wstring &device_id);
}  // namespace platf::audio
