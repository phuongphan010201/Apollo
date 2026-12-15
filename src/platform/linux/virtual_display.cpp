/**
 * @file src/platform/linux/virtual_display.cpp
 * @brief Opalla virtual display on Linux (headless outputs of sway / Hyprland).
 */
// standard includes
#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <thread>
#include <vector>

// platform includes
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "src/logging.h"
#include "virtual_display.h"

extern char **environ;

using namespace std::literals;

namespace platf {
#ifdef SUNSHINE_BUILD_WAYLAND
  // Defined in wlgrab.cpp
  int wl_display_index_by_name(const std::string &name);
#endif
}  // namespace platf

namespace platf::vdisplay {
  namespace {
    struct run_result_t {
      int exit_code = -1;
      std::string output;  ///< stdout and stderr
    };

    /**
     * @brief Run a command without a shell (no quoting or injection issues) and capture its output.
     */
    run_result_t run(const std::vector<std::string> &argv, std::chrono::milliseconds timeout = 3s) {
      run_result_t result;
      int fds[2];
      if (pipe2(fds, O_CLOEXEC)) {
        return result;
      }

      posix_spawn_file_actions_t actions;
      posix_spawn_file_actions_init(&actions);
      posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
      posix_spawn_file_actions_adddup2(&actions, fds[1], STDERR_FILENO);

      std::vector<char *> args;
      for (const auto &arg : argv) {
        args.push_back(const_cast<char *>(arg.c_str()));
      }
      args.push_back(nullptr);

      pid_t pid;
      const int spawn_error = posix_spawnp(&pid, args[0], &actions, nullptr, args.data(), environ);
      posix_spawn_file_actions_destroy(&actions);
      close(fds[1]);
      if (spawn_error) {
        close(fds[0]);
        BOOST_LOG(debug) << "Virtual display: couldn't run "sv << argv[0] << ": "sv << strerror(spawn_error);
        return result;
      }

      const auto deadline = std::chrono::steady_clock::now() + timeout;
      char buf[4096];
      bool timed_out = false;
      while (true) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) {
          timed_out = true;
          break;
        }
        pollfd pfd {fds[0], POLLIN, 0};
        if (poll(&pfd, 1, (int) remaining) <= 0) {
          continue;  // Timeout or EINTR: the deadline check above decides
        }
        const auto n = read(fds[0], buf, sizeof(buf));
        if (n <= 0) {
          break;  // EOF
        }
        result.output.append(buf, (std::size_t) n);
      }
      close(fds[0]);

      if (timed_out) {
        kill(pid, SIGKILL);
        BOOST_LOG(warning) << "Virtual display: "sv << argv[0] << " timed out"sv;
      }

      int status = 0;
      waitpid(pid, &status, 0);
      result.exit_code = (!timed_out && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
      return result;
    }

    /// Output names from a JSON array of objects with a "name" member (swaymsg / hyprctl).
    std::set<std::string> names_from_json(const std::string &text) {
      std::set<std::string> names;
      auto json = nlohmann::json::parse(text, nullptr, false);
      if (!json.is_array()) {
        return names;
      }
      for (const auto &item : json) {
        if (item.is_object() && item.contains("name") && item["name"].is_string()) {
          names.insert(item["name"].get<std::string>());
        }
      }
      return names;
    }

    std::set<std::string> output_names(backend_e backend) {
      if (backend == backend_e::sway) {
        return names_from_json(run({"swaymsg", "-r", "-t", "get_outputs"}).output);
      }
      if (backend == backend_e::hyprland) {
        return names_from_json(run({"hyprctl", "-j", "monitors", "all"}).output);
      }
      return {};
    }

    /// The compositor adds the output asynchronously: wait for a name that wasn't there before.
    std::optional<std::string> wait_for_new_output(backend_e backend, const std::set<std::string> &before) {
      for (int attempt = 0; attempt < 20; ++attempt) {
        for (const auto &name : output_names(backend)) {
          if (!before.contains(name)) {
            return name;
          }
        }
        std::this_thread::sleep_for(50ms);
      }
      return std::nullopt;
    }

    std::string hz_string(int fps_milli) {
      char buf[32];
      std::snprintf(buf, sizeof(buf), "%.3f", fps_milli / 1000.0);
      return buf;
    }

