#include "speaker.h"

#include "board_pins.h"

#include <Arduino.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <driver/i2s_std.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MINIMP3_NO_SIMD
#define MINIMP3_ONLY_MP3
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

static const char *kSoundPath = "/sound.mp3";
static const char *kNvsNs = "spk";
static const size_t kMaxClipBytes = 512 * 1024;
static const int kPlayLoops = 5;
// Default 80% — full scale at 3.3 V / 9 dB is loud for the 1 W speaker.
static const int kDefVolume = 80;

static bool s_mounted = false;
static volatile bool s_busy = false;
static volatile bool s_stop = false;
static volatile int s_volume = kDefVolume;
static Preferences s_prefs;
static i2s_chan_handle_t s_tx = nullptr;
static bool s_i2sOn = false;
static int s_hz = 0;

static mp3dec_t s_dec;
static int16_t s_pcm[MINIMP3_MAX_SAMPLES_PER_FRAME * 2];

// File is loaded on the caller (internal stack). Decode task uses a PSRAM
// stack and must not touch flash/LittleFS — that freezes the chip.
static constexpr uint32_t kPlayStackWords = 32768 / sizeof(StackType_t);
static StackType_t *s_playStack = nullptr;
static StaticTask_t s_playTcb;
static uint8_t *s_clip = nullptr;
static size_t s_clipLen = 0;

static void ampEnable(bool on) {
  digitalWrite(PIN_AMP_SD, on ? HIGH : LOW);
}

static bool writeAll(const void *src, size_t n) {
  const uint8_t *p = static_cast<const uint8_t *>(src);
  while (n > 0) {
    if (s_stop) {
      return false;
    }
    size_t wrote = 0;
    if (i2s_channel_write(s_tx, p, n, &wrote, 1000) != ESP_OK || wrote == 0) {
      return false;
    }
    p += wrote;
    n -= wrote;
  }
  return true;
}

static bool ensureI2s(int hz) {
  if (hz <= 0) {
    return false;
  }
  if (s_tx == nullptr) {
    i2s_chan_config_t chan =
        I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.dma_desc_num = 8;
    chan.dma_frame_num = 256;
    chan.auto_clear = true;
    if (i2s_new_channel(&chan, &s_tx, nullptr) != ESP_OK) {
      return false;
    }
    i2s_std_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(static_cast<uint32_t>(hz));
    cfg.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                       I2S_SLOT_MODE_STEREO);
    cfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    cfg.gpio_cfg.bclk = static_cast<gpio_num_t>(PIN_AMP_BCLK);
    cfg.gpio_cfg.ws = static_cast<gpio_num_t>(PIN_AMP_LRC);
    cfg.gpio_cfg.dout = static_cast<gpio_num_t>(PIN_AMP_DIN);
    cfg.gpio_cfg.din = I2S_GPIO_UNUSED;
    if (i2s_channel_init_std_mode(s_tx, &cfg) != ESP_OK) {
      i2s_del_channel(s_tx);
      s_tx = nullptr;
      return false;
    }
    s_hz = hz;
  } else if (hz != s_hz) {
    if (s_i2sOn) {
      i2s_channel_disable(s_tx);
      s_i2sOn = false;
    }
    i2s_std_clk_config_t clk =
        I2S_STD_CLK_DEFAULT_CONFIG(static_cast<uint32_t>(hz));
    if (i2s_channel_reconfig_std_clock(s_tx, &clk) != ESP_OK) {
      return false;
    }
    s_hz = hz;
  }
  if (!s_i2sOn) {
    if (i2s_channel_enable(s_tx) != ESP_OK) {
      return false;
    }
    s_i2sOn = true;
  }
  return true;
}

static void i2sStop(void) {
  if (s_tx != nullptr && s_i2sOn) {
    i2s_channel_disable(s_tx);
    s_i2sOn = false;
  }
}

// Write mono PCM as stereo I2S (left+right same; amp SD selects left).
static bool writeMono(const int16_t *mono, int samples) {
  int16_t chunk[256];
  int n = 0;
  for (int i = 0; i < samples; ++i) {
    if (s_stop) {
      return false;
    }
    int32_t s = static_cast<int32_t>(mono[i]) * s_volume / 100;
    if (s > 32767) {
      s = 32767;
    } else if (s < -32768) {
      s = -32768;
    }
    const int16_t v = static_cast<int16_t>(s);
    chunk[n++] = v;
    chunk[n++] = v;
    if (n == 256) {
      if (!writeAll(chunk, sizeof(chunk))) {
        return false;
      }
      n = 0;
    }
  }
  if (n > 0 && !writeAll(chunk, static_cast<size_t>(n) * sizeof(int16_t))) {
    return false;
  }
  return true;
}

