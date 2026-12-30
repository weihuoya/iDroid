// SPDX-License-Identifier: GPL-3.0-or-later

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <string>

#include "../../gpu/host/linux_battery.hpp"

namespace {

void say(const char*, ...) {}

struct Scratch {
  char path[64] = "linuxbatterytest-XXXXXX";
  std::string root;
  std::string battery;
  std::string socket;
  bool ok = false;

  Scratch() {
    if (!mkdtemp(path)) return;
    root = path;
    battery = root + "/battery";
    socket = root + "/battery.sock";
    ok = mkdir(battery.c_str(), 0700) == 0;
  }

  ~Scratch() {
    for (const char* name : {"capacity", "status", "type"})
      unlink((battery + "/" + name).c_str());
    unlink(socket.c_str());
    rmdir(battery.c_str());
    rmdir(root.c_str());
  }
};

bool write_text(const std::string& path, const char* text) {
  int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  const size_t size = strlen(text);
  const bool ok = write(fd, text, size) == static_cast<ssize_t>(size);
  close(fd);
  return ok;
}

int listen_on(const std::string& path) {
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.size() >= sizeof addr.sun_path) {
    close(fd);
    return -1;
  }
  memcpy(addr.sun_path, path.c_str(), path.size() + 1);
  if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(fd, 4) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

int accept_with_timeout(int listener) {
  pollfd ready{listener, POLLIN, 0};
  int result;
  do {
    result = poll(&ready, 1, 5000);
  } while (result < 0 && errno == EINTR);
  return result > 0 ? accept(listener, nullptr, nullptr) : -1;
}

bool read_report(int fd, uint8_t out[40]) {
  size_t have = 0;
  while (have < 40) {
    pollfd ready{fd, POLLIN, 0};
    int result;
    do {
      result = poll(&ready, 1, 5000);
    } while (result < 0 && errno == EINTR);
    if (result <= 0) return false;
    ssize_t n = recv(fd, out + have, 40 - have, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    have += static_cast<size_t>(n);
  }
  return true;
}

bool valid_report(const uint8_t report[40]) {
  uint32_t magic;
  int32_t percent;
  memcpy(&magic, report, 4);
  memcpy(&percent, report + 4, 4);
  return magic == 0x54424449u && percent == 73;
}

}  // namespace

int main() {
  Scratch scratch;
  if (!scratch.ok ||
      !write_text(scratch.battery + "/capacity", "73\n") ||
      !write_text(scratch.battery + "/status", "Discharging\n") ||
      !write_text(scratch.battery + "/type", "Battery\n")) {
    perror("linuxbatterytest: fixture");
    return 1;
  }
  int listener = listen_on(scratch.socket);
  if (listener < 0) {
    perror("linuxbatterytest: listen");
    return 1;
  }

  auto* link = new LinuxBatteryLink(say, scratch.socket, scratch.battery);
  link->start();
  int first = accept_with_timeout(listener);
  uint8_t first_report[40];
  if (first < 0 || !read_report(first, first_report) || !valid_report(first_report)) {
    fprintf(stderr, "linuxbatterytest: no initial report\n");
    return 1;
  }
  close(first);

  int second = accept_with_timeout(listener);
  uint8_t second_report[40];
  if (second < 0 || !read_report(second, second_report) ||
      memcmp(first_report, second_report, sizeof first_report) != 0) {
    fprintf(stderr, "linuxbatterytest: no reconnect with an unchanged report\n");
    return 1;
  }
  close(second);
  close(listener);
  puts("linuxbatterytest: reconnect with unchanged report ok");
  return 0;
}