    std::optional<std::string> create_sway(int width, int height, int fps_milli) {
      const auto before = output_names(backend_e::sway);
      const auto created = run({"swaymsg", "create_output"});
      if (created.exit_code != 0) {
        BOOST_LOG(error) << "Virtual display: swaymsg create_output failed: "sv << created.output;
        return std::nullopt;
      }

      auto name = wait_for_new_output(backend_e::sway, before);
      if (!name) {
        BOOST_LOG(error) << "Virtual display: sway didn't report the new headless output"sv;
        return std::nullopt;
      }

      const auto mode = std::to_string(width) + 'x' + std::to_string(height) + '@' + hz_string(fps_milli) + "Hz";
      const auto configured = run({"swaymsg", "output", *name, "mode", "--custom", mode});
      if (configured.exit_code != 0) {
        BOOST_LOG(warning) << "Virtual display: couldn't set mode "sv << mode << " on "sv << *name << ": "sv << configured.output;
      }
      run({"swaymsg", "output", *name, "enable"});
      return name;
    }

    std::optional<std::string> create_hyprland(int width, int height, int fps_milli) {
      static std::atomic<int> counter {0};
      const auto before = output_names(backend_e::hyprland);

      // Recent Hyprland versions take a name; older ones ignore it and use HEADLESS-N
      const auto requested = "OPALLA-" + std::to_string(++counter);
      const auto created = run({"hyprctl", "output", "create", "headless", requested});
      if (created.exit_code != 0) {
        BOOST_LOG(error) << "Virtual display: hyprctl output create failed: "sv << created.output;
        return std::nullopt;
      }

      auto name = wait_for_new_output(backend_e::hyprland, before);
      if (!name) {
        BOOST_LOG(error) << "Virtual display: Hyprland didn't report the new headless output"sv;
        return std::nullopt;
      }

      const auto rule = *name + ',' + std::to_string(width) + 'x' + std::to_string(height) + '@' + hz_string(fps_milli) + ",auto,1";
      const auto configured = run({"hyprctl", "keyword", "monitor", rule});
      if (configured.exit_code != 0) {
        BOOST_LOG(warning) << "Virtual display: couldn't apply monitor rule "sv << rule << ": "sv << configured.output;
      }
      return name;
    }
  }  // namespace

  backend_e detect() {
    if (const char *sway = std::getenv("SWAYSOCK"); sway && *sway) {
      return backend_e::sway;
    }
    if (const char *hypr = std::getenv("HYPRLAND_INSTANCE_SIGNATURE"); hypr && *hypr) {
      return backend_e::hyprland;
    }
    return backend_e::none;
  }

  std::string_view to_string(backend_e backend) {
    switch (backend) {
      case backend_e::sway:
        return "sway";
      case backend_e::hyprland:
        return "Hyprland";
      case backend_e::none:
        break;
    }
    return "none";
  }

  std::optional<std::string> create(int width, int height, int fps_milli) {
    const auto backend = detect();
    if (width <= 0 || height <= 0) {
      return std::nullopt;
    }
    if (fps_milli <= 0) {
      fps_milli = 60000;
    }

    std::optional<std::string> name;
    switch (backend) {
      case backend_e::sway:
        name = create_sway(width, height, fps_milli);
        break;
      case backend_e::hyprland:
        name = create_hyprland(width, height, fps_milli);
        break;
      case backend_e::none:
        BOOST_LOG(warning) << "Virtual display: no supported compositor (sway or Hyprland) in this session"sv;
        return std::nullopt;
    }

    if (name) {
      BOOST_LOG(info) << "Virtual display: created "sv << *name << " ("sv << width << 'x' << height << '@' << hz_string(fps_milli)
                      << " Hz) on "sv << to_string(backend);
    }
    return name;
  }

  bool remove(const std::string &output_name) {
    run_result_t removed;
    switch (detect()) {
      case backend_e::sway:
        removed = run({"swaymsg", "output", output_name, "unplug"});
        break;
      case backend_e::hyprland:
        removed = run({"hyprctl", "output", "remove", output_name});
        break;
      case backend_e::none:
        return false;
    }
    if (removed.exit_code != 0) {
      BOOST_LOG(warning) << "Virtual display: couldn't remove "sv << output_name << ": "sv << removed.output;
      return false;
    }
    BOOST_LOG(info) << "Virtual display: removed "sv << output_name;
    return true;
  }

  int capture_index_of(const std::string &output_name) {
#ifdef SUNSHINE_BUILD_WAYLAND
    return platf::wl_display_index_by_name(output_name);
#else
    return -1;
#endif
  }
}  // namespace platf::vdisplay
