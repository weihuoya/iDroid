// SPDX-License-Identifier: GPL-3.0-or-later

// The Linux host's display placeholder. The Android host presents through an AImageReader
// and AHardwareBuffer (display_out.hpp); a Linux display backend (DMA-BUF/KMS or Wayland)
// is a later step. Headless GPU tests do not pass --display, so this class is only there to
// keep the host buildable and to report that no display is attached.
#pragma once
#include <cstdint>
#include <string>

class DisplayOut {
 public:
  explicit DisplayOut(void (*say)(const char* fmt, ...)) : say_(say) {}

  bool start(uint32_t width, uint32_t height, const std::string&) {
    width_ = width;
    height_ = height;
    // On Linux the library opens its own SDL3 Wayland window from RvgWindowConfig;
    // this host only supplies the mode size and says that a display exists.
    say_("the display: SDL3 Wayland window via reims-vgpu");
    started_ = true;
    return true;
  }

  void* window() const { return nullptr; }
  uint32_t width() const { return width_; }
  uint32_t height() const { return height_; }
  // The library's window shows what is presented; the host posts the present (kPresent)
  // and the library draws it into that window. False here made present() refuse every
  // frame, so the window never got one.
  bool showing() { return started_; }
  // The library's window presents from its own swapchain; no copy notice comes.
  bool waits_for_copy() const { return false; }
  uint64_t drawn() { return 0; }
  bool wait_drawn(uint64_t /*before*/, int /*ms*/) { return false; }
  void note_presented() {}

 private:
  void (*say_)(const char* fmt, ...);
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  bool started_ = false;
};
