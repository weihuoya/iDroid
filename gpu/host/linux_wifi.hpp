// SPDX-License-Identifier: GPL-3.0-or-later

// The Linux host's Wi-Fi link (kernel/wifi.h): the host's wlan interface as the Android
// app's WifiLink sends Android's. The host connects to ikernel's Wi-Fi socket as the
// client, sends the 88-byte 'IDWF' report when it changes and on every reconnect, answers
// 'IDWC' scan requests with 'IDWS' scan batches, and retries for as long as the process
// lives.
#pragma once
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

class LinuxWifiLink {
 public:
  using Say = void (*)(const char* fmt, ...);

  LinuxWifiLink(Say say, std::string socket_path, std::string device = "")
      : say_(say), socket_path_(std::move(socket_path)), device_(std::move(device)) {}

  void start() { std::thread([this] { run(); }).detach(); }

 private:
  static constexpr uint32_t kReportMagic = 0x46574449;   // 'IDWF'
  static constexpr uint32_t kScanMagic = 0x53574449;     // 'IDWS'
  static constexpr uint32_t kCommandMagic = 0x43574449;  // 'IDWC'
  static constexpr uint32_t kCommandScan = 1;
  static constexpr size_t kMaxScanResults = 64;
  static constexpr size_t kMaxScanIeBytes = 512;

  enum Security : uint8_t {
    kSecUnknown = 0,
    kSecOpen = 1,
    kSecWep = 2,
    kSecWpa2Psk = 3,
    kSecWpa3Sae = 4,
    kSecEap = 5,
  };

  struct Report {
    uint32_t powered;
    uint32_t associated;
    int32_t rssi;
    uint32_t frequency;
    uint32_t link_speed;
    uint32_t ipv4_addr;
    uint32_t ipv4_mask;
    uint32_t ipv4_gw;
    uint32_t ssid_len;
    uint8_t ssid[32];
    uint8_t bssid[6];
    uint8_t security;
    uint8_t reserved0;
    uint32_t reserved[2];
  };
  static_assert(sizeof(Report) == 84, "the Wi-Fi report is 84 bytes");

  struct ReportPacket {
    uint32_t magic;
    Report report;
  };
  static_assert(sizeof(ReportPacket) == 88, "the Wi-Fi report packet is 88 bytes");

  struct ScanEntry {
    int32_t rssi;
    uint32_t frequency;
    uint16_t capability;
    uint8_t security;
    uint8_t ssid_len;
    uint8_t ssid[32];
    uint8_t bssid[6];
    uint16_t ie_len;
    uint8_t ies[kMaxScanIeBytes];
  };
  static_assert(sizeof(ScanEntry) == 564, "a scan entry is 564 bytes");

  struct Command {
    uint32_t magic;
    uint32_t seq;
    uint32_t op;
    uint32_t arg;
  };
  static_assert(sizeof(Command) == 16, "a command is 16 bytes");

  struct LinkInfo {
    bool connected = false;
    bool has_rssi = false;
    uint8_t bssid[6] = {};
    std::string ssid;
    int32_t rssi = -55;
    uint32_t frequency = 5180;
    uint32_t speed = 866;
  };

  struct ApInfo {
    bool has_bssid = false;
    bool has_rssi = false;
    bool has_freq = false;
    bool privacy = false;
    bool wpa = false;
    bool sae = false;
    bool owe = false;
    bool eap = false;
    bool psk = false;
    int32_t rssi = 0;
    uint32_t frequency = 0;
    uint16_t capability = 0;
    uint8_t security = kSecUnknown;
    uint8_t bssid[6] = {};
    std::string ssid;
  };

