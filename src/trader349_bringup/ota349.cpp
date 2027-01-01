#include "ota349.h"
#include "TraderVersion.h"

#include <Arduino.h>
#include <WiFi.h>
#include <Update.h>

#include <cstring>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <esp_ota_ops.h>
#include <esp_partition.h>

#include <mbedtls/sha256.h>

// Rig address for the OTA endpoints -- same host:port as /api/state. Local
// and gitignored; see speech_config.h.example. Guarded so the firmware
// builds with no config (placeholder host, never connects).
#if __has_include("../display349/speech_config.h")
#include "../display349/speech_config.h"
#endif
#ifndef TTS_HOST
#define TTS_HOST "192.0.2.1"
#endif

namespace ota349 {
namespace {

// The ticker service the trader board already polls. OTA rides the same
// host:port so the firmware needs no second address (TTS_HOST from
// speech_config.h; the ticker service listens on 8766 there).
constexpr const char* kHost = TTS_HOST;
constexpr uint16_t kPort = 8766;

// How often the board asks the rig whether there is a new image. Slow on
// purpose: an update is not a thing that should happen often, and a fast
// poll would hammer the rig. The manifest is a few hundred bytes, but the
// download that follows is ~1 MB, so this stays gentle.
constexpr uint32_t kCheckIntervalMs = 5 * 60 * 1000;

// The first check waits long enough for the panel to be up and WiFi joined,
// so an update never competes with the boot for the network.
constexpr uint32_t kFirstCheckDelayMs = 60 * 1000;

// The download buffer. 4 KB keeps the peak heap use modest while still
// pulling a ~1 MB image in a reasonable number of writes.
constexpr size_t kChunk = 4096;

volatile bool g_busy = false;
volatile bool g_lastCheckOk = false;
char g_available[64] = {0};

// The counters are written from the OTA task and read from the render loop,
// so they are plain uint32_t behind a volatile rather than volatile
// uint32_t -- incrementing a volatile is deprecated in C++20.
uint32_t g_checks = 0;
uint32_t g_applied = 0;

// The rig's firmware manifest, as served at GET /firmware/manifest.
//
//   {"version":"0.1.11-trader349","size":1153120,"sha256":"<hex>"}
//
// The sha256 is of the firmware.bin file -- the app image, not the merged
// factory image. The board writes the app image into app1.
struct Manifest {
  char version[64] = {0};
  size_t size = 0;
  char sha256[65] = {0};
};

// Read one HTTP response into a buffer. Returns the byte count, or -1.
// (Adapted from the pet board's ota143 -- the CR-skip and the
// connected()||available() body loop are both load-bearing fixes.)
int httpGet(const char* path, uint8_t* out, size_t capacity, int* statusOut) {
  WiFiClient client;
  if (!client.connect(kHost, kPort, 8000)) {
    return -1;
  }
  client.setTimeout(60000);
  client.print("GET ");
  client.print(path);
  client.print(" HTTP/1.1\r\nHost: ");
  client.print(kHost);
  client.print("\r\nConnection: close\r\n\r\n");

  if (statusOut) {
    *statusOut = 0;
  }
  size_t contentLength = 0;
  bool haveLength = false;
  bool headersDone = false;
  char line[256];
  size_t lineLen = 0;
  while ((client.connected() || client.available()) && !headersDone) {
    while (client.available()) {
      const char c = (char)client.read();
      if (c == '\n') {
        line[lineLen] = 0;
        if (lineLen == 0) {
          headersDone = true;
          break;
        }
        if (statusOut && *statusOut == 0 && line[0] == 'H') {
          const char* sp = strchr(line, ' ');
          if (sp) {
            *statusOut = (int)strtol(sp + 1, nullptr, 10);
          }
        }
        if (strncasecmp(line, "Content-Length:", 15) == 0) {
          contentLength = (size_t)strtoul(line + 15, nullptr, 10);
          haveLength = true;
        }
        lineLen = 0;
      } else if (c != '\r' && lineLen + 1 < sizeof(line)) {
        // Skip the CR. With it kept, the blank line that ends the headers
        // arrives as "\r\n" -- length 1, never 0 -- so headersDone never
        // flips, the body gets eaten as header lines, and the request dies
        // in a timeout.
        line[lineLen++] = c;
      }
    }
  }
  if (!headersDone) {
    client.stop();
    return -1;
  }
  if (!haveLength) {
    client.stop();
    return -1;
  }
  if (contentLength > capacity) {
    client.stop();
    return -1;
  }

  size_t n = 0;
  // connected() OR available(): the rig answers with "Connection: close",
  // so the socket goes half-closed as soon as the body is in the buffer.
  // Requiring connected() alone ends the read with an empty body.
  while ((client.connected() || client.available()) && n < contentLength) {
    const int avail = client.available();
    if (avail > 0) {
      size_t want = (size_t)avail;
      if (want > contentLength - n) {
        want = contentLength - n;
      }
      const int got = client.readBytes((char*)(out + n), want);
      if (got > 0) {
        n += (size_t)got;
      }
    } else {
      delay(1);
    }
  }
  client.stop();
  return (int)n;
}

// Pull the JSON manifest off the rig. The parser is deliberately small:
// the rig's own service writes this document, so the shape is known.
bool readManifest(Manifest* out) {
  static uint8_t buf[1024];
  int status = 0;
  const int n = httpGet("/firmware/manifest", buf, sizeof(buf) - 1, &status);
  if (n <= 0) {
    return false;
  }
  buf[n] = 0;
  const char* json = (const char*)buf;

  const char* v = strstr(json, "\"version\"");
  if (!v) {
    return false;
  }
  v = strchr(v, ':');
  if (!v) {
    return false;
  }
  const char* q1 = strchr(v, '"');
  if (!q1) {
    return false;
  }
  q1++;
  const char* q2 = strchr(q1, '"');
  if (!q2) {
    return false;
  }
  const size_t vlen = (size_t)(q2 - q1);
  if (vlen == 0 || vlen >= sizeof(out->version)) {
    return false;
  }
  memcpy(out->version, q1, vlen);
  out->version[vlen] = 0;

  const char* s = strstr(json, "\"size\"");
  if (!s) {
    return false;
  }
  s = strchr(s, ':');
  if (!s) {
    return false;
  }
  out->size = (size_t)strtoul(s + 1, nullptr, 10);
  if (out->size == 0) {
    return false;
  }

  const char* h = strstr(json, "\"sha256\"");
  if (!h) {
    return false;
  }
  h = strchr(h, ':');
  if (!h) {
    return false;
  }
  const char* hq1 = strchr(h, '"');
  if (!hq1) {
    return false;
  }
  hq1++;
  const char* hq2 = strchr(hq1, '"');
  if (!hq2) {
    return false;
  }
  const size_t hlen = (size_t)(hq2 - hq1);
  if (hlen != 64) {
    return false;
  }
  memcpy(out->sha256, hq1, 64);
  out->sha256[64] = 0;
  return true;
}

// Pull the app image and write it into the app1 slot.
//
// The image is verified against the manifest's sha256 BEFORE the boot
// partition is switched, so a truncated or corrupted download never becomes
// the running image.
bool downloadAndWrite(const Manifest& m) {
  // The connection is opened by hand here rather than through httpGet(),
  // because the body is ~1 MB and has to be written to flash in chunks
  // rather than held in RAM.
  WiFiClient client;
  if (!client.connect(kHost, kPort, 10000)) {
    Serial.println("ota349: rig unreachable");
    return false;
  }
  client.setTimeout(120000);
  client.print("GET /firmware/app.bin HTTP/1.1\r\nHost: ");
  client.print(kHost);
  client.print("\r\nConnection: close\r\n\r\n");

  // Skip the headers.
  bool headersDone = false;
  char line[128];
  size_t lineLen = 0;
  while ((client.connected() || client.available()) && !headersDone) {
    while (client.available()) {
      const char c = (char)client.read();
      if (c == '\n') {
        line[lineLen] = 0;
        if (lineLen == 0) {
          headersDone = true;
          break;
        }
        lineLen = 0;
      } else if (c != '\r' && lineLen + 1 < sizeof(line)) {
        // Skip the CR (see httpGet -- keeping it stalls header parsing).
        line[lineLen++] = c;
      }
    }
  }
  if (!headersDone) {
    Serial.println("ota349: no headers");
    client.stop();
    return false;
  }

  if (!Update.begin(m.size, U_FLASH)) {
    Serial.printf("ota349: Update.begin failed (%s)\n", Update.errorString());
    client.stop();
    return false;
  }

  // SHA-256 of the bytes as they arrive, so the image can be checked
  // against the manifest before it is activated.
  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts(&sha, 0);

  static uint8_t chunk[kChunk];
  size_t written = 0;
  while ((client.connected() || client.available()) && written < m.size) {
    const int avail = client.available();
    if (avail > 0) {
      const size_t want = m.size - written < kChunk ? m.size - written : kChunk;
      const int got = client.readBytes(chunk, want);
      if (got <= 0) {
        break;
      }
      mbedtls_sha256_update(&sha, chunk, got);
      if (Update.write(chunk, (size_t)got) != (size_t)got) {
        Serial.printf("ota349: write failed (%s)\n", Update.errorString());
        Update.abort();
        mbedtls_sha256_free(&sha);
        client.stop();
        return false;
      }
      written += (size_t)got;
    } else {
      delay(1);
    }
  }
  client.stop();

  if (written != m.size) {
    Serial.printf("ota349: short image %u/%u\n", (unsigned)written, (unsigned)m.size);
    Update.abort();
    mbedtls_sha256_free(&sha);
    return false;
  }

  uint8_t digest[32];
  mbedtls_sha256_finish(&sha, digest);
  mbedtls_sha256_free(&sha);

  char hex[65];
  for (int i = 0; i < 32; ++i) {
    snprintf(hex + i * 2, 3, "%02x", digest[i]);
  }
  hex[64] = 0;
  if (strcmp(hex, m.sha256) != 0) {
    Serial.println("ota349: sha256 mismatch -- aborting, app0 untouched");
    Update.abort();
    return false;
  }

  if (!Update.end(true)) {
    Serial.printf("ota349: Update.end failed (%s)\n", Update.errorString());
    return false;
  }
  return true;
}

// The update task.
void otaTask(void*) {
  // Wait for the WiFi the render loop brings up.
  while (WiFi.status() != WL_CONNECTED) {
    delay(1000);
  }
  delay(kFirstCheckDelayMs);

  for (;;) {
    ++g_checks;
    Manifest m;
    const bool got = readManifest(&m);
    g_lastCheckOk = got;
    Serial.printf("ota349: check %u, running %s, rig offers %s\n",
                  (unsigned)g_checks, trader_version::kBuild,
                  got ? m.version : "<no manifest>");
    if (got) {
      strncpy(g_available, m.version, sizeof(g_available) - 1);
      g_available[sizeof(g_available) - 1] = 0;
      // Only act on a version that differs from the running one.
      if (strcmp(m.version, trader_version::kBuild) != 0) {
        Serial.printf("ota349: version differs, pulling %s\n", m.version);
        g_busy = true;
        if (downloadAndWrite(m)) {
          Serial.println("ota349: image written, rebooting into it");
          ++g_applied;
          delay(500);
          ESP.restart();
        }
        Serial.println("ota349: update failed, staying on the running image");
        g_busy = false;
      }
    }
    for (uint32_t waited = 0; waited < kCheckIntervalMs; waited += 1000) {
      delay(1000);
    }
  }
}

}  // namespace

void begin() {
  // If this image booted in the PENDING_VERIFY state, it is a fresh OTA
  // build that has not confirmed itself yet. It reached setup(), so it works
  // -- confirm it now, before the next reset can roll it back. If it had
  // failed to reach setup(), the bootloader would already have rolled back.
  // (No-op when the bootloader has rollback disabled.)
  const esp_partition_t* running = esp_ota_get_running_partition();
  if (running != nullptr) {
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
      if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        Serial.println("ota349: running image confirmed");
      }
    }
  }

  // Referencing kBuild keeps the TRADER_BUILD= record in the image so the
  // rig can read it back for the stale-image guard.
  Serial.printf("ota349: %s\n", trader_version::kRecord);
  xTaskCreate(otaTask, "ota349", 8192, nullptr, 2, nullptr);
}

bool busy() { return g_busy; }
const char* version() { return trader_version::kBuild; }
const char* availableVersion() { return g_available; }
bool lastCheckOk() { return g_lastCheckOk; }
uint32_t checks() { return g_checks; }
uint32_t applied() { return g_applied; }

}  // namespace ota349