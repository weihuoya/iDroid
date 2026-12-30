// SPDX-License-Identifier: GPL-3.0-or-later

// Linux PipeWire playback and microphone links. PipeWire's real-time callbacks only move PCM
// through bounded queues; socket and FIFO I/O stays on other threads.
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <pipewire/pipewire.h>
#include <poll.h>
#include <pthread.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

class PcmRing {
 public:
  void reset(size_t frame_bytes, size_t capacity_bytes) {
    frame_ = std::max<size_t>(frame_bytes, 1);
    capacity_ = std::max(frame_, capacity_bytes - capacity_bytes % frame_);
    data_.assign(capacity_, 0);
    read_ = write_ = size_ = 0;
  }

  size_t available() const { return size_; }

  void clear() { read_ = write_ = size_ = 0; }

  void push(const void* bytes, size_t size) {
    if (!size || !capacity_) return;
    const uint8_t* src = static_cast<const uint8_t*>(bytes);
    if (size >= capacity_) {
      src += size - capacity_;
      size = capacity_;
      clear();
    }
    const size_t excess = size_ + size > capacity_ ? size_ + size - capacity_ : 0;
    drop(excess);
    const size_t first = std::min(size, capacity_ - write_);
    memcpy(data_.data() + write_, src, first);
    memcpy(data_.data(), src + first, size - first);
    write_ = (write_ + size) % capacity_;
    size_ += size;
  }

  size_t pop(void* bytes, size_t size) {
    size = size - size % frame_;
    const size_t taken = std::min(size, size_);
    uint8_t* dst = static_cast<uint8_t*>(bytes);
    const size_t first = std::min(taken, capacity_ - read_);
    memcpy(dst, data_.data() + read_, first);
    memcpy(dst + first, data_.data(), taken - first);
    read_ = (read_ + taken) % capacity_;
    size_ -= taken;
    if (size > taken) memset(dst + taken, 0, size - taken);
    return taken;
  }

 private:
  void drop(size_t size) {
    size = std::min(size + (frame_ - size % frame_) % frame_, size_);
    read_ = (read_ + size) % capacity_;
    size_ -= size;
  }

  size_t frame_ = 0, capacity_ = 0, read_ = 0, write_ = 0, size_ = 0;
  std::vector<uint8_t> data_;
};

inline int16_t pcm16_clamp(int value) {
  return static_cast<int16_t>(std::max(-32768, std::min(32767, value)));
}

inline void pcm16_apply_gain(void* bytes, size_t size, float gain) {
  int16_t* samples = static_cast<int16_t*>(bytes);
  for (size_t i = 0; i < size / 2; ++i)
    samples[i] = pcm16_clamp(static_cast<int>(samples[i] * gain));
}

inline void pcm16_mono_to_stereo(const int16_t* mono, size_t frames, int fade, int16_t* stereo) {
  for (size_t i = 0; i < frames; ++i) {
    int sample = mono[i] / 8;
    if (fade + static_cast<int>(i) < 48) sample = sample * (fade + static_cast<int>(i)) / 48;
    stereo[i * 2] = stereo[i * 2 + 1] = pcm16_clamp(sample);
  }
}

inline int16_t pcm32f_to_s16_sample(float sample) {
  if (sample != sample) return 0;
  if (sample > 1.0f) sample = 1.0f;
  if (sample < -1.0f) sample = -1.0f;
  return pcm16_clamp(static_cast<int>(sample < 0 ? sample * 32768.0f : sample * 32767.0f));
}

// The guest's speaker link is 16-bit signed PCM on older drivers and 32-bit IEEE float on iOS.
// Convert wire frames to S16 for PipeWire, keeping a partial frame across socket reads.
class PcmWireConverter {
 public:
  explicit PcmWireConverter(uint32_t bits)
      : bits_(bits == 32 ? 32 : 16), frame_bytes_(bits_ == 32 ? 8 : 4) {}

  uint32_t bits() const { return bits_; }

