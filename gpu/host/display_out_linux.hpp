// SPDX-License-Identifier: GPL-3.0-or-later

// The Linux host's display. The Android host presents through an AImageReader and
// AHardwareBuffer (display_out.hpp); on Linux the library opens its own SDL3 Wayland window
// from RvgWindowConfig, draws the presented surface into its swapchain on the library's
// window thread, and holds the surface until its next present. The host only supplies the
// window's mode and reports that a display is attached.
#pragma once
#include <chrono>
#include <cstdint>
#include <string>

#include "display_link.h"

class DisplayOut {
 public:
  // `say` writes a line of the host's log.
  explicit DisplayOut(void (*say)(const char* fmt, ...)) : say_(say) {}

  bool start(uint32_t width, uint32_t height, const std::string&) {
    width_ = width;
    height_ = height;
    say_("the display: SDL3 Wayland window via reims-vgpu");
    started_ = true;
    return true;
  }

  void* window() const { return nullptr; }
  uint32_t width() const { return width_; }
  uint32_t height() const { return height_; }
  int64_t display_period_ns() const { return 0; }

  // The library's window shows what is presented; the host posts the present (kPresent) and
  // the library draws it into that window.
  bool showing() const { return started_; }
  bool wait_until_showing(std::chrono::milliseconds) const { return started_; }

  // The SDL window has no app display-link feedback to record.
  void note_presented(uint32_t, uint64_t = 0) {}
  void forget_presented(uint32_t) {}
  void note_drawn(uint32_t) {}

  // The window keeps showing its last surface until the next present, so a clear posts
  // present 0 to the library as well.
  void hide() {}

 private:
  void (*say_)(const char* fmt, ...);
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  bool started_ = false;
};
