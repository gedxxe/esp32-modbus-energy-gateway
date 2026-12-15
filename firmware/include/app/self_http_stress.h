// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Bench-only HTTP self-stress for the Heltec V3.4 Gateway and Energy Station.
// The board attacks its own web server through lwIP loopback (127.0.0.1), so
// no laptop has to leave its network. Each scenario reproduces a field pattern
// that can hold a server task past the task watchdog or exhaust the heap:
//   STALL    request a large document, read a little, stop reading (weak
//            Wi-Fi, browser tab in the background)
//   BURST    several complete requests back to back (dashboard polling)
//   FLOOD    more simultaneous connections than the server accepts
//   SLOW     a header sent one byte at a time (slowloris)
//   ABORT    reset the connection in the middle of a response
//   SQUEEZE  hold a heap block while requests run (low-memory paths)
// The same file is kept identical in both repositories; only the path list
// and the build flags differ. Never compiled into a production image.
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>

namespace self_stress {

enum Scenario : uint8_t { STALL, BURST, FLOOD, SLOW, ABORT, SQUEEZE, kScenarios };
inline const char *scenarioName(uint8_t s) {
  static const char *names[] = {"stall", "burst", "flood", "slow", "abort", "squeeze"};
  return s < kScenarios ? names[s] : "?";
}

struct Config {
  uint16_t port = 80;
  const char *const *paths = nullptr;  // GET paths, cycled per request
  uint8_t pathCount = 0;
  const char *extraHeader = "";        // e.g. an access-code header line ending in \r\n
  uint8_t enabledMask = (1u << kScenarios) - 1;
  uint32_t gapMs = 1500;               // pause between scenarios
  uint32_t stallMs = 12000;            // how long STALL keeps the socket open unread
  uint8_t burstCount = 6;
  uint8_t floodSockets = 10;
  uint32_t slowByteMs = 400;           // SLOW: one header byte per interval
  uint32_t squeezeBytes = 20000;
  uint32_t reportMs = 30000;
  uint32_t ioTimeoutMs = 10000;        // client-side receive limit per request
};

constexpr uint8_t kMaxPaths = 8;

struct Counters {
  uint32_t runs[kScenarios] = {}, failures[kScenarios] = {};
  uint32_t worstMs[kScenarios] = {};
  uint32_t pathWorstMs[kMaxPaths] = {};  // complete requests only (BURST, SQUEEZE)
  uint32_t requests = 0, responses = 0, status503 = 0, refused = 0;
};

class Engine {
 public:
  explicit Engine(const Config &c) : c_(c) {}

  // Runs forever in its own task.
  void run() {
    uint32_t lastReport = now();
    uint8_t next = 0;
    for (;;) {
      for (uint8_t tries = 0; tries < kScenarios && !(c_.enabledMask & (1u << next)); ++tries)
        next = (next + 1) % kScenarios;
      if (c_.enabledMask & (1u << next)) {
        const uint32_t start = now();
        const bool ok = runScenario(next);
        const uint32_t ms = now() - start;
        ++n_.runs[next];
        if (!ok) ++n_.failures[next];
        if (ms > n_.worstMs[next]) n_.worstMs[next] = ms;
        next = (next + 1) % kScenarios;
      }
      if (now() - lastReport >= c_.reportMs) { lastReport = now(); report(); }
      vTaskDelay(pdMS_TO_TICKS(c_.gapMs));
    }
  }

  const Counters &counters() const { return n_; }

 private:
  static uint32_t now() { return uint32_t(esp_timer_get_time() / 1000); }
  uint8_t nextPath() { return c_.pathCount ? uint8_t(pathIndex_++ % c_.pathCount) : 0; }
  const char *pathAt(uint8_t i) const { return c_.pathCount ? c_.paths[i] : "/"; }
  const char *path() { return pathAt(nextPath()); }