  size_t convert(const uint8_t* in, size_t n, uint8_t* out, size_t out_capacity) {
    size_t produced = 0;
    for (size_t i = 0; i < n; ++i) {
      if (produced + 4 > out_capacity) return produced;
      partial_[have_++] = in[i];
      if (have_ < frame_bytes_) continue;
      have_ = 0;
      if (bits_ == 16) {
        memcpy(out + produced, partial_, 4);
      } else {
        float left = 0, right = 0;
        memcpy(&left, partial_, sizeof left);
        memcpy(&right, partial_ + 4, sizeof right);
        const int16_t l = pcm32f_to_s16_sample(left);
        const int16_t r = pcm32f_to_s16_sample(right);
        memcpy(out + produced, &l, sizeof l);
        memcpy(out + produced + 2, &r, sizeof r);
      }
      produced += 4;
    }
    return produced;
  }

 private:
  uint32_t bits_, frame_bytes_;
  uint8_t partial_[8] = {};
  size_t have_ = 0;
};

class PipeWireEndpoint {
 public:
  using Say = void (*)(const char* fmt, ...);

  ~PipeWireEndpoint() { stop(); }

  bool start(Say say, bool capture, const char* name, pw_stream_events* events, void* event_data) {
    say_ = say;
    loop_ = pw_thread_loop_new(name, nullptr);
    if (!loop_) return false;
    context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
    if (!context_) return false;
    core_ = pw_context_connect(context_, nullptr, 0);
    if (!core_) {
      say_("pipewire: cannot connect to the default server");
      return false;
    }
    pw_properties* props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, capture ? "Capture" : "Playback",
        PW_KEY_MEDIA_ROLE, capture ? "Communication" : "Game",
        PW_KEY_APP_NAME, "iDroid",
        PW_KEY_NODE_LATENCY, "480/48000",
        nullptr);
    stream_ = pw_stream_new(core_, name, props);
    if (!stream_) return false;
    pw_stream_add_listener(stream_, &listener_, events, event_data);
    uint8_t buffer[1024];
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
    uint32_t position[2] = {capture ? SPA_AUDIO_CHANNEL_MONO : SPA_AUDIO_CHANNEL_FL,
                            SPA_AUDIO_CHANNEL_FR};
    const spa_pod* param = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &builder, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_audio),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_AUDIO_format, SPA_POD_Id(SPA_AUDIO_FORMAT_S16_LE),
        SPA_FORMAT_AUDIO_rate, SPA_POD_Int(48000),
        SPA_FORMAT_AUDIO_channels, SPA_POD_Int(capture ? 1 : 2),
        SPA_FORMAT_AUDIO_position, SPA_POD_Array(sizeof(uint32_t), SPA_TYPE_Id,
                                                 capture ? 1 : 2, position)));
    const spa_pod* params[] = {param};
    const auto flags = static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS);
    const int error = pw_stream_connect(stream_, capture ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT,
                                        PW_ID_ANY, flags, params, 1);
    if (error != 0 || pw_thread_loop_start(loop_) != 0) return false;
    running_ = true;
    if (!set_active(false)) return false;
    say_("pipewire: %s ready", capture ? "capture" : "playback");
    return true;
  }

  bool set_active(bool active) {
    if (!loop_ || !stream_) return false;
    pw_thread_loop_lock(loop_);
    const int error = pw_stream_set_active(stream_, active);
    pw_thread_loop_unlock(loop_);
    return error == 0;
  }

  pw_stream* stream() const { return stream_; }

  void stop() {
    if (running_ && stream_) set_active(false);
    if (running_) pw_thread_loop_stop(loop_);
    if (stream_) pw_stream_destroy(stream_);
    if (core_) pw_core_disconnect(core_);
    if (context_) pw_context_destroy(context_);
    if (loop_) pw_thread_loop_destroy(loop_);
    stream_ = nullptr;
    core_ = nullptr;
    context_ = nullptr;
    loop_ = nullptr;
    running_ = false;
  }

 private:
  Say say_ = nullptr;
  pw_thread_loop* loop_ = nullptr;
  pw_context* context_ = nullptr;
  pw_core* core_ = nullptr;
  pw_stream* stream_ = nullptr;
  spa_hook listener_{};
  bool running_ = false;
};