  static int64_t monotonic_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
  }

  static std::string iw_path() {
    static const std::string path = access("/usr/sbin/iw", X_OK) == 0
                                        ? "/usr/sbin/iw"
                                        : access("/usr/bin/iw", X_OK) == 0 ? "/usr/bin/iw" : "iw";
    return path;
  }

  static std::string run_command(const std::string& cmd) {
    std::string out;
    FILE* f = popen(cmd.c_str(), "r");
    if (!f) return out;
    char buf[4096];
    while (size_t n = fread(buf, 1, sizeof buf, f)) {
      out.append(buf, n);
      if (out.size() > (1u << 20)) break;
    }
    pclose(f);
    return out;
  }

  static std::string trim(const std::string& text) {
    size_t first = 0;
    while (first < text.size() && std::isspace(static_cast<unsigned char>(text[first]))) first++;
    size_t last = text.size();
    while (last > first && std::isspace(static_cast<unsigned char>(text[last - 1]))) last--;
    return text.substr(first, last - first);
  }

  static std::string lower(std::string text) {
    for (char& c : text)
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text;
  }

  static bool valid_iface(const std::string& name) {
    if (name.empty() || name.size() >= IFNAMSIZ) return false;
    for (char c : name)
      if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.' || c == ':'))
        return false;
    return true;
  }

  static bool parse_mac(const std::string& text, uint8_t out[6]) {
    if (text.size() != 17) return false;
    for (size_t i = 0; i < 6; i++) {
      auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      const int hi = hex(text[i * 3]);
      const int lo = hex(text[i * 3 + 1]);
      if (hi < 0 || lo < 0) return false;
      if (i < 5 && text[i * 3 + 2] != ':') return false;
      out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
  }

  std::string find_interface() const {
    if (!device_.empty()) return valid_iface(device_) ? device_ : "";
    std::vector<std::string> names;
    if (DIR* d = opendir("/sys/class/net")) {
      while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "lo")) continue;
        const std::string name = e->d_name;
        const std::string base = "/sys/class/net/" + name;
        if (access((base + "/wireless").c_str(), F_OK) == 0 ||
            access((base + "/phy80211").c_str(), F_OK) == 0)
          names.push_back(name);
      }
      closedir(d);
    }
    std::sort(names.begin(), names.end());
    for (const std::string& name : names)
      if (name.rfind("wlan", 0) == 0) return name;
    return names.empty() ? "" : names.front();
  }

  static bool interface_up(const std::string& iface) {
    if (!valid_iface(iface)) return false;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    ifreq ifr{};
    memcpy(ifr.ifr_name, iface.c_str(), iface.size() + 1);
    const bool up = ioctl(fd, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP) != 0;
    close(fd);
    return up;
  }

  struct Ipv4 {
    uint32_t addr = 0;
    uint32_t mask = 0;
    uint32_t gw = 0;
  };

  static Ipv4 ipv4_of(const std::string& iface) {
    Ipv4 out;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
      for (ifaddrs* it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET || !it->ifa_name) continue;
        if (iface != it->ifa_name) continue;
        const auto* sin = reinterpret_cast<const sockaddr_in*>(it->ifa_addr);
        if (sin->sin_addr.s_addr == htonl(INADDR_LOOPBACK)) continue;
        out.addr = sin->sin_addr.s_addr;
        if (it->ifa_netmask)
          out.mask = reinterpret_cast<const sockaddr_in*>(it->ifa_netmask)->sin_addr.s_addr;
        break;
      }
      freeifaddrs(list);
    }
    FILE* f = fopen("/proc/net/route", "r");
    if (f) {
      char line[512];
      while (fgets(line, sizeof line, f)) {
        char name[64] = {};
        unsigned long dest = 0, gw = 0, flags = 0;
        if (sscanf(line, "%63s %lx %lx %lx", name, &dest, &gw, &flags) == 4 && iface == name &&
            dest == 0 && (flags & 0x1)) {
          out.gw = static_cast<uint32_t>(gw);
          break;
        }
      }
      fclose(f);
    }
    return out;
  }

  static LinkInfo read_link(const std::string& iface) {
    LinkInfo info;
    if (iface.empty()) return info;
    std::string out = run_command(iw_path() + " dev " + iface + " link 2>/dev/null");
    std::istringstream iss(out);
    std::string line;
    while (std::getline(iss, line)) {
      const std::string t = trim(line);
      if (t.rfind("Connected to ", 0) == 0) {
        info.connected = true;
        std::string mac = t.substr(13);
        const size_t end = mac.find_first_of(" (");
        if (end != std::string::npos) mac = mac.substr(0, end);
        parse_mac(mac, info.bssid);
      } else if (t.rfind("SSID: ", 0) == 0) {
        info.ssid = t.substr(6);
      } else if (t.rfind("freq:", 0) == 0) {
        const double mhz = strtod(t.c_str() + 5, nullptr);
        if (mhz >= 2400.0 && mhz <= 7200.0) info.frequency = static_cast<uint32_t>(mhz + 0.5);
      } else if (t.rfind("signal:", 0) == 0) {
        const long dbm = strtol(t.c_str() + 7, nullptr, 10);
        if (dbm < 0 && dbm > -120) {
          info.rssi = static_cast<int32_t>(dbm);
          info.has_rssi = true;
        }
      } else if (t.rfind("tx bitrate:", 0) == 0) {
        const double mbps = strtod(t.c_str() + 11, nullptr);
        if (mbps > 0.0 && mbps < 100000.0) info.speed = static_cast<uint32_t>(mbps + 0.5);
      }
    }
    return info;
  }

  static void finish_ap_security(ApInfo* ap) {
    if (ap->sae) ap->security = kSecWpa3Sae;
    else if (ap->owe) ap->security = kSecOpen;
    else if (ap->eap) ap->security = kSecEap;
    else if (ap->psk || ap->wpa) ap->security = kSecWpa2Psk;
    else if (ap->privacy) ap->security = kSecWep;
    else ap->security = kSecOpen;
  }

  static std::vector<ApInfo> parse_scan_output(const std::string& out) {
    std::vector<ApInfo> aps;
    std::istringstream iss(out);
    std::string line;
    ApInfo cur;
    bool in_bss = false;
    auto flush = [&]() {
      if (in_bss && cur.has_bssid && cur.has_freq && cur.has_rssi && !cur.ssid.empty() &&
          cur.ssid.size() <= 32 && cur.frequency >= 2400 && cur.frequency <= 7200) {
        finish_ap_security(&cur);
        aps.push_back(cur);
      }
      cur = ApInfo{};
      in_bss = false;
    };
    while (std::getline(iss, line)) {
      const std::string t = trim(line);
      if (t.rfind("BSS ", 0) == 0) {
        std::string mac = t.substr(4);
        const size_t end = mac.find_first_of(" (");
        if (end != std::string::npos) mac = mac.substr(0, end);
        uint8_t bssid[6];
        if (parse_mac(mac, bssid)) {
          flush();
          in_bss = true;
          memcpy(cur.bssid, bssid, 6);
          cur.has_bssid = true;
        }
        continue;
      }
      if (!in_bss) continue;
      if (t.rfind("freq:", 0) == 0) {
        const double mhz = strtod(t.c_str() + 5, nullptr);
        if (mhz >= 2400.0 && mhz <= 7200.0) {
          cur.frequency = static_cast<uint32_t>(mhz + 0.5);
          cur.has_freq = true;
        }
      } else if (t.rfind("signal:", 0) == 0) {
        const double dbm = strtod(t.c_str() + 7, nullptr);
        if (dbm < 0.0 && dbm > -120.0) {
          cur.rssi = static_cast<int32_t>(dbm + (dbm < 0.0 ? -0.5 : 0.5));
          cur.has_rssi = true;
        }
      } else if (t.rfind("capability:", 0) == 0) {
        const size_t p = t.find("(0x");
        if (p != std::string::npos) {
          const unsigned long v = strtoul(t.c_str() + p + 1, nullptr, 16);
          cur.capability = static_cast<uint16_t>(v);
          if (v & 0x0010) cur.privacy = true;
        }
        if (t.find("Privacy") != std::string::npos) cur.privacy = true;
      } else if (t.rfind("SSID:", 0) == 0) {
        if (t.size() > 5 && t[5] == ' ') cur.ssid = t.substr(6);
        else if (t.size() > 5) cur.ssid = t.substr(5);
      } else {
        const std::string low = lower(t);
        if (t.rfind("RSN:", 0) == 0 || t.rfind("WPA:", 0) == 0) cur.wpa = true;
        if (low.find("authentication suites") != std::string::npos ||
            low.find("akm") != std::string::npos) {
          if (low.find("sae") != std::string::npos) cur.sae = true;
          if (low.find("owe") != std::string::npos) cur.owe = true;
          if (low.find("802.1x") != std::string::npos || low.find("eap") != std::string::npos)
            cur.eap = true;
          if (low.find("psk") != std::string::npos) cur.psk = true;
        }
      }
    }
    flush();
    return aps;
  }

  static uint8_t security_of_bssid(const std::string& iface, const uint8_t bssid[6]) {
    const std::string out = run_command(iw_path() + " dev " + iface + " scan dump 2>/dev/null");
    const std::vector<ApInfo> aps = parse_scan_output(out);
    for (const ApInfo& ap : aps)
      if (memcmp(ap.bssid, bssid, 6) == 0) return ap.security;
    return kSecUnknown;
  }

  Report read_report(const std::string& iface, int64_t now) {
    Report r{};
    if (iface.empty() || !interface_up(iface)) return r;
    r.powered = 1;
    LinkInfo link = read_link(iface);
    if (!link.connected) return r;
    r.associated = 1;
    r.rssi = link.has_rssi ? link.rssi : -55;
    r.frequency = link.frequency;
    r.link_speed = link.speed;
    r.ssid_len = static_cast<uint32_t>(std::min<size_t>(link.ssid.size(), sizeof r.ssid));
    if (r.ssid_len) memcpy(r.ssid, link.ssid.data(), r.ssid_len);
    memcpy(r.bssid, link.bssid, 6);
    if (!security_valid_ || memcmp(link.bssid, security_bssid_, 6) != 0 ||
        now - security_ms_ >= 30000) {
      security_ = security_of_bssid(iface, link.bssid);
      memcpy(security_bssid_, link.bssid, 6);
      security_ms_ = now;
      security_valid_ = true;
    }
    r.security = security_;
    const Ipv4 ip = ipv4_of(iface);
    if (ip.addr) {
      r.ipv4_addr = ip.addr;
      r.ipv4_mask = ip.mask;
      r.ipv4_gw = ip.gw;
    }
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

  void trigger_scan(const std::string& iface) {
    if (iface.empty()) return;
    {
      std::lock_guard<std::mutex> hold(scan_mutex_);
      if (scan_running_) return;
      scan_running_ = true;
    }
    std::thread([this, iface] {
      pthread_setname_np(pthread_self(), "wifi-scan");
      run_command(iw_path() + " dev " + iface + " scan trigger 2>/dev/null");
      std::this_thread::sleep_for(std::chrono::milliseconds(700));
      const std::string out = run_command(iw_path() + " dev " + iface + " scan dump 2>/dev/null");
      auto aps = parse_scan_output(out);
      std::sort(aps.begin(), aps.end(), [](const ApInfo& a, const ApInfo& b) {
        return a.rssi > b.rssi;
      });
      const size_t count = std::min<size_t>(aps.size(), kMaxScanResults);
      std::vector<uint8_t> packet(12 + count * sizeof(ScanEntry), 0);
      uint32_t magic = kScanMagic;
      memcpy(packet.data(), &magic, 4);
      {
        std::lock_guard<std::mutex> hold(scan_mutex_);
        const uint32_t seq = ++scan_seq_;
        const uint32_t n = static_cast<uint32_t>(count);
        memcpy(packet.data() + 4, &seq, 4);
        memcpy(packet.data() + 8, &n, 4);
      }
      for (size_t i = 0; i < count; i++) {
        ScanEntry e{};
        e.rssi = aps[i].rssi;
        e.frequency = aps[i].frequency;
        e.capability = aps[i].capability;
        e.security = aps[i].security;
        e.ssid_len = static_cast<uint8_t>(aps[i].ssid.size());
        memcpy(e.ssid, aps[i].ssid.data(), e.ssid_len);
        memcpy(e.bssid, aps[i].bssid, 6);
        e.ie_len = 0;
        memcpy(packet.data() + 12 + i * sizeof(ScanEntry), &e, sizeof e);
      }
      std::lock_guard<std::mutex> hold(scan_mutex_);
      pending_scans_ = std::move(packet);
      scan_running_ = false;
    }).detach();
  }

  void run() {
    pthread_setname_np(pthread_self(), "wifi-link");
    bool logged = false;
    while (true) {
      int fd = connect_unix();
      if (fd < 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        continue;
      }
      std::vector<uint8_t> initial_scan;
      {
        std::lock_guard<std::mutex> hold(scan_mutex_);
        if (!pending_scans_.empty()) {
          initial_scan.swap(pending_scans_);
          last_scans_ = initial_scan;
        } else {
          initial_scan = last_scans_;
        }
      }
      bool sent_initial_scan = initial_scan.empty();
      uint8_t cmd_buf[sizeof(Command)] = {};
      size_t cmd_have = 0;
      ReportPacket last{};
      bool have_last = false;
      int64_t next_report = monotonic_ms();
      while (true) {
        const int64_t now = monotonic_ms();
        if (now >= next_report) {
          const std::string iface = find_interface();
          ReportPacket packet{};
          packet.magic = kReportMagic;
          packet.report = read_report(iface, now);
          if (!have_last || memcmp(&packet, &last, sizeof packet) != 0) {
            if (!send_all(fd, &packet, sizeof packet)) break;
            last = packet;
            have_last = true;
            if (!logged) {
              logged = true;
              say_("wifi link: %s, %s, rssi %d dBm, %u MHz, %u Mbps, sec %u, IPv4 %s",
                   packet.report.powered ? "on" : "off",
                   packet.report.associated ? "associated" : "idle", packet.report.rssi,
                   packet.report.frequency, packet.report.link_speed,
                   static_cast<unsigned>(packet.report.security),
                   packet.report.ipv4_addr ? "present" : "absent");
            }
          }
          next_report = now + 1000;
        }
        std::vector<uint8_t> scan_packet;
        {
          std::lock_guard<std::mutex> hold(scan_mutex_);
          if (!pending_scans_.empty()) {
            scan_packet.swap(pending_scans_);
            last_scans_ = scan_packet;
          }
        }
        if (!scan_packet.empty() && !send_all(fd, scan_packet.data(), scan_packet.size())) break;
        if (!sent_initial_scan) {
          if (!send_all(fd, initial_scan.data(), initial_scan.size())) break;
          sent_initial_scan = true;
        }
        const int timeout =
            static_cast<int>(std::max<int64_t>(1, std::min<int64_t>(200, next_report - monotonic_ms())));
        pollfd poll_fd{fd, POLLIN, 0};
        const int ready = poll(&poll_fd, 1, timeout);
        if (ready < 0) {
          if (errno == EINTR) continue;
          break;
        }
        if (ready == 0) continue;
        if (!(poll_fd.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) continue;
        bool closed = false;
        while (true) {
          ssize_t n = recv(fd, cmd_buf + cmd_have, sizeof(cmd_buf) - cmd_have, MSG_DONTWAIT);
          if (n == 0) {
            closed = true;
            break;
          }
          if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            closed = true;
            break;
          }
          cmd_have += static_cast<size_t>(n);
          while (cmd_have >= sizeof(Command)) {
            Command cmd{};
            memcpy(&cmd, cmd_buf, sizeof cmd);
            const size_t left = cmd_have - sizeof cmd;
            if (left) memmove(cmd_buf, cmd_buf + sizeof cmd, left);
            cmd_have = left;
            if (cmd.magic == kCommandMagic && cmd.op == kCommandScan)
              trigger_scan(find_interface());
          }
        }
        if (closed || (poll_fd.revents & (POLLHUP | POLLERR | POLLNVAL))) break;
      }
      close(fd);
    }
  }

  Say say_;
  std::string socket_path_;
  std::string device_;
  bool security_valid_ = false;
  uint8_t security_bssid_[6] = {};
  uint8_t security_ = kSecUnknown;
  int64_t security_ms_ = 0;
  std::mutex scan_mutex_;
  bool scan_running_ = false;
  uint32_t scan_seq_ = 0;
  std::vector<uint8_t> pending_scans_;
  std::vector<uint8_t> last_scans_;
};