  int open() {
    const int s = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s < 0) { ++n_.refused; return -1; }
    timeval tv{};
    tv.tv_sec = c_.ioTimeoutMs / 1000;
    tv.tv_usec = (c_.ioTimeoutMs % 1000) * 1000;
    lwip_setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    lwip_setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(c_.port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (lwip_connect(s, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0) {
      lwip_close(s);
      ++n_.refused;
      return -1;
    }
    return s;
  }
  bool sendRequest(int s, const char *p) {
    char req[192];
    const int len = snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\n%sConnection: close\r\n\r\n",
                             p, c_.extraHeader ? c_.extraHeader : "");
    ++n_.requests;
    return len > 0 && len < int(sizeof(req)) && lwip_send(s, req, len, 0) == len;
  }
  // Reads up to `limit` bytes, or (limit 0) until the response is complete:
  // Content-Length reached, the final chunk seen, or the server closed. A
  // keep-alive server is not waited on. True when a status line arrived.
  bool readResponse(int s, size_t limit) {
    char buf[512];
    char head[1024];     // status line and headers (security headers make them long)
    size_t headUsed = 0, total = 0, bodyStart = 0;
    long length = -1;
    bool status = false, chunked = false;
    char tail[5] = {};   // last five bytes: "0\r\n\r\n" ends a chunked body
    for (;;) {
      const int r = lwip_recv(s, buf, sizeof(buf), 0);
      if (r <= 0) break;
      if (!total && r >= 12 && !memcmp(buf, "HTTP/1.", 7)) {
        status = true;
        if (!memcmp(buf + 9, "503", 3)) ++n_.status503;
      }
      if (headUsed < sizeof(head) - 1) {
        const size_t take = size_t(r) < sizeof(head) - 1 - headUsed ? size_t(r) : sizeof(head) - 1 - headUsed;
        memcpy(head + headUsed, buf, take);
        headUsed += take;
        head[headUsed] = 0;
        if (!bodyStart) {
          if (const char *end = strstr(head, "\r\n\r\n")) {
            bodyStart = size_t(end - head) + 4;
            if (const char *cl = strcasestr(head, "Content-Length:")) length = strtol(cl + 15, nullptr, 10);
            chunked = strcasestr(head, "Transfer-Encoding: chunked") != nullptr;
          }
        }
      }
      for (int i = 0; i < r; ++i) { memmove(tail, tail + 1, 4); tail[4] = buf[i]; }
      total += size_t(r);
      if (limit && total >= limit) break;
      if (bodyStart && length >= 0 && total >= bodyStart + size_t(length)) break;
      if (bodyStart && chunked && !memcmp(tail, "0\r\n\r\n", 5)) break;
    }
    if (status) ++n_.responses;
    return status;
  }
  static void resetClose(int s) {
    linger l{1, 0};  // RST instead of FIN
    lwip_setsockopt(s, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
    lwip_close(s);
  }

  // One complete request on the next path; records that path's worst time.
  bool request() {
    const uint8_t i = nextPath();
    const uint32_t start = now();
    const int s = open();
    if (s < 0) return false;
    const bool ok = sendRequest(s, pathAt(i)) && readResponse(s, 0);
    lwip_close(s);
    const uint32_t ms = now() - start;
    if (i < kMaxPaths && ms > n_.pathWorstMs[i]) n_.pathWorstMs[i] = ms;
    return ok;
  }

  bool runScenario(uint8_t which) {
    switch (which) {
      case STALL: {
        const int s = open();
        if (s < 0) return false;
        const bool ok = sendRequest(s, path()) && readResponse(s, 256);
        vTaskDelay(pdMS_TO_TICKS(c_.stallMs));  // stop reading; the server must give up, not the board
        lwip_close(s);
        return ok;
      }
      case BURST: {
        bool ok = true;
        for (uint8_t i = 0; i < c_.burstCount; ++i) ok = request() && ok;
        return ok;
      }
      case FLOOD: {
        int sockets[16];
        const uint8_t count = c_.floodSockets < 16 ? c_.floodSockets : 16;
        uint8_t opened = 0;
        for (uint8_t i = 0; i < count; ++i) {
          const int s = open();
          if (s < 0) break;
          sockets[opened++] = s;
          sendRequest(s, path());
        }
        for (uint8_t i = 0; i < opened; ++i) { readResponse(sockets[i], 0); lwip_close(sockets[i]); }
        return opened > 0;
      }
      case SLOW: {
        const int s = open();
        if (s < 0) return false;
        char req[160];
        const int len = snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\n", path());
        bool alive = true;
        for (int i = 0; i < len && alive; ++i) {
          alive = lwip_send(s, req + i, 1, 0) == 1;
          vTaskDelay(pdMS_TO_TICKS(c_.slowByteMs));
        }
        lwip_close(s);
        return true;  // Success = the board survives; the server may drop us.
      }
      case ABORT: {
        const int s = open();
        if (s < 0) return false;
        const bool ok = sendRequest(s, path()) && readResponse(s, 128);
        resetClose(s);
        return ok;
      }
      case SQUEEZE: {
        void *block = heap_caps_malloc(c_.squeezeBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        const bool ok = request();
        heap_caps_free(block);
        return ok || block == nullptr;
      }
    }
    return false;
  }

  void report() {
    constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    char line[320];
    int used = snprintf(line, sizeof(line), "[Stress] up=%lus heap=%u/%u largest=%u req=%lu resp=%lu 503=%lu refused=%lu",
                        (unsigned long)(now() / 1000), unsigned(heap_caps_get_free_size(caps)),
                        unsigned(heap_caps_get_minimum_free_size(caps)), unsigned(heap_caps_get_largest_free_block(caps)),
                        (unsigned long)n_.requests, (unsigned long)n_.responses, (unsigned long)n_.status503,
                        (unsigned long)n_.refused);
    for (uint8_t i = 0; i < kScenarios && used > 0 && used < int(sizeof(line)); ++i)
      if (n_.runs[i])
        used += snprintf(line + used, sizeof(line) - used, " %s=%lu/%lu/%lums", scenarioName(i),
                         (unsigned long)n_.runs[i], (unsigned long)n_.failures[i], (unsigned long)n_.worstMs[i]);
    printf("%s\n", line);
    used = snprintf(line, sizeof(line), "[Stress] worst per path:");
    for (uint8_t i = 0; i < c_.pathCount && i < kMaxPaths && used > 0 && used < int(sizeof(line)); ++i)
      used += snprintf(line + used, sizeof(line) - used, " %s=%lums", pathAt(i), (unsigned long)n_.pathWorstMs[i]);
    printf("%s\n", line);
  }

  Config c_;
  Counters n_;
  uint32_t pathIndex_ = 0;
};

}  // namespace self_stress
