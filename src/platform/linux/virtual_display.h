/**
 * @file src/platform/linux/virtual_display.h
 * @brief Opalla virtual display on Linux: headless outputs of wlroots-based Wayland compositors.
 *
 * Windows uses the SudoVDA driver. On Linux, compositors built on wlroots can create "headless"
 * outputs on demand, which the Wayland capture backend (wlr-screencopy) can stream like any
 * monitor. Supported compositors:
 *  - sway      (`swaymsg create_output`, removed with `output <name> unplug`)
 *  - Hyprland  (`hyprctl output create headless <name>`, removed with `hyprctl output remove`)
 *
 * GNOME (Mutter), KDE Plasma (KWin) and X11 sessions are not supported: they have no equivalent
 * command line interface, and the capture backends Opalla uses can't read their virtual monitors.
 */
#pragma once

// standard includes
#include <optional>
#include <string>
#include <string_view>

namespace platf::vdisplay {
  enum class backend_e {
    none,  ///< No supported compositor in this session
    sway,
    hyprland,
  };

  /**
   * @brief Detect the compositor from the session environment (SWAYSOCK / HYPRLAND_INSTANCE_SIGNATURE).
   */
  backend_e detect();

  std::string_view to_string(backend_e backend);

  /**
   * @brief Whether a virtual display can be created in this session.
   */
  inline bool is_supported() {
    return detect() != backend_e::none;
  }

  /**
   * @brief Create a headless output with the given mode.
   * @param width Width in pixels.
   * @param height Height in pixels.
   * @param fps_milli Refresh rate in millihertz (60000 = 60 Hz), as used by the Windows driver.
   * @return The compositor's output name (e.g. "HEADLESS-1"), or `std::nullopt` on failure.
   */
  std::optional<std::string> create(int width, int height, int fps_milli);

  /**
   * @brief Remove an output created by create().
   */
  bool remove(const std::string &output_name);

  /**
   * @brief Index of a Wayland output in the capture backend's monitor list (the "output_name"
   *        Opalla uses on Linux is that index), or -1 if it isn't advertised (yet).
   */
  int capture_index_of(const std::string &output_name);
}  // namespace platf::vdisplay
