// SPDX-License-Identifier: GPL-3.0-or-later

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../gpu/host/linux_audio_pipewire.hpp"

namespace {

int check(bool ok, const char* what) {
  if (ok) return 0;
  fprintf(stderr, "pipewireaudiotest: %s\n", what);
  return 1;
}

int ring() {
  PcmRing pcm;
  pcm.reset(4, 16);
  const uint8_t first[] = {0, 1, 2, 3, 4, 5};
  pcm.push(first, sizeof first);
  uint8_t out[20] = {};
  if (check(pcm.available() == 6, "size after append") ||
      check(pcm.pop(out, 4) == 4 && memcmp(out, first, 4) == 0, "first frame") ||
      check(pcm.available() == 2, "size after first pop") ||
      check(pcm.pop(out, 8) == 2, "short pop") ||
      check(out[0] == 4 && out[1] == 5 && out[2] == 0 && out[7] == 0, "zero fill"))
    return 1;

  const uint8_t many[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19};
  pcm.push(many, sizeof many);
  if (check(pcm.available() == 16, "large append is bounded") ||
      check(pcm.pop(out, 16) == 16 && memcmp(out, many + 4, 16) == 0, "large append keeps newest"))
    return 1;

  pcm.push(many, sizeof many);
  const uint8_t tail[] = {20, 21, 22};
  pcm.push(tail, sizeof tail);
  if (check(pcm.available() == 15, "odd overflow drops a whole frame") ||
      check(pcm.pop(out, 16) == 15 && out[0] == 8 && out[11] == 19 && out[14] == 22,
            "odd overflow keeps the newest bytes") ||
      check(pcm.pop(out, 4) == 0 && out[0] == 0 && out[3] == 0,
            "empty read is zero filled"))
    return 1;
  return 0;
}

int samples() {
  int16_t gain[] = {1000, -1000, 30000, -30000};
  pcm16_apply_gain(gain, sizeof gain, 2.0f);
  if (check(gain[0] == 2000 && gain[1] == -2000 && gain[2] == 32767 && gain[3] == -32768,
            "gain and saturation"))
    return 1;
  const int16_t mono[] = {800, -800, 4000, -4000};
  int16_t stereo[8];
  pcm16_mono_to_stereo(mono, 4, 0, stereo);
  if (check(stereo[0] == 0 && stereo[1] == 0, "capture fades in") ||
      check(stereo[2] == stereo[3] && stereo[4] == stereo[5] && stereo[6] == stereo[7],
            "mono duplicated to both channels") ||
      check(stereo[2] < 0 && stereo[4] > 0 && stereo[6] < 0, "capture polarity"))
    return 1;
  pcm16_mono_to_stereo(mono, 4, 48, stereo);
  if (check(stereo[0] == 100 && stereo[1] == 100 && stereo[2] == -100 && stereo[3] == -100 &&
            stereo[4] == 500 && stereo[6] == -500, "capture gain and headroom"))
    return 1;
  return 0;
}

int wire() {
  const float mix[] = {0.5f, -0.5f, 1.0f, -1.0f, 2.0f, -2.0f, 0.0f, 0.0f};
  uint8_t wire_bytes[sizeof mix];
  memcpy(wire_bytes, mix, sizeof mix);
  uint8_t out[64] = {};

  PcmWireConverter split(32);
  size_t total = 0;
  for (size_t i = 0; i < sizeof wire_bytes; ++i) {
    total += split.convert(wire_bytes + i, 1, out + total, sizeof out - total);
  }
  int16_t pcm[8] = {};
  memcpy(pcm, out, sizeof pcm);
  if (check(total == sizeof pcm, "float32 byte-split produces whole S16 stereo frames") ||
      check(pcm[0] == 16383 && pcm[1] == -16384 && pcm[2] == 32767 && pcm[3] == -32768,
            "float32 conversion and saturation") ||
      check(pcm[4] == 32767 && pcm[5] == -32768 && pcm[6] == 0 && pcm[7] == 0,
            "float32 out-of-range clamped"))
    return 1;

  const uint16_t s16in[] = {100, 200, 300, 400};
  PcmWireConverter passthrough(16);
  size_t got = passthrough.convert(reinterpret_cast<const uint8_t*>(s16in), 5, out, sizeof out);
  if (check(got == 4 && memcmp(out, s16in, 4) == 0, "s16 first partial frame") ||
      check(passthrough.convert(reinterpret_cast<const uint8_t*>(s16in) + 5, 3, out, sizeof out) ==
                4,
            "s16 remainder frame"))
    return 1;
  return 0;
}

}  // namespace

int main() {
  if (ring() || samples() || wire()) return 1;
  puts("pipewireaudiotest: queue, overflow, gain and capture conversion ok");
  return 0;
}
