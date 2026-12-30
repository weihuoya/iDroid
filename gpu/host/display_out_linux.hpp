// SPDX-License-Identifier: GPL-3.0-or-later

// The Linux host's display. The library opens its SDL3 Wayland window from RvgWindowConfig and
// draws on its render thread. Window callbacks report visibility, the screen's refresh period and
// each presented frame; presents and frames are matched in their order (swap_images.hpp).
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <time.h>
#include <utility>

#include "display_link.h"
#include "display_pace.hpp"
#include "gpu_link.h"
#include "swap_images.hpp"

class DisplayOut {
 public:
  using Shown = idroid::gpulink::Shown;
  using CopyListener = std::function<void(uint64_t seqno)>;
  static constexpr uint64_t kLowRamBytes = 13ULL << 29;  // 6.5 GiB

  explicit DisplayOut(void (*say)(const char* fmt, ...)) : say_(say) {}

  bool start(uint32_t width, uint32_t height, const std::string&) {
    width_ = width;
    height_ = height;
    say_("the display: SDL3 Wayland window via reims-vgpu");
    return true;
  }

  void set_release_callback(DisplayPace::ReleaseFn fn, void* ctx, DisplayPace::AdmitFn admit = nullptr) {
    pace_.set_release_callback(fn, ctx, admit);
  }

  using ShowingFn = void (*)(void* ctx, bool showing, bool defers_color);
  void set_showing_callback(ShowingFn fn, void* ctx) {
    std::lock_guard<std::mutex> hold(cb_lock_);
    showing_cb_ = fn;
    showing_ctx_ = ctx;
  }

  bool defer_release(uint64_t guest_period_ns, uint64_t name, uint64_t value) {
    return pace_.defer_release(guest_period_ns, name, value);
  }

  void begin_unname(uint64_t name) { pace_.begin_unname(name); }
  void end_unname(uint64_t name) { pace_.end_unname(name); }

  void set_copy_listener(CopyListener listener) {
    std::lock_guard<std::mutex> hold(lock_);
    copy_listener_ = std::move(listener);
  }

  static void on_visible(void* ctx, bool visible) {
    auto* self = static_cast<DisplayOut*>(ctx);
    const bool changed = self->showing_.exchange(visible, std::memory_order_acq_rel) != visible;
    self->pace_.set_active(visible);
    self->visible_changed_.notify_all();
    if (changed) {
      ShowingFn cb = nullptr;
      void* cb_ctx = nullptr;
      {
        std::lock_guard<std::mutex> hold(self->cb_lock_);
        cb = self->showing_cb_;
        cb_ctx = self->showing_ctx_;
      }
      self->say_("the display: the window %s", visible ? "shows" : "is hidden");
      if (cb) cb(cb_ctx, visible, false);
    }
  }

  static void on_refresh(void* ctx, uint64_t period_ns) {
    auto* self = static_cast<DisplayOut*>(ctx);
    const int64_t period = static_cast<int64_t>(period_ns);
    if (self->display_period_ns_.exchange(period, std::memory_order_relaxed) != period) {
      self->pace_.set_period(period);
      if (period > 0)
        self->say_("the display: refresh %.1f Hz (%llu ns)", 1e9 / static_cast<double>(period),
                   static_cast<unsigned long long>(period));
    }
  }

  static void on_presented(void* ctx) { static_cast<DisplayOut*>(ctx)->frame_presented(); }

  void* window() const { return nullptr; }
  uint32_t width() const { return width_; }
  uint32_t height() const { return height_; }
  int64_t display_period_ns() const { return display_period_ns_.load(std::memory_order_relaxed); }

  bool showing() const { return showing_.load(std::memory_order_acquire); }
  bool defers_color() const { return false; }
  bool wait_until_showing(std::chrono::milliseconds timeout, bool* still_hidden = nullptr) {
    if (still_hidden) *still_hidden = false;
    std::unique_lock<std::mutex> hold(lock_);
    const bool ok = visible_changed_.wait_for(hold, timeout, [&] { return showing(); });
    if (!ok && still_hidden) *still_hidden = !showing();
    return ok;
  }

  void note_presented(uint32_t swap, uint64_t not_before_ns = 0,
                      const DisplayColorState& color = {}) {
    std::lock_guard<std::mutex> hold(lock_);
    presents_.posted(swap, mono_ns(), not_before_ns, color);
  }

  void forget_presented(uint32_t swap) {
    std::lock_guard<std::mutex> hold(lock_);
    presents_.refused(swap);
  }

  void note_drawn(uint32_t swap) {
    std::lock_guard<std::mutex> hold(lock_);
    if (swap) presents_.drawn(swap, mono_ns());
  }

  // The control-ring sequence of the latest present. A frame can reach the render thread before
  // this sequence is recorded, so each side keeps its order and the two meet here. True means the
  // frame already came; the caller, which holds present_lock_, marks the copy drawn itself.
  bool note_posted(uint64_t seqno) {
    std::lock_guard<std::mutex> hold(lock_);
    if (frames_waiting_) {
      --frames_waiting_;
      return true;
    }
    posted_.push_back(seqno);
    return false;
  }

  int take_shown(Shown* out, int max, uint64_t timeout_ms, unsigned) {
    std::unique_lock<std::mutex> hold(lock_);
    shown_changed_.wait_for(hold, std::chrono::milliseconds(timeout_ms), [&] { return !shown_.empty(); });
    int n = 0;
    for (; n < max && !shown_.empty(); ++n) {
      out[n] = shown_.front();
      shown_.pop_front();
    }
    return n;
  }

  // The library shows the clear as well, so there is no separate host layer to hide.
  void hide() {}

 private:
  static int64_t mono_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
  }

  void shown_locked(const Shown& shown) {
    shown_.push_back(shown);
    if (shown_.size() > 64) shown_.pop_front();
    shown_changed_.notify_all();
  }

  void frame_presented() {
    CopyListener listener;
    uint64_t seqno = 0;
    {
      std::lock_guard<std::mutex> hold(lock_);
      if (!posted_.empty()) {
        seqno = posted_.front();
        posted_.pop_front();
        listener = copy_listener_;
      } else {
        ++frames_waiting_;
      }
    }
    if (listener) listener(seqno);

    const int64_t now = mono_ns();
    std::lock_guard<std::mutex> hold(lock_);
    uint64_t not_before_ns = 0;
    bool sure = false;
    const uint32_t swap = presents_.image(now, now, &not_before_ns, &sure);
    // The window system gives no on-glass timestamp here. Report the swap with zero times, as the
    // Android path does where the app supplies none, rather than inventing a presentation time.
    if (swap) shown_locked({swap, 0, 0});
  }

  void (*say_)(const char* fmt, ...);
  DisplayPace pace_;
  uint32_t width_ = 0, height_ = 0;
  std::atomic<bool> showing_{false};
  std::mutex cb_lock_;
  ShowingFn showing_cb_ = nullptr;
  void* showing_ctx_ = nullptr;
  std::atomic<int64_t> display_period_ns_{0};

  std::mutex lock_;
  std::condition_variable visible_changed_;
  std::condition_variable shown_changed_;
  CopyListener copy_listener_;
  std::deque<uint64_t> posted_;
  size_t frames_waiting_ = 0;
  SwapImages presents_;
  std::deque<Shown> shown_;
};
