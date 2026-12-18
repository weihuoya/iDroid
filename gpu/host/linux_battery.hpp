// SPDX-License-Identifier: GPL-3.0-or-later

// The Linux host's battery link (kernel/hostlink.h): the reading of the device's
// /sys/class/power_supply/battery as the Android app's BatteryLink sends Android's. The host
// connects to ikernel's battery socket as the client, sends one 40-byte 'IDBT' record when the
// reading changes and on every reconnect, and retries for as long as the process lives.
#pragma once
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <string>
#include <thread>
#include <utility>
#include <vector>

class LinuxBatteryLink {
 public:
  using Say = void (*)(const char* fmt, ...);

  LinuxBatteryLink(Say say, std::string socket_path,
                   std::string battery = "/sys/class/power_supply/battery")
      : say_(say), socket_path_(std::move(socket_path)), battery_(std::move(battery)) {}

  void start() { std::thread([this] { run(); }).detach(); }

 private:
  struct __attribute__((packed)) Record {
    uint32_t magic;
    int32_t percent, status, plugged, present, temperature, voltage, current, charge, cycles;
  };
  static_assert(sizeof(Record) == 40, "the battery link's record is 40 bytes");
  static constexpr uint32_t kMagic = 0x54424449;  // 'IDBT'

  static bool read_text(const std::string& path, std::string* out) {
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return false;
    char buf[128];
    if (!fgets(buf, sizeof buf, f)) {
      fclose(f);
      return false;
    }
    fclose(f);
    size_t n = strlen(buf);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' || buf[n - 1] == '\t'))
      buf[--n] = 0;
    *out = buf;
    return true;
  }

  static bool read_int(const std::string& path, int* out) {
    std::string text;
    if (!read_text(path, &text) || text.empty()) return false;
    char* end = nullptr;
    long value = strtol(text.c_str(), &end, 10);
    if (!end || *end) return false;
    *out = static_cast<int>(value);
    return true;
  }

  static int read_int_or(const std::string& path, int fallback) {
    int value;
    return read_int(path, &value) ? value : fallback;
  }

  static int clamp(int value, int low, int high) {
    return std::max(low, std::min(high, value));
  }

  static std::string lower(std::string text) {
    for (char& c : text)
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text;
  }

  int plugged_bits() const {
    size_t slash = battery_.find_last_of('/');
    const std::string base = slash == std::string::npos ? "/" : battery_.substr(0, slash);
    DIR* d = opendir(base.c_str());
    if (!d) return 0;
    int bits = 0;
    while (dirent* e = readdir(d)) {
      if (e->d_name[0] == '.') continue;
      const std::string dir = base + "/" + e->d_name;
      std::string kind;
      if (!read_text(dir + "/type", &kind)) continue;
      kind = lower(kind);
      if (kind == "battery") continue;
      int online = 0;
      if (!read_int(dir + "/online", &online) || online != 1) continue;
      if (kind == "usb") bits |= 2;
      else if (kind == "wireless") bits |= 4;
      else if (kind == "mains" || kind == "ac") bits |= 1;
    }
    closedir(d);
    return bits;
  }

  Record read_report() const {
    static constexpr int kCharging = 2, kDischarging = 3, kNotCharging = 4, kFull = 5;
    int percent = 0;
    if (!read_int(battery_ + "/capacity", &percent)) {
      int now = 0, full = 0;
      if (read_int(battery_ + "/charge_now", &now) && read_int(battery_ + "/charge_full", &full) &&
          full > 0)
        percent = static_cast<int>(static_cast<int64_t>(now) * 100 / full);
    }
    percent = clamp(percent, 0, 100);

    std::string status_name;
    read_text(battery_ + "/status", &status_name);
    status_name = lower(status_name);
    int status = 1;
    if (status_name == "charging") status = kCharging;
    else if (status_name == "discharging") status = kDischarging;
    else if (status_name == "not charging") status = kNotCharging;
    else if (status_name == "full") status = kFull;

    int plugged = plugged_bits();
    if (plugged == 0 && (status == kCharging || status == kFull)) plugged = 2;
    const int present = read_int_or(battery_ + "/present", 1) != 0 ? 1 : 0;
    const int temperature = clamp(read_int_or(battery_ + "/temp", 0), -2731, 2000);
    int microvolts = 0;
    read_int(battery_ + "/voltage_now", &microvolts);
    const int voltage = clamp(static_cast<int>((static_cast<int64_t>(microvolts) + 500) / 1000), 0, 100000);

    int microamps = 0;
    read_int(battery_ + "/current_now", &microamps);
    const int64_t magnitude = microamps < 0 ? -static_cast<int64_t>(microamps) : microamps;
    int current = static_cast<int>((magnitude + 500) / 1000);
    if (status != kCharging) current = -current;
    current = clamp(current, -100000, 100000);

    int charge = 0;
    if (!read_int(battery_ + "/charge_now", &charge) || charge <= 0)
      if (!read_int(battery_ + "/charge_counter", &charge) || charge <= 0) charge = 0;
    if (charge > 0) charge /= 1000;
    else charge = -1;

    int cycles = read_int_or(battery_ + "/cycle_count", -1);
    if (cycles < 0) cycles = -1;

    Record r{};
    r.magic = kMagic;
    r.percent = percent;
    r.status = status;
    r.plugged = plugged;
    r.present = present;
    r.temperature = temperature;
    r.voltage = voltage;
    r.current = current;
    r.charge = charge;
    r.cycles = cycles;
    return r;
  }

  int connect_unix() const {
    sockaddr_un addr{};
    if (socket_path_.empty() || socket_path_.size() >= sizeof addr.sun_path) return -1;
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, socket_path_.c_str(), socket_path_.size() + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
      close(fd);
      return -1;
    }
    return fd;
  }

  static bool send_all(int fd, const void* data, size_t size) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    while (size > 0) {
      ssize_t n = send(fd, p, size, MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      p += n;
      size -= static_cast<size_t>(n);
    }
    return true;
  }

  static bool wait_one_second(int fd) {
    pollfd ready{fd, POLLIN, 0};
    int result;
    do {
      result = poll(&ready, 1, 1000);
    } while (result < 0 && errno == EINTR);
    if (result < 0 || (ready.revents & (POLLHUP | POLLERR | POLLNVAL))) return false;
    if (result > 0 && (ready.revents & POLLIN)) {
      char byte;
      ssize_t n;
      do {
        n = recv(fd, &byte, 1, MSG_DONTWAIT);
      } while (n < 0 && errno == EINTR);
      if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) return false;
    }
    return true;
  }

  void run() {
    pthread_setname_np(pthread_self(), "battery-link");
    bool logged = false;
    while (true) {
      int fd = connect_unix();
      if (fd < 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        continue;
      }
      Record last{};
      bool have_last = false;
      while (true) {
        Record r = read_report();
        if (!have_last || memcmp(&r, &last, sizeof r) != 0) {
          if (!send_all(fd, &r, sizeof r)) break;
          last = r;
          have_last = true;
          if (!logged) {
            logged = true;
            say_("battery link: %d%%, status %d, plugged %d, %d mV, %d mA, %d mAh", r.percent,
                 r.status, r.plugged, r.voltage, r.current, r.charge);
          }
        }
        if (!wait_one_second(fd)) break;
      }
      close(fd);
    }
  }

  Say say_;
  std::string socket_path_;
  std::string battery_;
};
