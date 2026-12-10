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
    say_("the display: no Linux display backend; frames fall back to the panel link");
    return false;
  }

  void* window() const { return nullptr; }
  uint32_t width() const { return width_; }
  uint32_t height() const { return height_; }
  bool showing() { return false; }
  uint64_t drawn() { return 0; }
  bool wait_drawn(uint64_t /*before*/, int /*ms*/) { return false; }
  void note_presented() {}

 private:
  void (*say_)(const char* fmt, ...);
  uint32_t width_ = 0;
  uint32_t height_ = 0;
};
