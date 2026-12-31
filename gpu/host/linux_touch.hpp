// SPDX-License-Identifier: GPL-3.0-or-later

// The Linux host's touchscreen link (kernel/hostlink.h): the Goodix touchscreen's evdev
// multi-touch protocol B events, grabbed and mapped through the output rotation like sway's
// touch input and through the display's rotation, sent as 20-byte 'IDTC' records with 'IDTM'
// timestamps over the panel link's TCP port. The same connection carries the display's
// orientation ('IDSN' sensor 5), following the display rotation as Android's MotionSensors
// does, so iOS lays its UI out for the rotated screen.
#pragma once
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <string>
#include <thread>
#include <utility>
#include <vector>

class LinuxTouchLink {
 public:
  using Say = void (*)(const char* fmt, ...);

  LinuxTouchLink(Say say, int panel_port, std::string device, int transform, int rotation,
                 std::string control_path = "", int panel_width = 0, int panel_height = 0,
                 int screen_width = 0, int screen_height = 0, int sensor_orientation = 0)
      : say_(say),
        port_(panel_port),
        device_(std::move(device)),
        transform_(((transform % 360) + 360) % 360),
        rotation_(((rotation % 360) + 360) % 360),
        control_path_(std::move(control_path)),
        panel_width_(panel_width),
        panel_height_(panel_height),
        screen_width_(screen_width),
        screen_height_(screen_height) {
    orientation_ = sensor_orientation >= 1 && sensor_orientation <= 6
                       ? static_cast<uint32_t>(sensor_orientation)
                       : orientation_for_rotation(rotation_);
  }

  void start() { std::thread([this] { run(); }).detach(); }

 private:
  static constexpr uint32_t kTouchMagic = 0x43544449;  // 'IDTC'
  static constexpr uint32_t kTimeMagic = 0x4D544449;   // 'IDTM'
  static constexpr uint32_t kNoPicturesMagic = 0x504E4449;  // 'IDNP'
  static constexpr uint32_t kFrameMagic = 0x42464449;  // 'IDFB'
  static constexpr uint32_t kCursorImageMagic = 0x42434449;  // 'IDCB'
  static constexpr uint32_t kSensorRateMagic = 0x52534449;  // 'IDSR'
  static constexpr uint32_t kSensorMagic = 0x4E534449;  // 'IDSN'
  static constexpr uint32_t kOrientationSensor = 5;
  // Re-sent every 2 s while iOS boots, until SpringBoard listens: the first orientation can
  // be missed.
  static constexpr int kOrientationResyncMs = 2000;
  static constexpr int kOrientationResyncCount = 30;

  struct __attribute__((packed)) TouchRecord {
    uint32_t magic;
    uint32_t finger;
    uint32_t phase;
    float x;
    float y;
  };
  struct __attribute__((packed)) TimeRecord {
    uint32_t magic;
    uint64_t nanos;
    uint64_t zero;
  };
  struct __attribute__((packed)) NoPicturesRecord {
    uint32_t magic;
    uint32_t no_pictures;
    uint32_t zero0;
    uint32_t zero1;
    uint32_t zero2;
  };
  struct __attribute__((packed)) SensorRecord {
    uint32_t magic;
    uint32_t sensor;
    float x;
    float y;
    float z;
  };
  static_assert(sizeof(TouchRecord) == 20, "touch record is 20 bytes");
  static_assert(sizeof(TimeRecord) == 20, "time record is 20 bytes");
  static_assert(sizeof(NoPicturesRecord) == 20, "no-pictures record is 20 bytes");
  static_assert(sizeof(SensorRecord) == 20, "sensor record is 20 bytes");

  // The orientation Android's MotionSensors sends for a display quarter-turn: 1 portrait,
  // 2 portrait upside down, 3 landscape with the top to the left (90 deg CCW), 4 to the right.
  static uint32_t orientation_for_rotation(int rotation) {
    switch (rotation) {
      case 90: return 3;
      case 180: return 2;
      case 270: return 4;
      default: return 1;
    }
  }

  struct Slot {
    bool active = false;
    int32_t id = -1;
    int32_t x = 0;
    int32_t y = 0;
  };
  struct Sent {
    bool active = false;
    int32_t id = -1;
    float x = 0.0f;
    float y = 0.0f;
  };