inline int audio_connect_unix(const std::string& path) {
  sockaddr_un addr{};
  if (path.empty() || path.size() >= sizeof addr.sun_path) return -1;
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, path.c_str(), path.size() + 1);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

inline bool audio_read_exact(int fd, void* bytes, size_t size) {
  uint8_t* out = static_cast<uint8_t*>(bytes);
  while (size) {
    ssize_t n = recv(fd, out, size, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    out += n;
    size -= static_cast<size_t>(n);
  }
  return true;
}

inline int64_t audio_monotonic_ms() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

class LinuxPipeWireAudio {
 public:
  using Say = void (*)(const char* fmt, ...);

  LinuxPipeWireAudio(Say say, std::string socket_path, std::string volume_socket = "")
      : say_(say), socket_path_(std::move(socket_path)), volume_socket_(std::move(volume_socket)) {}

  void start() {
    if (!volume_socket_.empty()) std::thread([this] { volume_run(); }).detach();
    std::thread([this] { run(); }).detach();
  }

 private:
  static constexpr uint32_t kAudioMagic = 0x55414449;
  static constexpr uint32_t kVolumeMagic = 0x4C564449;
  static constexpr uint32_t kVolumeReplayMagic = 0x52564449;
  static constexpr size_t kFrameBytes = 4;
  static constexpr size_t kTargetBytes = 48000 * kFrameBytes * 25 / 1000;
  static constexpr size_t kCapacityBytes = 48000 * kFrameBytes * 120 / 1000;

  static void process(void* data) {
    auto* self = static_cast<LinuxPipeWireAudio*>(data);
    pw_buffer* buffer = pw_stream_dequeue_buffer(self->output_);
    if (!buffer) return;
    if (!buffer->buffer || buffer->buffer->n_datas == 0) {
      pw_stream_queue_buffer(self->output_, buffer);
      return;
    }
    spa_data& buffer_data = buffer->buffer->datas[0];
    if (!buffer_data.data || !buffer_data.chunk) {
      pw_stream_queue_buffer(self->output_, buffer);
      return;
    }
    size_t size = buffer_data.maxsize - buffer_data.maxsize % kFrameBytes;
    {
      std::lock_guard<std::mutex> hold(self->lock_);
      self->pcm_.pop(buffer_data.data, size);
    }
    pcm16_apply_gain(buffer_data.data, size, self->gain_.load(std::memory_order_relaxed));
    buffer_data.chunk->offset = 0;
    buffer_data.chunk->size = size;
    buffer_data.chunk->stride = kFrameBytes;
    pw_stream_queue_buffer(self->output_, buffer);
  }

  void volume_run() {
    pthread_setname_np(pthread_self(), "volume-link");
    while (true) {
      int fd = audio_connect_unix(volume_socket_);
      if (fd < 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        continue;
      }
      while (true) {
        uint8_t record[8];
        if (!audio_read_exact(fd, record, sizeof record)) break;
        uint32_t magic;
        float volume;
        memcpy(&magic, record, 4);
        memcpy(&volume, record + 4, 4);
        if ((magic == kVolumeMagic || magic == kVolumeReplayMagic) && volume >= 0 && volume <= 1)
          gain_.store(volume, std::memory_order_relaxed);
      }
      close(fd);
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
  }

  void run() {
    pthread_setname_np(pthread_self(), "audio-link");
    pw_stream_events events = {};
    events.version = PW_VERSION_STREAM_EVENTS;
    events.process = process;
    pw_init(nullptr, nullptr);
    while (true) {
      int fd = audio_connect_unix(socket_path_);
      if (fd < 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        continue;
      }
      uint32_t format[4];
      if (!audio_read_exact(fd, format, sizeof format) || format[0] != kAudioMagic ||
          format[1] != 48000 || format[2] != 2 || (format[3] != 16 && format[3] != 32)) {
        close(fd);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        continue;
      }
      PipeWireEndpoint endpoint;
      if (!endpoint.start(say_, false, "idroid-playback", &events, this)) {
        close(fd);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        continue;
      }
      output_ = endpoint.stream();
      {
        std::lock_guard<std::mutex> hold(lock_);
        pcm_.reset(kFrameBytes, kCapacityBytes);
      }
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
      PcmWireConverter converter(format[3]);
      say_("audio link: 48000 Hz, stereo, %u-bit", format[3]);
      bool active = false, have_audio = false, eof = false;
      int64_t last_audio = audio_monotonic_ms();
      while (true) {
        pollfd ready{fd, POLLIN, 0};
        const int result = poll(&ready, 1, 25);
        if (result < 0 && errno != EINTR) break;
        if (result > 0 && (ready.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
          while (true) {
            uint8_t buffer[4096];
            ssize_t n = recv(fd, buffer, sizeof buffer, MSG_DONTWAIT);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            if (n <= 0) {
              eof = true;
              break;
            }
            uint8_t pcm[8192];
            const size_t pcm_bytes =
                converter.convert(buffer, static_cast<size_t>(n), pcm, sizeof pcm);
            {
              std::lock_guard<std::mutex> hold(lock_);
              if (pcm_bytes) pcm_.push(pcm, pcm_bytes);
            }
            if (pcm_bytes) {
              have_audio = true;
              last_audio = audio_monotonic_ms();
            }
          }
        }
        const int64_t now = audio_monotonic_ms();
        size_t available;
        {
          std::lock_guard<std::mutex> hold(lock_);
          available = pcm_.available();
        }
        if (have_audio && !active && (available >= kTargetBytes || now - last_audio >= 50)) {
          active = endpoint.set_active(true);
        }
        if (active && now - last_audio >= 250 && available == 0) {
          endpoint.set_active(false);
          active = false;
          have_audio = false;
          if (eof) break;
        }
        if (eof && now - last_audio >= 500) break;
      }
      endpoint.set_active(false);
      close(fd);
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    pw_deinit();
  }

  Say say_;
  std::string socket_path_, volume_socket_;
  pw_stream* output_ = nullptr;
  std::mutex lock_;
  PcmRing pcm_;
  std::atomic<float> gain_{1.0f};
};

class LinuxPipeWireMic {
 public:
  using Say = void (*)(const char* fmt, ...);

  LinuxPipeWireMic(Say say, std::string directory, std::string control_path = "")
      : say_(say),
        pcm_path_(directory + "/mic-pcm.fifo"),
        demand_path_(directory + "/mic-demand.fifo"),
        control_path_(std::move(control_path)) {}

  void start() { std::thread([this] { run(); }).detach(); }

 private:
  static constexpr size_t kMonoFrame = 2;
  static constexpr size_t kCaptureCapacity = 48000 * kMonoFrame / 10;

  static void process(void* data) {
    auto* self = static_cast<LinuxPipeWireMic*>(data);
    pw_buffer* buffer = pw_stream_dequeue_buffer(self->input_);
    if (!buffer) return;
    if (!buffer->buffer || buffer->buffer->n_datas == 0) {
      pw_stream_queue_buffer(self->input_, buffer);
      return;
    }
    spa_data& buffer_data = buffer->buffer->datas[0];
    if (buffer_data.data && buffer_data.chunk && buffer_data.chunk->size) {
      std::lock_guard<std::mutex> hold(self->lock_);
      self->pcm_.push(buffer_data.data,
                      std::min<size_t>(buffer_data.chunk->size, buffer_data.maxsize));
    }
    pw_stream_queue_buffer(self->input_, buffer);
  }

  static int open_fifo(const std::string& path) {
    int fd = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st {};
    if (fstat(fd, &st) != 0 || !S_ISFIFO(st.st_mode) || st.st_uid != getuid() ||
        (st.st_mode & 07777) != 0600 || st.st_nlink != 1) {
      close(fd);
      return -1;
    }
    return fd;
  }

  static void drain(int fd) {
    uint8_t stale[4096];
    for (int i = 0; i < 16 && read(fd, stale, sizeof stale) > 0; ++i) {}
  }

  static void write_best_effort(int fd, const void* bytes, size_t size) {
    const uint8_t* data = static_cast<const uint8_t*>(bytes);
    while (size) {
      ssize_t n = write(fd, data, size);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return;
      data += n;
      size -= static_cast<size_t>(n);
    }
  }

  bool focused() const {
    if (control_path_.empty()) return true;
    int fd = open(control_path_.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char value = 0;
    const ssize_t n = read(fd, &value, 1);
    close(fd);
    return n == 1 && (value == '1' || value == 'g' || value == 'G');
  }

  void run() {
    pthread_setname_np(pthread_self(), "mic-link");
    const int demand = open_fifo(demand_path_);
    const int pcm = open_fifo(pcm_path_);
    if (demand < 0 || pcm < 0) {
      if (demand >= 0) close(demand);
      if (pcm >= 0) close(pcm);
      say_("microphone: private FIFOs unavailable");
      return;
    }
    pw_stream_events events = {};
    events.version = PW_VERSION_STREAM_EVENTS;
    events.process = process;
    pw_init(nullptr, nullptr);
    PipeWireEndpoint endpoint;
    if (!endpoint.start(say_, true, "idroid-microphone", &events, this)) {
      endpoint.stop();
      close(pcm);
      close(demand);
      pw_deinit();
      return;
    }
    input_ = endpoint.stream();
    {
      std::lock_guard<std::mutex> hold(lock_);
      pcm_.reset(kMonoFrame, kCaptureCapacity);
    }
    bool recording = false;
    int fade = 0;
    int64_t last_demand = 0;
    while (true) {
      pollfd ready{demand, POLLIN, 0};
      const int result = poll(&ready, 1, 10);
      if (result < 0 && errno != EINTR) break;
      const int64_t now = audio_monotonic_ms();
      if (result > 0 && (ready.revents & POLLIN)) {
        uint8_t requests[256];
        if (read(demand, requests, sizeof requests) > 0) last_demand = now;
      }
      const bool wanted = focused() && last_demand != 0 && now - last_demand <= 200;
      if (wanted && !recording) {
        drain(pcm);
        {
          std::lock_guard<std::mutex> hold(lock_);
          pcm_.clear();
        }
        recording = endpoint.set_active(true);
        if (recording) {
          int16_t silence[480 * 2] = {};
          write_best_effort(pcm, silence, sizeof silence);
          fade = 0;
          say_("microphone: capture started");
        }
      } else if (!wanted && recording) {
        endpoint.set_active(false);
        recording = false;
        {
          std::lock_guard<std::mutex> hold(lock_);
          pcm_.clear();
        }
        drain(pcm);
        say_("microphone: capture stopped");
      }
      if (!recording) continue;
      int16_t mono[480];
      size_t size;
      {
        std::lock_guard<std::mutex> hold(lock_);
        size = pcm_.available();
        if (size) size = pcm_.pop(mono, std::min(size, sizeof mono));
      }
      if (!size) continue;
      int16_t stereo[480 * 2];
      const size_t frames = size / kMonoFrame;
      pcm16_mono_to_stereo(mono, frames, fade, stereo);
      write_best_effort(pcm, stereo, frames * 4);
      fade = std::min(48, fade + static_cast<int>(frames));
    }
    endpoint.stop();
    close(pcm);
    close(demand);
    pw_deinit();
  }

  Say say_;
  std::string pcm_path_, demand_path_, control_path_;
  pw_stream* input_ = nullptr;
  std::mutex lock_;
  PcmRing pcm_;
};