static bool writeSilence(int samples) {
  int16_t zeros[128];
  memset(zeros, 0, sizeof(zeros));
  int left = samples * 2; // stereo frames
  while (left > 0) {
    if (s_stop) {
      return false;
    }
    const int n = left > 128 ? 128 : left;
    if (!writeAll(zeros, static_cast<size_t>(n) * sizeof(int16_t))) {
      return false;
    }
    left -= n;
  }
  return true;
}

// Decode MP3 once into mono PCM in PSRAM, then play that buffer exactly N times.
static void playClip(const uint8_t *data, size_t size) {
  if (data == nullptr || size == 0) {
    return;
  }

  int16_t *mono = nullptr;
  size_t monoCap = 0;
  size_t monoLen = 0;
  int hz = 0;

  mp3dec_init(&s_dec);
  size_t off = 0;
  while (off < size) {
    mp3dec_frame_info_t info;
    memset(&info, 0, sizeof(info));
    const int remain = static_cast<int>(size - off);
    const int samples =
        mp3dec_decode_frame(&s_dec, data + off, remain, s_pcm, &info);
    if (info.frame_bytes <= 0) {
      break;
    }
    if (info.frame_bytes > remain) {
      break;
    }
    off += static_cast<size_t>(info.frame_bytes);
    if (samples <= 0 || info.hz <= 0 || info.channels <= 0) {
      continue;
    }
    if (hz == 0) {
      hz = info.hz;
      Serial.printf("play: %d Hz %d ch %d kbps\n", info.hz, info.channels,
                    info.bitrate_kbps);
    }
    if (monoLen + static_cast<size_t>(samples) > monoCap) {
      size_t need = monoCap == 0 ? 8192 : monoCap * 2;
      while (need < monoLen + static_cast<size_t>(samples)) {
        need *= 2;
      }
      // Cap ~30 s at 22.05 kHz so a long clip cannot run forever.
      const size_t kMaxMono = 30 * 22050;
      if (need > kMaxMono) {
        need = kMaxMono;
      }
      if (monoLen >= need) {
        Serial.println("play: clip truncated");
        break;
      }
      int16_t *grown = static_cast<int16_t *>(heap_caps_realloc(
          mono, need * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
      if (grown == nullptr) {
        Serial.println("play: pcm alloc failed");
        heap_caps_free(mono);
        return;
      }
      mono = grown;
      monoCap = need;
    }
    for (int i = 0; i < samples; ++i) {
      if (monoLen >= monoCap) {
        break;
      }
      if (info.channels <= 1) {
        mono[monoLen++] = s_pcm[i];
      } else {
        const int32_t m =
            (static_cast<int32_t>(s_pcm[i * 2]) + s_pcm[i * 2 + 1]) / 2;
        mono[monoLen++] = static_cast<int16_t>(m);
      }
    }
    if (monoLen >= monoCap) {
      Serial.println("play: clip truncated");
      break;
    }
  }

  if (mono == nullptr || monoLen == 0 || hz <= 0) {
    Serial.println("play: no audio frames");
    heap_caps_free(mono);
    return;
  }

  Serial.printf("play: %u samples, %d loops, vol=%d\n",
                static_cast<unsigned>(monoLen), kPlayLoops, s_volume);
  if (!ensureI2s(hz)) {
    Serial.println("play: i2s init failed");
    heap_caps_free(mono);
    return;
  }

  ampEnable(true);
  const int gap = hz / 10; // 100 ms between repeats
  for (int loop = 0; loop < kPlayLoops; ++loop) {
    if (s_stop) {
      break;
    }
    Serial.printf("play: loop %d/%d\n", loop + 1, kPlayLoops);
    if (!writeMono(mono, static_cast<int>(monoLen))) {
      if (!s_stop) {
        Serial.println("play: i2s write failed");
      }
      break;
    }
    if (loop + 1 < kPlayLoops && !writeSilence(gap)) {
      if (!s_stop) {
        Serial.println("play: i2s write failed");
      }
      break;
    }
  }
  if (!s_stop) {
    writeSilence(128);
  }
  ampEnable(false);
  i2sStop();
  heap_caps_free(mono);
  if (s_stop) {
    Serial.println("play: cancelled");
  } else {
    Serial.println("play: done");
  }
}

static void freeClip(void) {
  if (s_clip != nullptr) {
    heap_caps_free(s_clip);
    s_clip = nullptr;
    s_clipLen = 0;
  }
}

static void playTask(void *) {
  playClip(s_clip, s_clipLen);
  freeClip();
  s_busy = false;
  vTaskDelete(nullptr);
}

static bool loadClipFromFs(void) {
  File file = LittleFS.open(kSoundPath, FILE_READ);
  if (!file) {
    Serial.println("play: open failed");
    return false;
  }
  const size_t n = file.size();
  if (n == 0 || n > kMaxClipBytes) {
    Serial.printf("play: bad size %u\n", static_cast<unsigned>(n));
    file.close();
    return false;
  }
  uint8_t *buf = static_cast<uint8_t *>(
      heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (buf == nullptr) {
    Serial.println("play: clip alloc failed");
    file.close();
    return false;
  }
  const size_t got = file.read(buf, n);
  file.close();
  if (got != n) {
    Serial.println("play: short read");
    heap_caps_free(buf);
    return false;
  }
  s_clip = buf;
  s_clipLen = n;
  Serial.printf("play: loaded %u bytes\n", static_cast<unsigned>(n));
  return true;
}

int speakerGetVolume(void) { return s_volume; }

void speakerSetVolume(int percent) {
  if (percent < 0) {
    percent = 0;
  } else if (percent > 100) {
    percent = 100;
  }
  s_volume = percent;
  s_prefs.begin(kNvsNs, false);
  s_prefs.putUChar("vol", static_cast<uint8_t>(percent));
  s_prefs.end();
  Serial.printf("vol=%d\n", s_volume);
}

void speakerBegin(void) {
  pinMode(PIN_AMP_SD, OUTPUT);
  ampEnable(false);

  s_prefs.begin(kNvsNs, true);
  s_volume = static_cast<int>(s_prefs.getUChar("vol", kDefVolume));
  s_prefs.end();
  if (s_volume < 0) {
    s_volume = 0;
  } else if (s_volume > 100) {
    s_volume = 100;
  }
  Serial.printf("speaker vol=%d\n", s_volume);

  // PlatformIO uploadfs builds LittleFS into the partition labeled "spiffs".
  if (!LittleFS.begin(false, "/littlefs", 10, "spiffs")) {
    Serial.println(
        "LittleFS mount failed — put sound.mp3 in data/ and run: ./scripts/flash.sh mp3");
    return;
  }
  s_mounted = true;
  if (!LittleFS.exists(kSoundPath)) {
    Serial.println(
        "no /sound.mp3 — put sound.mp3 in data/ and run: ./scripts/flash.sh mp3");
    return;
  }
  File file = LittleFS.open(kSoundPath, FILE_READ);
  Serial.printf("sound.mp3 %u bytes\n", static_cast<unsigned>(file.size()));
  file.close();
}

void speakerStop(void) {
  if (!s_busy) {
    return;
  }
  s_stop = true;
  // Drop amp immediately so the user hears silence before the play task
  // finishes draining its current I2S chunk.
  ampEnable(false);
  Serial.println("play: stop requested");
}

SpeakerStatus speakerPlay(void) {
  if (s_busy) {
    Serial.println("play: busy");
    return SPEAKER_BUSY;
  }
  if (!s_mounted || !LittleFS.exists(kSoundPath)) {
    Serial.println(
        "play: missing /sound.mp3 — put sound.mp3 in data/ and run: ./scripts/flash.sh mp3");
    return SPEAKER_NO_FILE;
  }
  if (s_playStack == nullptr) {
    s_playStack = static_cast<StackType_t *>(heap_caps_malloc(
        kPlayStackWords * sizeof(StackType_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (s_playStack == nullptr) {
      Serial.println("play: PSRAM stack alloc failed");
      return SPEAKER_FAILED;
    }
  }
  if (!loadClipFromFs()) {
    return SPEAKER_FAILED;
  }
  s_stop = false;
  s_busy = true;
  TaskHandle_t handle = xTaskCreateStaticPinnedToCore(
      playTask, "mp3", kPlayStackWords, nullptr, 1, s_playStack, &s_playTcb, 1);
  if (handle == nullptr) {
    freeClip();
    s_busy = false;
    Serial.println("play: task failed");
    return SPEAKER_FAILED;
  }
  return SPEAKER_STARTED;
}