  static std::string find_touchscreen() {
    std::vector<std::string> events;
    if (DIR* d = opendir("/sys/class/input")) {
      while (dirent* e = readdir(d))
        if (!strncmp(e->d_name, "event", 5)) events.emplace_back(e->d_name);
      closedir(d);
    }
    std::sort(events.begin(), events.end());
    std::string fallback;
    for (const std::string& name : events) {
      FILE* f = fopen(("/sys/class/input/" + name + "/device/name").c_str(), "r");
      if (!f) continue;
      char buf[128] = {};
      if (!fgets(buf, sizeof buf, f)) buf[0] = 0;
      fclose(f);
      std::string label(buf);
      for (char& c : label)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
      if (label.find("goodix") != std::string::npos && label.find("touch") != std::string::npos)
        return "/dev/input/" + name;
      if (fallback.empty() && label.find("touchscreen") != std::string::npos)
        fallback = "/dev/input/" + name;
    }
    return fallback;
  }

  static bool abs_range(int fd, int code, int32_t* minimum, int32_t* maximum) {
    input_absinfo info{};
    if (ioctl(fd, EVIOCGABS(code), &info) != 0) return false;
    *minimum = info.minimum;
    *maximum = info.maximum;
    return true;
  }

  static int64_t monotonic_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
  }

  static uint64_t monotonic_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
  }

  static float normalize(int32_t value, int32_t minimum, int32_t maximum) {
    if (maximum <= minimum) return 0.0f;
    float u = static_cast<float>(value - minimum) / static_cast<float>(maximum - minimum);
    return u < 0.0f ? 0.0f : u > 1.0f ? 1.0f : u;
  }

  void map(int32_t x, int32_t y, float* u, float* v) const {
    float raw_u = normalize(x, x_min_, x_max_);
    float raw_v = normalize(y, y_min_, y_max_);
    float screen_u, screen_v;
    if (transform_ == 90) {
      screen_u = 1.0f - raw_v;
      screen_v = raw_u;
    } else if (transform_ == 180) {
      screen_u = 1.0f - raw_u;
      screen_v = 1.0f - raw_v;
    } else if (transform_ == 270) {
      screen_u = raw_v;
      screen_v = 1.0f - raw_u;
    } else {
      screen_u = raw_u;
      screen_v = raw_v;
    }
    float panel_u, panel_v;
    if (rotation_ == 90) {
      panel_u = 1.0f - screen_v;
      panel_v = screen_u;
    } else if (rotation_ == 180) {
      panel_u = 1.0f - screen_u;
      panel_v = 1.0f - screen_v;
    } else if (rotation_ == 270) {
      panel_u = screen_v;
      panel_v = 1.0f - screen_u;
    } else {
      panel_u = screen_u;
      panel_v = screen_v;
    }
    if (rotation_ == 0 && screen_width_ > 0 && screen_height_ > 0 && panel_width_ > 0 &&
        panel_height_ > 0) {
      // The sink fits the guest frame inside the output, centred: map the screen's point
      // through that rectangle.
      const double sw = screen_width_, sh = screen_height_;
      const double pw = panel_width_, ph = panel_height_;
      const double scale = std::min(sw / pw, sh / ph);
      const double cw = pw * scale, ch = ph * scale;
      const double ox = (sw - cw) / 2, oy = (sh - ch) / 2;
      const double px = screen_u * sw, py = screen_v * sh;
      panel_u = static_cast<float>((px - ox) / cw);
      panel_v = static_cast<float>((py - oy) / ch);
    }
    *u = panel_u < 0.0f ? 0.0f : panel_u > 1.0f ? 1.0f : panel_u;
    *v = panel_v < 0.0f ? 0.0f : panel_v > 1.0f ? 1.0f : panel_v;
  }

  bool send_orientation(int fd, bool seed) {
    if (!seed) {
      TimeRecord time = {kTimeMagic, monotonic_ns(), 0};
      if (!send_all(fd, &time, sizeof time)) return false;
    }
    SensorRecord record = {kSensorMagic,
                           kOrientationSensor,
                           static_cast<float>(orientation_),
                           0.0f,
                           seed ? 1.0f : 0.0f};
    if (!send_all(fd, &record, sizeof record)) return false;
    if (!seed && !orientation_logged_) {
      orientation_logged_ = true;
      say_("touch link: orientation %u", orientation_);
    }
    return true;
  }

  static bool send_all(int fd, const void* data, size_t size) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    while (size > 0) {
      ssize_t n = send(fd, p, size, MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        pollfd ready{fd, POLLOUT, 0};
        if (poll(&ready, 1, 20) <= 0) return false;
        continue;
      }
      if (n <= 0) return false;
      p += n;
      size -= static_cast<size_t>(n);
    }
    return true;
  }

  int connect_link() {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port_));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
      close(fd);
      return -1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    NoPicturesRecord record = {kNoPicturesMagic, 1, 0, 0, 0};
    if (!send_all(fd, &record, sizeof record) || !send_orientation(fd, true)) {
      close(fd);
      return -1;
    }
    return fd;
  }

  // Reads the panel link's messages: the GPU's host shows the pictures, this client sends
  // touches, and the sensor rates iOS asks for tell it when to report the orientation.
  bool drain(int fd, std::vector<uint8_t>* rx, uint64_t* skip) {
    uint8_t tmp[65536];
    while (true) {
      ssize_t n = recv(fd, tmp, sizeof tmp, MSG_DONTWAIT);
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
      if (n <= 0) return false;
      size_t off = 0;
      if (*skip > 0) {
        size_t take = static_cast<size_t>(std::min<uint64_t>(*skip, static_cast<uint64_t>(n)));
        *skip -= take;
        off = take;
      }
      if (off < static_cast<size_t>(n))
        rx->insert(rx->end(), tmp + off, tmp + n);
      while (rx->size() >= 16) {
        uint32_t header[4];
        memcpy(header, rx->data(), 16);
        rx->erase(rx->begin(), rx->begin() + 16);
        if (header[0] == kFrameMagic || header[0] == kCursorImageMagic) {
          const uint64_t bytes = static_cast<uint64_t>(header[1]) * header[2] * 4;
          *skip += bytes;
          const size_t take = static_cast<size_t>(std::min<uint64_t>(*skip, rx->size()));
          rx->erase(rx->begin(), rx->begin() + take);
          *skip -= take;
        } else if (header[0] == kSensorRateMagic && header[1] == kOrientationSensor) {
          const bool changed = orientation_rate_us_ != header[2];
          const bool enabled = orientation_rate_us_ == 0 && header[2] != 0;
          orientation_rate_us_ = header[2];
          if (changed && orientation_rate_us_ != 0) {
            if (enabled) {
              orientation_resync_ = 0;
              next_orientation_resync_ms_ = monotonic_ms() + kOrientationResyncMs;
            }
            if (!send_orientation(fd, false)) return false;
          }
        }
      }
    }
    return true;
  }

  bool emit(int fd, const std::array<Slot, 5>& slots, std::array<Sent, 5>* sent) {
    std::vector<TouchRecord> packets;
    bool new_down = false;
    for (int i = 0; i < 5; i++) {
      const Slot& slot = slots[i];
      Sent& old = (*sent)[i];
      if (old.active && (!slot.active || old.id != slot.id)) {
        packets.push_back({kTouchMagic, static_cast<uint32_t>(i), 2, old.x, old.y});
        if (!logged_up_) {
          logged_up_ = true;
          say_("touch link: up slot %d at %.3f, %.3f", i, old.x, old.y);
        }
        old.active = false;
      }
      if (slot.active) {
        float x, y;
        map(slot.x, slot.y, &x, &y);
        if (!old.active) {
          new_down = true;
          packets.push_back({kTouchMagic, static_cast<uint32_t>(i), 0, x, y});
          if (!logged_down_) {
            logged_down_ = true;
            say_("touch link: down slot %d at %.3f, %.3f", i, x, y);
          }
          old = {true, slot.id, x, y};
        } else if (x != old.x || y != old.y) {
          packets.push_back({kTouchMagic, static_cast<uint32_t>(i), 1, x, y});
          old.x = x;
          old.y = y;
        }
      }
    }
    if (new_down && first_touch_) {
      first_touch_ = false;
      if (orientation_rate_us_ != 0 && !send_orientation(fd, false)) return false;
    }
    if (packets.empty()) return true;
    TimeRecord time = {kTimeMagic, monotonic_ns(), 0};
    if (!send_all(fd, &time, sizeof time)) return false;
    for (const TouchRecord& packet : packets)
      if (!send_all(fd, &packet, sizeof packet)) return false;
    return true;
  }

  // The control file holds "1" while the iDroid window has focus (grab the touchscreen for
  // iOS) and anything else while another window has focus (release it so sway/rockdash get
  // touches). An empty control path keeps the original always-grab behavior.
  bool control_wants_grab() const {
    if (control_path_.empty()) return true;
    int ctl = open(control_path_.c_str(), O_RDONLY | O_CLOEXEC);
    if (ctl < 0) return false;
    char c = 0;
    ssize_t n = read(ctl, &c, 1);
    close(ctl);
    return n == 1 && (c == '1' || c == 'g' || c == 'G');
  }

  void update_grab(int fd, bool want, int* link, int64_t* next_connect,
                   std::array<Slot, 5>* slots, std::array<Sent, 5>* sent,
                   std::vector<uint8_t>* input_rx) {
    if (want == grabbed_) return;
    const int64_t now = monotonic_ms();
    if (now - last_grab_attempt_ms_ < 500) return;
    last_grab_attempt_ms_ = now;
    if (!want) {
      if (*link >= 0) {
        for (Slot& slot : *slots) slot.active = false;
        if (!emit(*link, *slots, sent)) {
          close(*link);
          *link = -1;
          *next_connect = now + 200;
        }
        sent->fill(Sent{});
      }
      if (ioctl(fd, EVIOCGRAB, 0) != 0) {
        say_("touch link: cannot release %s: %s", device_.c_str(), strerror(errno));
        return;
      }
      grabbed_ = false;
      input_rx->clear();
      say_("touch link: released %s", device_.c_str());
    } else {
      if (ioctl(fd, EVIOCGRAB, 1) != 0) {
        say_("touch link: cannot grab %s: %s", device_.c_str(), strerror(errno));
        return;
      }
      grabbed_ = true;
      for (Slot& slot : *slots) slot.active = false;
      sent->fill(Sent{});
      input_rx->clear();
      say_("touch link: grabbed %s", device_.c_str());
    }
  }

  void run() {
    pthread_setname_np(pthread_self(), "touch-link");
    std::string device = device_.empty() ? find_touchscreen() : device_;
    if (device.empty()) {
      say_("touch link: no touchscreen found");
      return;
    }
    device_ = device;
    int fd = open(device.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
      say_("touch link: cannot open %s: %s", device.c_str(), strerror(errno));
      return;
    }
    const bool controlled = !control_path_.empty();
    if (!controlled || control_wants_grab()) {
      if (ioctl(fd, EVIOCGRAB, 1) != 0) {
        say_("touch link: cannot grab %s: %s", device.c_str(), strerror(errno));
        close(fd);
        return;
      }
      grabbed_ = true;
    }
    if (!abs_range(fd, ABS_MT_POSITION_X, &x_min_, &x_max_) ||
        !abs_range(fd, ABS_MT_POSITION_Y, &y_min_, &y_max_)) {
      say_("touch link: %s has no multitouch positions", device.c_str());
      close(fd);
      return;
    }
    say_("touch link: %s on 127.0.0.1:%d, transform %d, rotation %d%s%s", device.c_str(), port_,
         transform_, rotation_, controlled ? ", control " : "", controlled ? control_path_.c_str() : "");

    std::array<Slot, 5> slots{};
    std::array<Sent, 5> sent{};
    for (Slot& slot : slots) {
      slot.x = (x_min_ + x_max_) / 2;
      slot.y = (y_min_ + y_max_) / 2;
    }
    int current_slot = 0;
    int link = -1;
    int64_t next_connect = monotonic_ms();
    std::vector<uint8_t> rx;
    uint64_t skip = 0;
    std::vector<uint8_t> input_rx;

    while (true) {
      const int64_t now = monotonic_ms();
      if (controlled && control_wants_grab() != grabbed_) {
        update_grab(fd, !grabbed_, &link, &next_connect, &slots, &sent, &input_rx);
      }
      if (link < 0 && now >= next_connect) {
        link = connect_link();
        if (link < 0) next_connect = now + 200;
        else {
          sent.fill(Sent{});
          rx.clear();
          skip = 0;
          orientation_rate_us_ = 0;
          orientation_resync_ = 0;
          next_orientation_resync_ms_ = 0;
          first_touch_ = true;
        }
      }
      pollfd fds[2];
      int count = 0;
      fds[count++] = {fd, POLLIN, 0};
      int link_at = -1;
      if (link >= 0) {
        link_at = count;
        fds[count++] = {link, POLLIN, 0};
      }
      int ready = poll(fds, count, controlled ? 100 : (link < 0 ? 50 : 200));
      if (ready < 0 && errno != EINTR) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        continue;
      }
      if (link >= 0 && link_at >= 0 &&
          (fds[link_at].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
        if (!drain(link, &rx, &skip)) {
          close(link);
          link = -1;
          sent.fill(Sent{});
          next_connect = now + 200;
        }
      }
      if (link >= 0 && next_orientation_resync_ms_ > 0 && monotonic_ms() >= next_orientation_resync_ms_) {
        bool ok = true;
        if (orientation_rate_us_ != 0) ok = send_orientation(link, false);
        if (!ok) {
          close(link);
          link = -1;
          sent.fill(Sent{});
          next_connect = monotonic_ms() + 200;
        } else {
          orientation_resync_++;
          next_orientation_resync_ms_ =
              orientation_resync_ < kOrientationResyncCount ? monotonic_ms() + kOrientationResyncMs : 0;
        }
      }
      if (!(fds[0].revents & POLLIN)) continue;
      uint8_t buffer[4096];
      while (true) {
        ssize_t n = read(fd, buffer, sizeof buffer);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        input_rx.insert(input_rx.end(), buffer, buffer + n);
        if (n < static_cast<ssize_t>(sizeof buffer)) break;
      }
      if (!grabbed_) {
        input_rx.clear();
        continue;
      }
      size_t offset = 0;
      while (input_rx.size() - offset >= sizeof(input_event)) {
        input_event event{};
        memcpy(&event, input_rx.data() + offset, sizeof event);
        offset += sizeof event;
        if (event.type == EV_ABS) {
          if (event.code == ABS_MT_SLOT) {
            if (event.value >= 0 && event.value < 5) current_slot = event.value;
          } else if (event.code == ABS_MT_TRACKING_ID) {
            if (event.value < 0) {
              slots[current_slot].active = false;
            } else {
              slots[current_slot].active = true;
              slots[current_slot].id = event.value;
            }
          } else if (event.code == ABS_MT_POSITION_X) {
            slots[current_slot].x = event.value;
          } else if (event.code == ABS_MT_POSITION_Y) {
            slots[current_slot].y = event.value;
          }
        } else if (event.type == EV_SYN && event.code == SYN_DROPPED) {
          for (Slot& slot : slots) slot.active = false;
        } else if (event.type == EV_SYN && event.code == SYN_REPORT) {
          if (link >= 0 && !emit(link, slots, &sent)) {
            close(link);
            link = -1;
            sent.fill(Sent{});
            next_connect = now + 200;
          }
        }
      }
      if (offset > 0) input_rx.erase(input_rx.begin(), input_rx.begin() + offset);
    }
  }

  Say say_;
  int port_;
  std::string device_;
  int transform_;
  int rotation_;
  std::string control_path_;
  bool grabbed_ = false;
  int64_t last_grab_attempt_ms_ = 0;
  uint32_t orientation_ = 1;
  uint32_t orientation_rate_us_ = 0;
  int orientation_resync_ = 0;
  int64_t next_orientation_resync_ms_ = 0;
  bool first_touch_ = true;
  bool orientation_logged_ = false;
  int32_t x_min_ = 0, x_max_ = 1, y_min_ = 0, y_max_ = 1;
  int panel_width_ = 0, panel_height_ = 0, screen_width_ = 0, screen_height_ = 0;
  bool logged_down_ = false;
  bool logged_up_ = false;
};
