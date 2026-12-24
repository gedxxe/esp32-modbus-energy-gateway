// SPDX-License-Identifier: GPL-3.0-only
// Heltec V3.4 Adaptive-LoRa Gateway runtime around the unmodified Adaptive-LoRa
// c95ee94 objects: Sx1262Hardware -> RadioDriver -> SecureLink + MulticlientLink
// (Gateway role) -> PayloadPort::Sink = StationSink -> storage owner -> Outbox.
#if defined(GATEWAY_STACK_ADAPTIVE)
#include "adaptive/runtime.h"
#include <Arduino.h>
#include <FS.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <esp_partition.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <esp_random.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <atomic>
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <new>
#include <optional>
#include "adaptive/heap_admission.h"
#include "adaptive/heap_trace.h"
#include "adaptive/pairing_assignments.h"
#include "adaptive/synced_file.h"
#include "adaptive/website.h"
#include "app/runtime.h"
#include "core/access_settings.h"
#include "airtime_ledger.h"
#include "core/bytes.h"
#include <esp_system.h>
#include <esp_attr.h>
#include "app/multiclient_link.h"
#include "app/nvs_config_store.h"
#include "app/payload_port.h"
#include "app/secure_link.h"
#include "common/radio/radio_driver.h"
#include "common/radio/sx1262_hardware.h"

static_assert(adaptive_lora::multiclient::kWireVersion == 7, "Adaptive-LoRa wire version must be 7");
static_assert(adaptive_lora::multiclient::kScheduleVersion == 4, "Adaptive-LoRa schedule version must be 4");
static_assert(adaptive_lora::kDefaultPayloadCeiling == fort::lora_app::PAYLOAD_CEILING,
              "The Gateway ceiling must equal the Client application ceiling");

namespace gw {
uint64_t mono() { return uint64_t(esp_timer_get_time()) / 1000; }
// Bounded engineering event log for /api/logs (same contract as the v1 build).
namespace {
SemaphoreHandle_t logMutex = nullptr;
constexpr uint32_t kLogLines = 32;
char logs[kLogLines][kLogLine]{};
uint32_t logTotal = 0;  // lines written since boot; line n is in logs[n % kLogLines]
} // namespace
void logEvent(const char *text) {
  if (!logMutex || xSemaphoreTake(logMutex, pdMS_TO_TICKS(5)) != pdTRUE) return;
  snprintf(logs[logTotal % kLogLines], sizeof(logs[0]), "%llu ms %s",
           (unsigned long long)(esp_timer_get_time() / 1000), text);
  ++logTotal;
  xSemaphoreGive(logMutex);
}
bool nextLogLine(uint32_t &position, char (&out)[kLogLine]) {
  if (!logMutex || xSemaphoreTake(logMutex, pdMS_TO_TICKS(50)) != pdTRUE) return false;
  if (logTotal > kLogLines && position < logTotal - kLogLines) position = logTotal - kLogLines;
  const bool found = position < logTotal;
  if (found) memcpy(out, logs[position++ % kLogLines], sizeof(out));
  xSemaphoreGive(logMutex);
  return found;
}

namespace adaptive {
HeapAdmission &heapAdmission() {
  static HeapAdmission admission;
  return admission;
}
namespace {
HeapTrace heapTrace;
void printHeapRow(HeapOp op, const HeapTrace::Row &row) {
  // -1: not measured. A minimum is measured for exchanges and logins.
  const auto measured = [](uint32_t bytes) { return bytes == HeapTrace::kUnmeasured ? -1L : long(bytes); };
  Serial.printf("[Heap] %s n=%lu before free=%lu main=%lu largest=%lu after free=%lu main=%lu largest=%lu "
                "min=%ld worst_min=%ld worst_largest=%ld\n",
                heapOpName(op), (unsigned long)row.count, (unsigned long)row.before.free,
                (unsigned long)row.before.main, (unsigned long)row.before.largest, (unsigned long)row.after.free,
                (unsigned long)row.after.main, (unsigned long)row.after.largest, measured(row.minimum),
                measured(row.worstMinimum), measured(row.worstLargest));
}
}  // namespace
HeapSample sampleHeap() {
  constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  HeapSample s;
  s.free = heap_caps_get_free_size(caps);
  s.main = heap_caps_get_free_size(MALLOC_CAP_RETENTION);  // Only the main RAM area has this capability.
  s.largest = heap_caps_get_largest_free_block(caps);
  return s;
}
void noteHeap(HeapOp op, const HeapSample &before, uint32_t minimum) {
  if (heapTrace.note(op, before, sampleHeap(), minimum)) printHeapRow(op, heapTrace.row(op));
}
HeapSpan::HeapSpan(HeapOp op) : op_(op), before_(sampleHeap()) {}
HeapSpan::~HeapSpan() { noteHeap(op_, before_, HeapTrace::kUnmeasured); }
void printHeapTrace() {
  const HeapSample now = sampleHeap();
  Serial.printf("[Heap] now free=%lu main=%lu largest=%lu min_since_boot=%lu turn=%s\n", (unsigned long)now.free,
                (unsigned long)now.main, (unsigned long)now.largest,
                (unsigned long)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                heapUserName(heapAdmission().owner()));
  for (size_t i = 0; i < size_t(HeapOp::Count); ++i)
    if (heapTrace.row(HeapOp(i)).count) printHeapRow(HeapOp(i), heapTrace.row(HeapOp(i)));
}
bool waitForTurn(HeapTurn &turn, uint32_t milliseconds) {
  const uint64_t end = mono() + milliseconds;
  while (!turn.enter()) {
    if (mono() >= end) return false;
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  return true;
}
namespace {
using namespace adaptive_lora;

constexpr uint32_t VIEW_PERIOD_MS = 500, RADIO_RETRY_MS = 30000;
constexpr UBaseType_t RADIO_PRIORITY = 5, STORAGE_PRIORITY = 2;
constexpr uint32_t RADIO_STACK = 12288, STORAGE_STACK = 8192;
constexpr char kLittleFsMount[] = "/littlefs";
constexpr char kOutboxPath[] = "/alora/outbox.bin", kCursorPath[] = "/alora/consumed",
               kCursorTemp[] = "/alora/consumed.tmp", kStatePath[] = "/alora/outbox.state", kCopyPath[] = "/alora/outbox.copy";

uint64_t nowUs() { return uint64_t(esp_timer_get_time()); }

// Counts resets since power-on so repeated restarts are visible on the dashboard.
RTC_NOINIT_ATTR uint32_t bootMagic;
RTC_NOINIT_ATTR uint32_t bootCounter;
const char *resetName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "POWER_ON";
    case ESP_RST_EXT: return "EXTERNAL_PIN";
    case ESP_RST_SW: return "SOFTWARE";
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_INT_WDT: return "INTERRUPT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT: return "OTHER_WDT";
    case ESP_RST_DEEPSLEEP: return "DEEP_SLEEP";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_SDIO: return "SDIO";
    case ESP_RST_USB: return "USB";
    case ESP_RST_JTAG: return "JTAG";
    default: return "UNKNOWN";
  }
}

// ------------------------------------------------------------ NVS adapter
// Keep a session high-water mark in default NVS as well as the upstream
// alora_nvs entry. Reflashing that partition can restore an older counter.
constexpr char kSessionBackupNamespace[] = "gw_session";
SemaphoreHandle_t sessionMutex = nullptr;

enum class SessionRead { MISSING, FOUND, ERROR };

SessionRead readSessionCopy(const char *partition, const char *name, uint32_t &value) {
  nvs_handle_t handle;
  esp_err_t e = nvs_open_from_partition(partition, name, NVS_READONLY, &handle);
  if (e == ESP_OK) {
    uint8_t bytes[4];
    size_t size = sizeof(bytes);
    e = nvs_get_blob(handle, kSessionKey, bytes, &size);
    nvs_close(handle);
    if (e == ESP_OK && size == sizeof(bytes)) {
      value = get32(bytes);
      return SessionRead::FOUND;
    }
  }
  return e == ESP_ERR_NVS_NOT_FOUND ? SessionRead::MISSING : SessionRead::ERROR;
}

SessionRead sessionFloor(uint32_t &floor) {
  uint32_t primary = 0, backup = 0;
  const auto a = readSessionCopy(kNvsPartition, kSessionNamespace, primary);
  const auto b = readSessionCopy(NVS_DEFAULT_PART_NAME, kSessionBackupNamespace, backup);
  floor = std::max(primary, backup);
  if (a == SessionRead::ERROR || b == SessionRead::ERROR) return SessionRead::ERROR;
  return a == SessionRead::FOUND || b == SessionRead::FOUND ? SessionRead::FOUND : SessionRead::MISSING;
}

bool writeSessionCopy(const char *partition, const char *name, uint32_t value) {
  nvs_handle_t handle;
  if (nvs_open_from_partition(partition, name, NVS_READWRITE, &handle) != ESP_OK) return false;
  uint8_t bytes[4];
  put32(bytes, value);
  const bool saved = nvs_set_blob(handle, kSessionKey, bytes, sizeof(bytes)) == ESP_OK &&
      nvs_commit(handle) == ESP_OK;
  nvs_close(handle);
  uint32_t back = 0;
  return saved && readSessionCopy(partition, name, back) == SessionRead::FOUND && back == value;
}

bool advanceSessionFloor(uint32_t value, bool imported) {
  xSemaphoreTake(sessionMutex, portMAX_DELAY);
  uint32_t floor = 0;
  const auto status = sessionFloor(floor);
  const bool ok = status != SessionRead::ERROR &&
      (value <= floor ? imported :
       writeSessionCopy(NVS_DEFAULT_PART_NAME, kSessionBackupNamespace, value) &&
       writeSessionCopy(kNvsPartition, kSessionNamespace, value));
  xSemaphoreGive(sessionMutex);
  return ok;
}

class NvsStorage final : public ConfigStorage {
 public:
  bool begin(const char *name, bool readOnly) override {
    session_ = !strcmp(name, kSessionNamespace);
    if (!session_) return prefs_.begin(name, readOnly, kNvsPartition);
    if (readOnly) {
      xSemaphoreTake(sessionMutex, portMAX_DELAY);
      sessionRead_ = sessionFloor(sessionValue_);
      xSemaphoreGive(sessionMutex);
    }
    return true;
  }
  size_t getBytesLength(const char *key) override {
    if (session_) {
      // SecureLink interprets a nonzero length other than four as unreadable.
      if (sessionRead_ == SessionRead::ERROR) return 1;
      return sessionRead_ == SessionRead::FOUND ? 4 : 0;
    }
    return prefs_.isKey(key) ? prefs_.getBytesLength(key) : 0;
  }
  size_t getBytes(const char *key, void *bytes, size_t capacity) override {
    if (session_) {
      if (capacity < 4 || sessionRead_ != SessionRead::FOUND) return 0;
      put32(static_cast<uint8_t *>(bytes), sessionValue_);
      return 4;
    }
    const size_t size = prefs_.isKey(key) ? prefs_.getBytes(key, bytes, capacity) : 0;
    if (size >= identity.size() && !strcmp(key, kCredentialKey))
      memcpy(identity.data(), bytes, identity.size());
    return size;
  }
  size_t putBytes(const char *key, const void *bytes, size_t size) override {
    if (session_)
      return size == 4 && advanceSessionFloor(get32(static_cast<const uint8_t *>(bytes)), false) ? size : 0;
    return prefs_.putBytes(key, bytes, size);
  }
  void end() override {
    if (!session_) prefs_.end();
    session_ = false;
  }
  std::array<uint8_t, kRecordPrefix> identity{};

 private:
  Preferences prefs_;
  bool session_ = false;
  SessionRead sessionRead_ = SessionRead::MISSING;
  uint32_t sessionValue_ = 0;
};

airtime_ledger::Restore loadAirtimeRecord(airtime_ledger::Record &record) {
  using airtime_ledger::Restore;
  nvs_handle_t handle;
  esp_err_t result = nvs_open_from_partition(kNvsPartition, airtime_ledger::kNamespace, NVS_READONLY, &handle);
  if (result == ESP_OK) {
    size_t size = record.bytes.size();
    result = nvs_get_blob(handle, airtime_ledger::kKey, record.bytes.data(), &size);
    nvs_close(handle);
    if (result == ESP_OK && size == record.bytes.size()) return Restore::RESTORED;
  }
  return result == ESP_ERR_NVS_NOT_FOUND ? Restore::MISSING : Restore::UNREADABLE;
}

bool storeAirtimeRecord(const airtime_ledger::Record &record) {
  nvs_handle_t handle;
  if (nvs_open_from_partition(kNvsPartition, airtime_ledger::kNamespace, NVS_READWRITE, &handle) != ESP_OK) return false;
  airtime_ledger::Record readback;
  size_t size = readback.bytes.size();
  const bool ok = nvs_set_blob(handle, airtime_ledger::kKey, record.bytes.data(), record.bytes.size()) == ESP_OK &&
      nvs_commit(handle) == ESP_OK &&
      nvs_get_blob(handle, airtime_ledger::kKey, readback.bytes.data(), &size) == ESP_OK &&
      size == readback.bytes.size() && readback.bytes == record.bytes;
  nvs_close(handle);
  return ok;
}

// --------------------------------------------------------- LittleFS adapter
bool commitFile(FILE *file) { return fsync(fileno(file)) == 0; }
KeptFiles outboxFiles{commitFile};  // Storage task only, except suspect().

class FsOutboxFile final : public OutboxFile {
 public:
  FileStatus open(size_t &size) override {
    outboxFiles.ring.close();
    size_t ignored = 0;  // a copy that a power loss interrupted
    if (probe(kCopyPath, ignored) == FileStatus::Present) outboxFiles.changed(LittleFS.remove(kCopyPath));
    const FileStatus status = probe(kOutboxPath, size);
    if (status != FileStatus::Present) return status;
    return ringOpen() ? FileStatus::Present : FileStatus::Error;
  }
  FileStatus removeUnused() override {
    outboxFiles.ring.close();
    const FileStatus other = metadata();
    if (other != FileStatus::Missing) return other;
    return outboxFiles.changed(LittleFS.remove(kOutboxPath)) ? FileStatus::Missing : FileStatus::Error;
  }
  bool create(size_t bytes) override { return outboxFiles.changed(createRing(bytes)); }
  bool read(size_t offset, uint8_t *bytes, size_t length) override {
    return ringOpen() && outboxFiles.ring.read(offset, bytes, length);
  }
  bool write(size_t offset, const uint8_t *bytes, size_t length) override {
    return outboxFiles.changed(ringOpen() && outboxFiles.ring.write(offset, bytes, length));
  }
  FileStatus readCursor(uint32_t &value) override {
    return readSequence(kCursorPath, value);
  }
  bool writeCursor(uint32_t value) override {
    return outboxFiles.changed(writeSequence(kCursorPath, kCursorTemp, value));
  }
  FileStatus readLast(uint32_t &value) override {
    return readSequence("/alora/last", value);
  }
  bool writeLast(uint32_t value) override {
    return outboxFiles.changed(writeSequence("/alora/last", "/alora/last.tmp", value));
  }
  bool readState(size_t index, uint8_t *bytes, size_t length) override {
    const size_t offset = index * length;
    const FileStatus status = stateOpen();
    if (status == FileStatus::Error) return false;
    if (status == FileStatus::Missing || offset >= outboxFiles.state.size()) { memset(bytes, 0, length); return true; }
    return outboxFiles.state.read(offset, bytes, length);
  }
  bool writeState(size_t index, const uint8_t *bytes, size_t length) override {
    return outboxFiles.changed(writeRow(index * length, bytes, length));
  }
  bool renew(const uint8_t *slots, const uint8_t *rows) override {
    // An open handle of a replaced file would store nothing.
    outboxFiles.suspect();
    outboxFiles.refresh();
    return outboxFiles.changed(replaceByCopy(kOutboxPath, kSlotBytes, slots) &&
                               replaceByCopy(kStatePath, kOutboxStateBytes, rows));
  }

 private:
  static bool ringOpen() {
    outboxFiles.refresh();
    return outboxFiles.ring || outboxFiles.changed(openFile(outboxFiles.ring, kOutboxPath, "r+"));
  }
  static FileStatus stateOpen() {
    outboxFiles.refresh();
    if (outboxFiles.state) return FileStatus::Present;
    size_t size = 0;
    const FileStatus status = probe(kStatePath, size);
    if (status != FileStatus::Present) return status;
    return outboxFiles.changed(openFile(outboxFiles.state, kStatePath, "r+")) ? FileStatus::Present : FileStatus::Error;
  }
  static bool writeRow(size_t offset, const uint8_t *bytes, size_t length) {
    FileStatus status = stateOpen();
    if (status == FileStatus::Missing) {
      const int fd = exclusiveCreate(kStatePath);
      if (fd < 0 || ::close(fd) != 0) return false;
      status = stateOpen();
    }
    return status == FileStatus::Present && outboxFiles.state.write(offset, bytes, length);
  }
  struct Descriptor {
    explicit Descriptor(const char *path, int flags) {
      char absolute[64];
      if (absolutePath(path, absolute)) fd = ::open(absolute, flags, 0600);
    }
    ~Descriptor() { close(); }
    bool close() {
      const bool ok = fd >= 0 && ::close(fd) == 0;
      fd = -1;
      return ok;
    }
    bool read(size_t offset, uint8_t *bytes, size_t length) const {
      if (offset % 4096 == 0) vTaskDelay(1);
      return ::lseek(fd, off_t(offset), SEEK_SET) == off_t(offset) && ::read(fd, bytes, length) == ssize_t(length);
    }
    int fd = -1;
  };
  static bool replaceByCopy(const char *path, size_t unit, const uint8_t *needed) {
    size_t size = 0, copied = 0;
    const FileStatus status = probe(path, size);
    // Only the state file can be missing. A missing ring is a loss, not a copy.
    if (status != FileStatus::Present) return status == FileStatus::Missing && path == kStatePath;
    Descriptor from(path, O_RDONLY);
    if (from.fd < 0) return false;
    const auto read = [&](size_t at, uint8_t *bytes, size_t n) { return from.read(at, bytes, n); };
    // First without writing, so a needed unit that is unreadable costs no flash wear.
    if (!copyUnits(size, unit, needed, read, [](size_t, const uint8_t *, size_t) { return true; })) return false;
    Descriptor to(kCopyPath, O_WRONLY | O_CREAT | O_TRUNC);
    bool ok = to.fd >= 0 && copyUnits(size, unit, needed, read, [&](size_t, const uint8_t *bytes, size_t n) {
      return ::write(to.fd, bytes, n) == ssize_t(n);
    }) && fsync(to.fd) == 0;
    ok = to.close() && ok && probe(kCopyPath, copied) == FileStatus::Present && copied == size;
    if (ok) {
      const Descriptor check(kCopyPath, O_RDONLY);
      ok = check.fd >= 0 && copyUnits(size, unit, needed, read, [&](size_t at, const uint8_t *bytes, size_t n) {
        uint8_t back[64];
        return check.read(at, back, n) && !memcmp(bytes, back, n);
      });
    }
    from.close();
    ok = ok && LittleFS.rename(kCopyPath, path);
    if (!ok) LittleFS.remove(kCopyPath);
    return ok;
  }
  static bool createRing(size_t bytes) {
    if (metadata() != FileStatus::Missing) return false;
    LittleFS.mkdir("/alora");
    const int fd = exclusiveCreate(kOutboxPath);
    if (fd < 0) return false;
    uint8_t zero[256]{};
    size_t written = 0;
    while (written < bytes) {
      const size_t n = std::min(sizeof(zero), bytes - written);
      if (::write(fd, zero, n) != ssize_t(n)) break;
      written += n;
    }
    return ::close(fd) == 0 && written == bytes;
  }
  static bool openFile(SyncedFile &file, const char *path, const char *mode) {
    char absolute[64];
    return absolutePath(path, absolute) && file.open(absolute, mode);
  }
  static FileStatus metadata() {
    size_t ignored = 0;
    for (const char *path : {kCursorPath, kCursorTemp, "/alora/last", "/alora/last.tmp", kStatePath}) {
      const FileStatus status = probe(path, ignored);
      if (status != FileStatus::Missing) return status;
    }
    return FileStatus::Missing;
  }
  static bool absolutePath(const char *path, char (&absolute)[64]) {
    strlcpy(absolute, kLittleFsMount, sizeof(absolute));
    return strlcat(absolute, path, sizeof(absolute)) < sizeof(absolute);
  }

  static int exclusiveCreate(const char *path) {
    char absolute[64];
    return absolutePath(path, absolute) ? ::open(absolute, O_WRONLY | O_CREAT | O_EXCL, 0600) : -1;
  }

  static FileStatus probe(const char *path, size_t &size) {
    char absolute[64];
    if (!absolutePath(path, absolute)) return FileStatus::Error;
    struct stat info{};
    if (::stat(absolute, &info) != 0) return errno == ENOENT ? FileStatus::Missing : FileStatus::Error;
    if (!S_ISREG(info.st_mode) || info.st_size < 0) return FileStatus::Error;
    size = size_t(info.st_size);
    return FileStatus::Present;
  }

  static FileStatus readSequence(const char *path, uint32_t &value) {
    value = 0;
    size_t size = 0;
    const FileStatus status = probe(path, size);
    if (status != FileStatus::Present) return status;
    if (size != 8) return FileStatus::Error;
    File f = LittleFS.open(path, "r");
    uint8_t b[8];
    const bool ok = f && f.read(b, sizeof(b)) == sizeof(b) && get32(b + 4) == crc32(b, 4);
    f.close();
    if (ok) value = get32(b);
    return ok ? FileStatus::Present : FileStatus::Error;
  }
  static bool writeSequence(const char *path, const char *temp, uint32_t value) {
    uint8_t b[8];
    put32(b, value);
    put32(b + 4, crc32(b, 4));
    // Only a committed file may replace the last good one.
    SyncedFile f(commitFile);
    const bool ok = openFile(f, temp, "w") && f.write(0, b, sizeof(b));
    f.close();
    return ok && LittleFS.rename(temp, path);
  }
};

// ----------------------------------------------------------------- shared
enum class JobType : uint8_t { WRITE, PROVISION, CONSUME, READ, CREATE, PAIRING, ACCESS, WEBSITE_WAKE };
struct PairingJob {
  PairingSettings settings;
  bool confirmed = false;
  PairingAction action = PairingAction::INVENTORY;
  uint16_t position = 0;
  uint32_t generation = 0;
  uint64_t deadline = 0;
  char label[PairingAssignments::kLabel]{};
  char websiteDevice[65]{};
};
struct StorageJob {
  JobType type = JobType::WRITE;
  uint32_t id = 0, value = 0;
  PendingWrite write{};
  PairingJob *pairing = nullptr;
  access::Settings *access = nullptr;  // Heap copy, owned by the storage task.
};
struct Completion {
  uint64_t key = 0;
  Admit result = Admit::IO_ERROR;
};

QueueHandle_t storageQ = nullptr, completionQ = nullptr, pageQ = nullptr, pairingQ = nullptr;
SemaphoreHandle_t indexMutex = nullptr, viewMutex = nullptr, provisionMutex = nullptr;
std::atomic<bool> started{false};
std::atomic<bool> outboxReady{false};
std::atomic<uint32_t> nextCommand{1};
constexpr uint64_t kOnlineWindowUs = 300000000ULL;
std::atomic<uint32_t> waiverRequest{0};  // Command id; the radio worker owns the ledger.

Outbox outbox;                 // Storage owner mutates; radio worker looks up under indexMutex.
StationSink sink;              // Radio worker only.
// Both tables are allocated once, sized to the provisioned registry, after the
// credentials load: a 2-Client network reserves 2 entries, not 128.
ClientState *clientTable = nullptr;     // Radio worker only (StationSink storage).
ClientState *published = nullptr;       // Copies for HTTP, under viewMutex.
uint16_t publishedCount = 0;            // Under viewMutex.
GatewayStatus view;            // Under viewMutex.
RecordPage recordPage;         // Written by the storage task, see PageTickets.
PageTickets pageTickets;       // Web server task only.
StorageStatus storageView;     // Under viewMutex.
CommandResult result;          // Under viewMutex.
char *provisionCsv = nullptr;  // Heap, only while a provisioning command is pending.
size_t provisionSize = 0;
bool provisionBusy = false;    // Under provisionMutex.

void lockIndex(void *) { xSemaphoreTake(indexMutex, portMAX_DELAY); }
void unlockIndex(void *) { xSemaphoreGive(indexMutex); }

bool lookupHook(uint64_t key, uint32_t crc, uint32_t generation, uint32_t tag, bool reported, Lookup &out) {
  if (!outboxReady.load()) {
    out = Lookup::OFFLINE;
    return true;
  }
  if (xSemaphoreTake(indexMutex, 0) != pdTRUE) return false;
  const uint16_t node = uint16_t(key >> 48);
  out = reported || !website::nodeId(node) || website::knownFingerprint(node, generation, tag) ?
      outbox.lookup(key, crc, tag) : Lookup::NONE;
  xSemaphoreGive(indexMutex);
  return true;
}
bool enqueueHook(void *, const PendingWrite &w) {
  StorageJob job;
  job.type = JobType::WRITE;
  job.write = w;
  return storageQ && xQueueSend(storageQ, &job, 0) == pdTRUE;
}

void setResult(uint32_t id, bool ok, const char *message) {
  if (xSemaphoreTake(viewMutex, pdMS_TO_TICKS(100)) != pdTRUE) return;
  result.id = id; result.done = true; result.ok = ok;
  snprintf(result.message, sizeof(result.message), "%s", message ? message : "");
  xSemaphoreGive(viewMutex);
}

// Same contract as the Client adapter: Wi-Fi is running, so esp_fill_random
// draws from the hardware RNG with RF noise; a stuck output is rejected.
int entropy(void *, unsigned char *bytes, size_t size) {
  esp_fill_random(bytes, size);
  for (size_t i = 1; i < size; ++i)
    if (bytes[i] != bytes[0]) return 0;
  return -1;
}

class PairingRandom {
 public:
  PairingRandom() { mbedtls_ctr_drbg_init(&ctx); }
  ~PairingRandom() { mbedtls_ctr_drbg_free(&ctx); }
  bool seed() {
    static const unsigned char purpose[] = "Gateway pairing";
    return mbedtls_ctr_drbg_seed(&ctx, checkedEntropy, nullptr, purpose, sizeof(purpose) - 1) == 0;
  }
  mbedtls_ctr_drbg_context ctx;
 private:
  static int checkedEntropy(void *, unsigned char *bytes, size_t size) {
    return entropy(nullptr, bytes, size) || !secure::entropyHealthy(bytes, size) ?
        MBEDTLS_ERR_CTR_DRBG_ENTROPY_SOURCE_FAILED : 0;
  }
};

// -------------------------------------------------------------- storage
bool partitionErased(const esp_partition_t *p) {
  uint8_t block[512];
  for (size_t offset = 0; offset < p->size; offset += sizeof(block)) {
    if (offset % 65536 == 0) vTaskDelay(1);  // Let IDLE0 feed the task watchdog during a long scan.
    if (esp_partition_read(p, offset, block, sizeof(block)) != ESP_OK) return false;
    for (uint8_t b : block) if (b != 0xFF) return false;
  }
  return true;
}

void publishStorage(StorageStatus &s) {
  s.online = outbox.online();
  s.capacity = outbox.capacity(); s.stored = outbox.stored(); s.unconsumed = outbox.unconsumed();
  s.lastSequence = outbox.lastSequence(); s.consumed = outbox.consumed(); s.corrupt = outbox.corrupt();
  s.ioErrors = outbox.ioErrors();
  s.stackMin = uxTaskGetStackHighWaterMark(nullptr);
  if (s.mounted) { s.fsUsed = LittleFS.usedBytes(); s.fsTotal = LittleFS.totalBytes(); }
  if (xSemaphoreTake(viewMutex, pdMS_TO_TICKS(50)) == pdTRUE) { storageView = s; xSemaphoreGive(viewMutex); }
}

// The dedicated alora_nvs partition must hold a readable NVS layout. On a board
// that previously ran other firmware, these 20 KiB contain foreign bytes and
// nvs_flash_init_partition fails, so neither credentials nor the session
// number could ever be stored. Such a partition holds nothing this firmware
// can read; the operator's explicit provisioning command re-initializes it.
// A readable partition (and its Gateway session number) is never erased.
const char *prepareNvs() {
  esp_err_t e = nvs_flash_init_partition(kNvsPartition);
  if (e == ESP_OK) return nullptr;
  if (e != ESP_ERR_NVS_NO_FREE_PAGES && e != ESP_ERR_NVS_NEW_VERSION_FOUND) return "alora_nvs_init_failed";
  logEvent("alora_nvs held no readable NVS layout; re-initialized for provisioning");
  if (nvs_flash_erase_partition(kNvsPartition) != ESP_OK) return "alora_nvs_erase_failed";
  return nvs_flash_init_partition(kNvsPartition) == ESP_OK ? nullptr : "alora_nvs_init_failed";
}

const char *checkBundle(const GatewayBundle &bundle) {
  // SecureLink's destructor frees the mbedTLS key. Zero the backing storage
  // too, including pair keys and a scalar from any failed validation.
  auto memory = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[sizeof(SecureLink)]);
  if (!memory) return "provisioning_out_of_memory";
  SecretGuard guard{memory.get(), sizeof(SecureLink)};
  auto *check = new (memory.get()) SecureLink;
  BundleStorage copy(bundle);
  const char *error = check->load(copy, bundle.config, entropy);
  check->~SecureLink();
  return error;
}

const char *saveBundle(const GatewayBundle &bundle) {
  if (const char *error = prepareNvs()) return error;
  auto verify = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[bundle.recordSize]);
  if (!verify) return "provisioning_out_of_memory";
  SecretGuard guard{verify.get(), bundle.recordSize};
  // Preserve the floor even if a reboot interrupts the credential writes.
  if (bundle.hasFloor && !advanceSessionFloor(bundle.floor, true)) return "session_floor_write_or_readback_failed";
  const auto save = [&](const char *name, const char *key, const uint8_t *bytes, size_t size) {
    Preferences p;
    return p.begin(name, false, kNvsPartition) && p.putBytes(key, bytes, size) == size &&
        p.getBytes(key, verify.get(), bundle.recordSize) == size && !memcmp(verify.get(), bytes, size);
  };
  return save(kConfigNamespace, kConfigKey, bundle.device, sizeof(bundle.device)) &&
      save(kCredentialNamespace, kCredentialKey, bundle.record, bundle.recordSize) ?
      nullptr : "nvs_write_or_readback_failed";
}

void markRebootRequired() {
  if (xSemaphoreTake(viewMutex, portMAX_DELAY) == pdTRUE) { view.rebootRequired = true; xSemaphoreGive(viewMutex); }
  logEvent("Gateway credentials verified and saved; reboot to activate");
}

void provisionJob(uint32_t id) {
  auto bundle = std::unique_ptr<GatewayBundle>(new (std::nothrow) GatewayBundle);
  const char *error = "provisioning_out_of_memory";
  xSemaphoreTake(provisionMutex, portMAX_DELAY);
  if (bundle) error = provisionCsv ? parseGatewayCsv(provisionCsv, provisionSize, *bundle) : "provisioning_missing";
  if (provisionCsv) { wipe(provisionCsv, provisionSize); free(provisionCsv); provisionCsv = nullptr; }
  provisionSize = 0;
  provisionBusy = false;
  xSemaphoreGive(provisionMutex);
  if (bundle) {
    SecretGuard guard{bundle.get(), sizeof(*bundle)};
    if (!error) error = checkBundle(*bundle);
    if (!error) error = saveBundle(*bundle);
  }
  if (!error) markRebootRequired();
  setResult(id, !error, error ? error : "Gateway credentials verified and saved. Reboot to activate.");
}

constexpr char kPairingNamespace[] = "gw_pairing", kAssignmentsKey[] = "positions";
constexpr const char *kEnrollmentKeys[] = {"enrolled0", "enrolled1"};

const char *verifyReplacement(bool confirmed) {
  // Check on the owner, including provisioned credentials awaiting reboot.
  const esp_err_t init = nvs_flash_init_partition(kNvsPartition);
  if (init == ESP_ERR_NVS_NO_FREE_PAGES || init == ESP_ERR_NVS_NEW_VERSION_FOUND)
    return replacementError(true, confirmed);
  if (init != ESP_OK) return "alora_nvs_init_failed";
  nvs_handle_t handle;
  esp_err_t result = nvs_open_from_partition(kNvsPartition, kCredentialNamespace, NVS_READONLY, &handle);
  if (result == ESP_ERR_NVS_NOT_FOUND) return nullptr;
  if (result != ESP_OK) return "alora_nvs_read_failed";
  size_t bytes = 0;
  result = nvs_get_blob(handle, kCredentialKey, nullptr, &bytes);
  nvs_close(handle);
  return replacementError(result != ESP_ERR_NVS_NOT_FOUND, confirmed);
}

bool readBundle(GatewayBundle &b) {
  NvsStorage storage;
  if (!storage.begin(kConfigNamespace, true)) return false;
  const size_t n = storage.getBytes(kConfigKey, b.device, sizeof(b.device));
  storage.end();
  if (n != sizeof(b.device) || !storage.begin(kCredentialNamespace, true)) return false;
  b.recordSize = storage.getBytes(kCredentialKey, b.record, sizeof(b.record));
  storage.end();
  return !validateGatewayBundle(b);
}

bool enrolled(Preferences &p, const char *key, const GatewayBundle &bundle) {
  PairingEnrollment marker;
  return p.isKey(key) && p.getBytes(key, marker.bytes, sizeof(marker.bytes)) == sizeof(marker.bytes) &&
      marker.matches(bundle);
}

const char *stageEnrollment(const GatewayBundle &bundle) {
  if (const char *error = prepareNvs()) return error;
  unsigned slot = 0;
  {
    auto current = std::unique_ptr<GatewayBundle>(new (std::nothrow) GatewayBundle);
    if (!current) return "pairing_out_of_memory";
    SecretGuard guard{current.get(), sizeof(*current)};
    Preferences p;
    if (readBundle(*current) && p.begin(kPairingNamespace, true, kNvsPartition) &&
        enrolled(p, kEnrollmentKeys[0], *current)) slot = 1;
  }
  // Preserve the active enrollment until the new AL08 record is committed.
  PairingEnrollment marker;
  marker.start(bundle);
  Preferences p;
  const char *key = kEnrollmentKeys[slot];
  const bool ok = p.begin(kPairingNamespace, false, kNvsPartition) &&
      p.putBytes(key, marker.bytes, sizeof(marker.bytes)) == sizeof(marker.bytes) && enrolled(p, key, bundle);
  return ok ? nullptr : "pairing_enrollment_write_or_readback_failed";
}

const char *saveAssignments(PairingAssignments &table) {
  const size_t length = table.size();
  auto verify = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[length]);
  if (!verify) return "pairing_out_of_memory";
  table.seal();
  Preferences p;
  const bool ok = p.begin(kPairingNamespace, false, kNvsPartition) &&
      p.putBytes(kAssignmentsKey, table.bytes, length) == length &&
      p.getBytes(kAssignmentsKey, verify.get(), length) == length &&
      !memcmp(verify.get(), table.bytes, length);
  return ok ? nullptr : "pairing_write_or_readback_failed";
}

const char *createNetworkJob(const PairingJob &job, StorageStatus &s) {
  if (const char *error = verifyReplacement(job.confirmed)) return error;
  auto bundle = std::unique_ptr<GatewayBundle>(new (std::nothrow) GatewayBundle);
  if (!bundle) return "pairing_out_of_memory";
  SecretGuard bundleGuard{bundle.get(), sizeof(*bundle)};
  {
    PairingRandom random;
    const uint64_t start = nowUs();
    s.pairingHeapBefore = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    website::HeapLowWater heap;
    heap.start();
    const char *error = random.seed() ?
        generateGateway(job.settings, mbedtls_ctr_drbg_random, &random.ctx, *bundle) : "pairing_entropy_failed";
    if (!error) error = validateGatewayBundle(*bundle);
    if (!error) error = checkBundle(*bundle);
    s.pairingStackMin = uxTaskGetStackHighWaterMark(nullptr);
    const uint32_t minimum = heap.finish();
    s.pairingHeapMin = minimum == website::kHeapUnmeasured ? 0 : minimum;
    s.pairingKeygenMs = uint32_t((nowUs() - start + 999) / 1000);
    if (error) return error;
  }
  if (const char *error = stageEnrollment(*bundle)) return error;
  if (const char *error = saveBundle(*bundle)) return error;
  markRebootRequired();
  website::refresh();
  return nullptr;
}

const char *pairingJob(const PairingJob &job, PairingReply &reply) {
  if (job.action == PairingAction::INVENTORY) reply.replacement = verifyReplacement(false) != nullptr;
  auto bundle = std::unique_ptr<GatewayBundle>(new (std::nothrow) GatewayBundle);
  auto table = std::unique_ptr<PairingAssignments>(new (std::nothrow) PairingAssignments);
  if (!bundle || !table) return "pairing_out_of_memory";
  SecretGuard guard{bundle.get(), sizeof(*bundle)};
  Preferences p;
  if (!readBundle(*bundle) || !p.begin(kPairingNamespace, true, kNvsPartition) ||
      (!enrolled(p, kEnrollmentKeys[0], *bundle) && !enrolled(p, kEnrollmentKeys[1], *bundle))) {
    return job.action == PairingAction::INVENTORY ? nullptr : "pairing_network_required";
  }
  const bool present = p.isKey(kAssignmentsKey);
  const size_t size = present ? p.getBytes(kAssignmentsKey, table->bytes, sizeof(table->bytes)) : 0;
  p.end();
  if (present && !table->valid(size)) return "pairing_inventory_corrupt";
  if (!present || !table->matches(*bundle)) table->start(*bundle);
  if (job.action == PairingAction::INVENTORY) {
    reply.inventory = std::move(table);
    return nullptr;
  }
  if (job.generation != table->generationTag()) return "pairing_network_changed";
  uint16_t pos = job.position;
  const uint16_t node = uint16_t(kWizardGateway + 1 + pos);
  reply.position = pos;
  if (job.action == PairingAction::ADD) {
    // A retry after a lost HTTP reply must not consume another position.
    // A second operator with stale inventory has to refresh before adding.
    if (pos >= table->capacity()) return "pairing_capacity_full";
    if (table->assigned(pos)) {
      if (strcmp(table->label(pos), job.label)) return "pairing_position_changed";
    } else {
      if (pos != table->nextFree()) return "pairing_position_changed";
      table->add(job.label);
      if (const char *error = saveAssignments(*table)) return error;
      website::refresh();
    }
  } else if (pos >= table->capacity() || (!table->assigned(pos) && job.action != PairingAction::UNASSIGN)) {
    return "pairing_position_unassigned";
  }
  if (job.action == PairingAction::UNASSIGN) {
    // Ask before anything changes: a card that is overlooked stays bound.
    if (node <= website::kLastNode && !website::bindingKnown(node, job.generation)) return "website_binding_not_known";
    if (table->assigned(pos)) {
      table->unassign(pos);
      if (const char *error = saveAssignments(*table)) return error;
    }
    if (node <= website::kLastNode)
      if (const char *error = website::unassign(node, job.generation)) return error;
    website::refresh();
  }
  if ((job.action == PairingAction::ADD && job.websiteDevice[0]) || job.action == PairingAction::BIND) {
    if (!website::saveIntent(node, job.generation, job.websiteDevice)) return "website_bind_intent_write_failed";
  }
  if (job.action == PairingAction::DOWNLOAD || job.action == PairingAction::WEBSITE_FILE) {
    PairingRandom random;
    if (!random.seed()) return "pairing_entropy_failed";
    if (const char *error = clientCsv(*bundle, pos, mbedtls_ctr_drbg_random, &random.ctx, reply.csv, reply.csvSize))
      return error;
    if (job.action == PairingAction::WEBSITE_FILE) return nullptr;
    const uint32_t utc = website::trustedUtc();
    table->downloaded(pos, utc,
                      uint32_t(nowUs() / 1000000), bootCounter);
  }
  return job.action == PairingAction::DOWNLOAD ? saveAssignments(*table) : nullptr;
}

const char *websiteFile(uint16_t node, uint32_t generation, PairingReply &reply) {
  PairingJob job;
  job.action = PairingAction::WEBSITE_FILE;
  job.position = node - (kWizardGateway + 1);
  job.generation = generation;
  return pairingJob(job, reply);
}

constexpr uint64_t kOutboxRetryUs = 60 * 1000000ull;

void storageTask(void *) {
  StorageStatus s;
  static FsOutboxFile file;
  s.mounted = LittleFS.begin(false, kLittleFsMount, 6, "archives");
  if (!s.mounted) {
    // Only an entirely erased partition is formatted: it holds no data.
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "archives");
    if (p && partitionErased(p) && LittleFS.format()) s.mounted = LittleFS.begin(false, kLittleFsMount, 6, "archives");
  }
  outbox.setGuard(lockIndex, unlockIndex, nullptr);
  bool again = false;
  const auto openOutbox = [&] {
    const char *error = s.mounted ? outbox.begin(file) : "littlefs_mount_failed";
    snprintf(s.error, sizeof(s.error), "%s", error ? error : "");
    again = error && (!s.mounted || Outbox::retryable(error));
    outboxReady.store(outbox.online());  // The radio task reads the index only from here on.
  };
  openOutbox();
  website::storageInit();
  uint64_t retryAt = nowUs() + kOutboxRetryUs;
  ReadOut readOut;
  logEvent(outbox.online() ? "Durable outbox online" : "Durable outbox offline; durable records are refused");
  publishStorage(s);
  for (;;) {
    StorageJob job;
    if (xQueueReceive(storageQ, &job, pdMS_TO_TICKS(200)) == pdTRUE) {
      switch (job.type) {
        case JobType::WRITE: {
          const uint64_t t0 = nowUs();
          Completion c;
          c.key = job.write.key;
          c.result = website::tagAdmission(outbox, job.write.record, job.write.reportsIdentity) ?
              outbox.admit(job.write.record) : Admit::IO_ERROR;
          if (c.result == Admit::NOT_ADMITTED) website::noteQuota(job.write.record.client);
          const uint32_t took = uint32_t(nowUs() - t0);
          s.worstWriteUs = std::max(s.worstWriteUs, took);
          ++s.writes;
          if (c.result != Admit::STORED && c.result != Admit::ALREADY) ++s.writeFailures;
          // The radio worker drains every loop; it never blocks on this queue.
          xQueueSend(completionQ, &c, pdMS_TO_TICKS(100));
          break;
        }
        case JobType::WEBSITE_WAKE: break;
        // The sender took the heap turn for these jobs; it ends with the job.
        case JobType::PROVISION:
          provisionJob(job.id);
          heapAdmission().leave(HeapUser::Provisioning);
          break;
        case JobType::CREATE: {
          std::unique_ptr<PairingJob> request(job.pairing);
          const char *error = createNetworkJob(*request, s);
          heapAdmission().leave(HeapUser::Pairing);
          setResult(job.id, !error, error ? error : "Network saved. Reboot to activate.");
          break;
        }
        case JobType::PAIRING: {
          std::unique_ptr<PairingJob> request(job.pairing);
          if (mono() >= request->deadline) {
            Serial.println("[Pairing] request expired in the storage queue");
            heapAdmission().leave(HeapUser::Pairing);
            break;
          }
          const uint64_t pairingStart = mono();
          const HeapSample heapBefore = sampleHeap();
          auto *reply = new (std::nothrow) PairingReply;
          if (reply) {
            reply->id = job.id;
            reply->error = pairingJob(*request, *reply);
          }
          heapAdmission().leave(HeapUser::Pairing);
          noteHeap(HeapOp::Pairing, heapBefore, HeapTrace::kUnmeasured);
          if (!reply) break;
          if (request->action != PairingAction::INVENTORY)
            Serial.printf("[Pairing] action=%u position=%u took=%lu ms result=%s\n", unsigned(request->action),
                          unsigned(request->position), (unsigned long)(mono() - pairingStart),
                          reply->error ? reply->error : "ok");
          xSemaphoreTake(provisionMutex, portMAX_DELAY);
          const bool sent = mono() < request->deadline && xQueueSend(pairingQ, &reply, 0) == pdTRUE;
          xSemaphoreGive(provisionMutex);
          if (!sent) delete reply;
          break;
        }
        case JobType::ACCESS: {
          // Persistent Wi-Fi password and access code (default NVS partition).
          std::unique_ptr<access::Settings> request(job.access);
          uint8_t record[access::kRecordMax], back[access::kRecordMax];
          const size_t n = access::encode(*request, record);
          Preferences p;
          const bool ok = n && p.begin(access::kNamespace, false) && p.putBytes(access::kKey, record, n) == n &&
                          p.getBytes(access::kKey, back, sizeof(back)) == n && !memcmp(record, back, n);
          p.end();
          wipe(record, sizeof(record));
          wipe(back, sizeof(back));
          wipe(request.get(), sizeof(*request));
          if (ok) {
            if (xSemaphoreTake(viewMutex, portMAX_DELAY) == pdTRUE) { view.rebootRequired = true; xSemaphoreGive(viewMutex); }
            logEvent("Gateway Wi-Fi password and access code saved; reboot to apply");
          }
          setResult(job.id, ok, ok ? "Wi-Fi password and access code saved. Reboot to apply."
                                   : "access_write_or_readback_failed");
          break;
        }
        case JobType::CONSUME: {
          if (website::ownsOutbox()) {
            setResult(job.id, false, "website_manages_outbox");
            break;
          }
          if (!readOut.covers(job.value)) {
            setResult(job.id, false, "release_passes_unread_record_reload_page_and_download_again");
            break;
          }
          const bool ok = outbox.consume(job.value);
          setResult(job.id, ok, ok ? "Exported records released for reuse" : "consume_failed_or_beyond_last");
          break;
        }
        case JobType::READ: {
          NetworkStatus gateway;
          const uint32_t generation = status(gateway) ? gateway.generationTag : 0;
          readRecordPage(outbox, job.value, recordPage, readOut, [&](RecordPage &page, size_t pos) {
            page.quarantineReasons[pos] = website::archiveQuarantineReason(outbox, page.records[pos], generation,
                                                                           page.identityTags[pos]);
          });
          xQueueOverwrite(pageQ, &job.id);
          break;
        }
      }
    }
    if (again && nowUs() >= retryAt) {
      // One failed read or a short heap at boot is not final. Never formats.
      if (!s.mounted) s.mounted = LittleFS.begin(false, kLittleFsMount, 6, "archives");
      openOutbox();
      retryAt = nowUs() + kOutboxRetryUs;
      if (outbox.online()) logEvent("Durable outbox online after a repeated attempt");
    }
    website::storageTick(outbox, websiteFile);
    publishStorage(s);
  }
}

// ----------------------------------------------------------- radio worker
struct Runtime {
  NvsStorage storage;
  Sx1262Hardware hardware;
  RadioDriver radio{hardware};
  airtime_ledger::Transport<> transport{radio, nowUs};
  SerialLogger logger;
  SecureLink security;
  PayloadPort payload{StationSink::deliver, &sink};
  std::optional<MulticlientLink> link;
};
Runtime *rt = nullptr;
GatewayStatus local;  // Worker copy.

void publish() {
  constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  local.freeInternal = heap_caps_get_free_size(caps);
  local.largestInternal = heap_caps_get_largest_free_block(caps);
  local.minimumInternal = heap_caps_get_minimum_free_size(caps);
  local.radioStackMin = uxTaskGetStackHighWaterMark(nullptr);
  local.sink = sink.counters();
  local.pendingWrites = sink.pendingWrites();
  if (xSemaphoreTake(viewMutex, 0) != pdTRUE) return;  // Never block the radio for HTTP.
  const bool reboot = view.rebootRequired;
  view = local;
  view.rebootRequired = reboot;
  for (uint16_t i = 0; i < publishedCount; ++i) published[i] = sink.client(i);
  xSemaphoreGive(viewMutex);
}
void fail(State state, const char *error, int16_t code = 0) {
  local.state = state;
  local.radioCode = code;
  snprintf(local.error, sizeof(local.error), "%s", error ? error : "");
  publish();
}
[[noreturn]] void idleForever() {
  for (;;) {
    if (esp_task_wdt_status(nullptr) == ESP_OK) esp_task_wdt_reset();
    Completion c;
    while (xQueueReceive(completionQ, &c, 0) == pdTRUE) {}
    vTaskDelay(pdMS_TO_TICKS(VIEW_PERIOD_MS));
    publish();
  }
}
// RadioLib chip detection may repeat ten times; run only this bounded step at
// idle priority outside the watchdog subscription (same as the Client).
int16_t probeRadio(RadioDriver &radio, const phy::RfSettings &rf) {
  ++local.radioInitAttempts;
  const bool subscribed = esp_task_wdt_status(nullptr) == ESP_OK;
  if (subscribed && esp_task_wdt_delete(nullptr) != ESP_OK) return RADIOLIB_ERR_UNKNOWN;
  vTaskPrioritySet(nullptr, tskIDLE_PRIORITY);
  const int16_t r = radio.begin(rf);
  vTaskPrioritySet(nullptr, RADIO_PRIORITY);
  if (esp_task_wdt_add(nullptr) != ESP_OK) {
    fail(State::RADIO_RECOVERY, "radio_watchdog_failed");
    idleForever();
  }
  return r;
}
void waitRetry() {
  const uint32_t since = millis();
  while (uint32_t(millis() - since) < RADIO_RETRY_MS) {
    esp_task_wdt_reset();
    Completion c;
    while (xQueueReceive(completionQ, &c, 0) == pdTRUE) sink.completed(c.key, c.result);
    vTaskDelay(pdMS_TO_TICKS(250));
  }
}

void copyLink(const MulticlientTelemetry &t) {
  auto &l = local.link;
  l.frame = t.frame; l.session = t.session; l.rxPackets = t.rxPackets; l.authenticated = t.authenticated;
  l.data = t.data; l.accepted = t.accepted; l.refused = t.refused; l.duplicates = t.duplicates; l.retries = t.retries;
  l.authDrops = t.authDrops; l.cryptoLate = t.cryptoLate; l.radioErrors = t.radioErrors;
  l.airtimeDeferrals = t.airtimeDeferrals; l.recordDuplicates = t.recordDuplicates; l.worstSinkUs = t.worstSinkUs;
  l.worstCryptoTxUs = t.worstCryptoTxUs; l.worstCryptoRxUs = t.worstCryptoRxUs; l.retunes = t.retunes;
  l.unreachable = t.unreachableClients; l.firstUnreachable = t.firstUnreachable; l.lastDataSf = t.lastDataSf;
  l.airtimeWaiting = t.airtimeWaiting; l.bitmapSeen = t.bitmap.seen; l.bitmapFrame = t.bitmap.frame;
  l.bitmapAccepted = t.bitmap.accepted; l.bitmapRound = t.bitmap.round;
  l.logDropped = rt->logger.dropped();
  const auto &acct = rt->transport.ledger;
  auto &a = local.airtime;
  const uint64_t now = nowUs();
  a.limited = acct.limited();
  a.ledgerReason = airtime_ledger::restoreName(acct.result());
  a.persistedLeaseUs = acct.leaseUs(); a.ledgerWrites = acct.writes(); a.checkpoints = acct.checkpoints();
  a.waived = acct.waived();
  a.bootChargeClearsUs = acct.readyAtUs(now);
  a.availableUs = a.limited ? acct.availableUs(now) : 0;
  a.usedUs = acct.usedUs(0, now); a.limitUs = acct.limitUs(0); a.windowUs = acct.windowUs(0);
  a.txUs = acct.totals().txUs; a.transmissions = acct.totals().transmissions;
  a.refused = acct.totals().refused; a.framesDeferred = acct.totals().framesDeferred;
}

void trackReception(const RadioEvent &event, const MulticlientTelemetry &before, const MulticlientTelemetry &after) {
  auto &stats = local.link;
  if (event.type == RadioEventType::CRC_ERROR) ++stats.rxCrcErrors;
  if (event.type == RadioEventType::ERROR && event.code == radio_status::packetTooLong) ++stats.rxLengthErrors;
  if (event.type != RadioEventType::RX_DONE || before.rxPackets == after.rxPackets) return;
  using namespace multiclient;
  const auto type = static_cast<MessageType>(event.bytes[3]);
  const bool request = type == MessageType::PAYLOAD_REQUEST;
  if (before.authenticated != after.authenticated) {
    if (request) ++stats.authenticatedRequests;
  } else if (before.authDrops == after.authDrops) {
    ++stats.rxFiltered;
    // This is a header observation before authentication, not replay attribution.
    if (event.length >= kHeaderSize && (request || type == MessageType::DATA) &&
        get16(event.bytes) == 0x4D4C && event.bytes[2] == kWireVersion && event.bytes[5] == kHeaderSize &&
        get16(event.bytes + 6) == local.network && get16(event.bytes + 10) == local.gateway &&
        get16(event.bytes + 24) == kScheduleVersion && get32(event.bytes + 16) < before.frame)
      ++stats.rxOlderFrame;
  }
}

void radioTask(void *) {
  if (esp_task_wdt_add(nullptr) != ESP_OK) { fail(State::RADIO_RECOVERY, "radio_watchdog_failed"); idleForever(); }
  auto &storage = rt->storage; auto &radio = rt->radio; auto &logger = rt->logger;
  auto &security = rt->security; auto &link = rt->link;
  auto &transport = rt->transport; auto &ledger = transport.ledger;
  DeviceConfig config{};
  const char *error = NvsConfigStore(storage).load(config);
  if (!error && config.role != DeviceRole::GATEWAY) error = "gateway_requires_gateway_role";
  if (!error && config.payloadCeiling != fort::lora_app::PAYLOAD_CEILING) error = "gateway_payload_ceiling_must_be_32";
  if (!error) error = security.load(storage, config, entropy);
  if (!error && !security.profileBound()) error = "gateway_requires_al08_credential";
  if (error) {
    const esp_err_t nvs = nvs_flash_init_partition(kNvsPartition);
    if (nvs == ESP_ERR_NVS_NO_FREE_PAGES || nvs == ESP_ERR_NVS_NEW_VERSION_FOUND)
      error = "alora_nvs_unreadable_provision_to_reinitialize";
    logEvent("Adaptive Gateway: no valid credentials; radio stays off");
    fail(State::NO_VALID_CREDENTIALS, error);
    idleForever();
  }
  local.configured = true; local.profileBound = true;
  uint32_t floor = 0;
  xSemaphoreTake(sessionMutex, portMAX_DELAY);
  const auto floorStatus = sessionFloor(floor);
  xSemaphoreGive(sessionMutex);
  if (floorStatus == SessionRead::ERROR || floor == UINT32_MAX) {
    fail(State::RADIO_RECOVERY, floor == UINT32_MAX ? "session_floor_exhausted" : "session_floor_unreadable");
    idleForever();
  }
  local.sessionFloorMissing = floor == 0;
  if (local.sessionFloorMissing)
    Serial.println("[Adaptive] No prior session counter. If reusing credentials after an erase, restore the previous session floor.");
  local.network = config.networkId; local.gateway = config.gatewayId; local.population = security.population();
  local.generationTag = security.generationTag(); local.frequencyKhz = config.rf.frequencyKhz;
  local.txPowerDbm = config.rf.txPowerDbm; local.payloadCeiling = config.payloadCeiling;
  snprintf(local.region, sizeof(local.region), "%s", regionalProfileName(config.site.profile));
  const uint16_t population = security.population();
  clientTable = new (std::nothrow) ClientState[population];
  ClientState *copies = new (std::nothrow) ClientState[population];
  if (!clientTable || !copies) {
    delete[] clientTable; delete[] copies; clientTable = nullptr;
    fail(State::RADIO_RECOVERY, "client_table_allocation_failed");
    idleForever();
  }
  sink.configure(config.gatewayId, population, security.generationTag(),
                 {nullptr, enqueueHook, nullptr, website::reportFingerprint, lookupHook}, clientTable);
  xSemaphoreTake(viewMutex, portMAX_DELAY);
  published = copies;
  publishedCount = population;
  xSemaphoreGive(viewMutex);
  const auto &profile = *regulatory::find(config.site.profile);
  const auto rules = regulatory::accessRules(profile, true);
  airtime_ledger::Record record;
  using airtime_ledger::Restore;
  const auto loaded = rules.duty.active() || rules.dwell.active() ? loadAirtimeRecord(record) : Restore::UNLIMITED;
  const uint64_t bootUs = nowUs();
  ledger.configure(rules, {storage.identity, uint8_t(config.site.profile), config.site.revision},
                   bootUs, loaded == Restore::RESTORED ? &record : nullptr, loaded);
  ledger.expectFrame(multiclient::gatewayFrameTxUs(std::min<uint16_t>(population, multiclient::kMaxClients)));
  local.airtime.limited = ledger.limited();
  local.airtime.ledgerReason = airtime_ledger::restoreName(ledger.result());
  local.airtime.bootChargeClearsUs = ledger.readyAtUs(bootUs);
  {
    const uint64_t ready = ledger.readyAtUs(bootUs);
    Serial.printf("[Airtime] %s ledger=%s wait_s=%lu\n", regionalProfileName(config.site.profile),
                  airtime_ledger::restoreName(ledger.result()),
                  (unsigned long)(ready > bootUs ? (ready - bootUs + 999999) / 1000000ULL : 0));
  }
  logger.begin(config);
  fail(State::RADIO_INITIALIZING, "");
  int16_t code = probeRadio(radio, config.rf);
  while (code) {
    fail(State::RADIO_RECOVERY, "radio_init_failed", code);
    logEvent("SX1262 initialization failed; retry in 30 s");
    waitRetry();
    code = probeRadio(radio, config.rf);
  }
  logEvent("SX1262 ready; Adaptive Gateway scheduling");
  link.emplace(config, transport, logger, rt->payload, security.population(), config.payloadCeiling, security, true,
               kFirmwareAdrRule, multiclient::kFirmwareSchedulerRule);
  local.error[0] = 0;
  uint32_t lastView = 0, lastLinkLog = 0;
  uint64_t nextLedgerWrite = 0, nextCheckpoint = 0, lastPoll = 0;
  MulticlientTelemetry t{};
  int16_t restart = 0;
  for (;;) {
    esp_task_wdt_reset();
    if (restart || !radio.healthy()) {
      ++local.radioRestarts;
      fail(State::RADIO_RECOVERY, restart ? "radio_restart_failed" : "radio_fault", restart);
      logEvent("Radio fault; bounded 30 s recovery, airtime charges kept");
      waitRetry();
      // Keep the link, sessions and airtime charges across the restart.
      restart = probeRadio(radio, config.rf);
      if (!restart) link->radioRestarted();
      lastPoll = 0;
      continue;
    }
    const uint64_t now = nowUs();
    auto &stats = local.link;
    if (lastPoll) stats.worstLoopGapUs = std::max(stats.worstLoopGapUs, uint32_t(now - lastPoll));
    lastPoll = now;
    const RadioEvent event = transport.poll(now);
    if (event.hasCompletionTime && !event.completionTimeEstimated)
      stats.worstIrqPollUs = std::max(stats.worstIrqPollUs, uint32_t(now - event.completedAt(now)));
    sink.setNow(now);
    link->update(now, event, true);
    const auto updated = link->telemetry();
    trackReception(event, t, updated);
    t = updated;
    const uint64_t quietNow = nowUs();
    if (quietNow >= nextLedgerWrite && !radio.irqPending() &&
        link->safeToRefreshDisplay(quietNow, airtime_ledger::kFlashGapUs) &&
        ledger.prepare(quietNow, record)) {
      const bool verified = storeAirtimeRecord(record);
      stats.worstLedgerWriteUs = std::max(stats.worstLedgerWriteUs, uint32_t(nowUs() - quietNow));
      ledger.confirm(verified);
      if (!verified) {
        logEvent("Adaptive airtime lease write or readback failed");
        nextLedgerWrite = nowUs() + 5000000;
      }
    } else if (quietNow >= nextCheckpoint && !radio.irqPending() &&
               link->safeToRefreshDisplay(quietNow, airtime_ledger::kFlashGapUs) &&
               ledger.checkpoint(quietNow, record)) {
      // Save the remaining wait once a minute so a reboot resumes it.
      const bool verified = storeAirtimeRecord(record);
      stats.worstLedgerWriteUs = std::max(stats.worstLedgerWriteUs, uint32_t(nowUs() - quietNow));
      nextCheckpoint = nowUs() + (verified ? 60000000ULL : 5000000ULL);
      if (!verified) logEvent("Adaptive airtime countdown write or readback failed");
    }
    if (const uint32_t id = waiverRequest.exchange(0)) {
      const bool ok = ledger.waive(nowUs());
      setResult(id, ok, ok ? "Airtime wait cleared by operator attestation"
                           : "Waiver refused: this boot already transmitted or no wait remains");
      logEvent(ok ? "Operator attestation cleared the airtime boot charge" : "Operator airtime waiver refused");
      logger.text(ok ? "[Airtime] operator waiver applied" : "[Airtime] operator waiver refused");
      nextCheckpoint = 0;
    }
    Completion c;
    while (xQueueReceive(completionQ, &c, 0) == pdTRUE) sink.completed(c.key, c.result);
    sink.setSession(t.session);
    if (t.peer.seen) sink.contact(t.peer.peer, t.peer.atUs, t.peer.metrics, t.peer.rssi, t.peer.snr, t.lastDataSf);
    logger.drain();
    const uint32_t ms = millis();
    if (uint32_t(ms - lastView) >= VIEW_PERIOD_MS) {
      lastView = ms;
      copyLink(t);
      // Idle Clients send a status heartbeat every 2 min, so a Client heard
      // within 5 min is online (same window as the dashboard).
      const uint64_t viewNow = nowUs();
      const bool heard = t.peer.seen && viewNow >= t.peer.atUs && viewNow - t.peer.atUs <= kOnlineWindowUs;
      local.state = t.airtimeWaiting ? State::WAITING_FOR_AIRTIME
                  : heard || t.freshness(viewNow) == LinkFreshness::ONLINE ? State::ONLINE
                  : t.peer.seen ? State::STALE : State::BEACONING_NO_CLIENT_YET;
      local.radioCode = 0;
      publish();
      if (uint32_t(ms - lastLinkLog) >= 30000) {
        lastLinkLog = ms;
        char line[kLogLineBytes];
        snprintf(line, sizeof(line),
                 "[Adaptive RX] state=%s heap=%lu/%lu session=%lu frame=%lu rx=%lu crc=%lu length=%lu pre_auth_drop=%lu "
                 "older_frame=%lu auth_drop=%lu auth_request=%lu data=%lu app_refused=%lu poll_gap_max_us=%lu",
                 stateName(local.state), (unsigned long)local.freeInternal, (unsigned long)local.minimumInternal,
                 (unsigned long)t.session, (unsigned long)t.frame, (unsigned long)t.rxPackets,
                 (unsigned long)stats.rxCrcErrors, (unsigned long)stats.rxLengthErrors,
                 (unsigned long)stats.rxFiltered, (unsigned long)stats.rxOlderFrame,
                 (unsigned long)t.authDrops, (unsigned long)stats.authenticatedRequests, (unsigned long)t.data,
                 (unsigned long)t.refused, (unsigned long)stats.worstLoopGapUs);
        logger.text(line);
      }
    }
    vTaskDelay(1);  // DIO1 completion times are latched in the ISR by the upstream adapter.
  }
}
} // namespace

const char *stateName(State s) {
  switch (s) {
    case State::STARTING: return "STARTING";
    case State::NO_VALID_CREDENTIALS: return "NO_VALID_CREDENTIALS";
    case State::RADIO_INITIALIZING: return "RADIO_INITIALIZING";
    case State::RADIO_RECOVERY: return "RADIO_RECOVERY";
    case State::WAITING_FOR_AIRTIME: return "WAITING_FOR_AIRTIME";
    case State::BEACONING_NO_CLIENT_YET: return "BEACONING_NO_CLIENT_YET";
    case State::ONLINE: return "ONLINE";
    case State::STALE: return "STALE";
  }
  return "UNKNOWN";
}

bool start() {
  if (started.load()) return false;
  logMutex = xSemaphoreCreateMutex();
  indexMutex = xSemaphoreCreateMutex();
  viewMutex = xSemaphoreCreateMutex();
  provisionMutex = xSemaphoreCreateMutex();
  sessionMutex = xSemaphoreCreateMutex();
  storageQ = xQueueCreate(6, sizeof(StorageJob));
  completionQ = xQueueCreate(8, sizeof(Completion));
  pageQ = xQueueCreate(1, sizeof(uint32_t));
  pairingQ = xQueueCreate(1, sizeof(PairingReply *));
  if (!website::init() || !logMutex || !indexMutex || !viewMutex || !provisionMutex || !sessionMutex ||
      !storageQ || !completionQ || !pageQ || !pairingQ)
    return false;
  if (bootMagic != 0x4757424Fu || esp_reset_reason() == ESP_RST_POWERON) { bootMagic = 0x4757424Fu; bootCounter = 0; }
  local.bootCount = ++bootCounter;
  snprintf(local.resetReason, sizeof(local.resetReason), "%s", resetName(esp_reset_reason()));
  local.psram = psramFound();
  Serial.printf("[Boot] reset=%s boots_since_power_on=%lu psram=%s (Heltec V3.4 has none; internal RAM only)\n",
                local.resetReason, (unsigned long)local.bootCount, local.psram ? "present" : "absent");
  snprintf(local.scheduler, sizeof(local.scheduler), "%s", multiclient::schedulerRuleName(multiclient::kFirmwareSchedulerRule));
  view = local;
  constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  Serial.printf("[Adaptive] runtime=%u outbox=%u sink=%u snapshot=%u stack=%u+%u free=%u largest=%u minimum=%u\n",
                unsigned(sizeof(Runtime)), unsigned(sizeof(Outbox)), unsigned(sizeof(StationSink)),
                unsigned(sizeof(ClientState) * 2 + sizeof(GatewayStatus)), unsigned(RADIO_STACK), unsigned(STORAGE_STACK),
                unsigned(heap_caps_get_free_size(caps)), unsigned(heap_caps_get_largest_free_block(caps)),
                unsigned(heap_caps_get_minimum_free_size(caps)));
  rt = new (std::nothrow) Runtime;
  if (!rt) return false;
  if (xTaskCreatePinnedToCore(storageTask, "alora-storage", STORAGE_STACK, nullptr, STORAGE_PRIORITY, nullptr, 0) != pdPASS)
    return false;
  if (xTaskCreatePinnedToCore(radioTask, "alora-radio", RADIO_STACK, nullptr, RADIO_PRIORITY, nullptr, 1) != pdPASS)
    return false;
  started.store(true);
  if (!website::start()) Serial.println("[Website] task allocation failed");
  return true;
}

bool status(GatewayStatus &out) {
  if (!viewMutex || xSemaphoreTake(viewMutex, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  out = view;
  out.storage = storageView;
  xSemaphoreGive(viewMutex);
  return true;
}
bool status(NetworkStatus &out) {
  if (!viewMutex || xSemaphoreTake(viewMutex, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  out.configured = view.configured;
  out.network = view.network;
  out.gateway = view.gateway;
  out.population = view.population;
  out.generationTag = view.generationTag;
  out.frequencyKhz = view.frequencyKhz;
  memcpy(out.region, view.region, sizeof(out.region));
  xSemaphoreGive(viewMutex);
  return true;
}
bool client(uint16_t position, ClientState &out) {
  if (position >= kRegistryLimit || !viewMutex || xSemaphoreTake(viewMutex, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  if (position >= publishedCount || !published) { xSemaphoreGive(viewMutex); return false; }
  out = published[position];
  xSemaphoreGive(viewMutex);
  return true;
}
uint32_t provision(const char *csv, size_t size, const char *&error) {
  error = nullptr;
  if (!started.load()) { error = "runtime_not_started"; return 0; }
  if (!csv || !size || size > kMaxProvisioningCsv) { error = "provisioning_size"; return 0; }
  if (xSemaphoreTake(provisionMutex, pdMS_TO_TICKS(100)) != pdTRUE) { error = "provisioning_busy"; return 0; }
  if (provisionBusy) {
    xSemaphoreGive(provisionMutex);
    error = "provisioning_busy";
    return 0;
  }
  provisionCsv = static_cast<char *>(malloc(size + 1));
  if (!provisionCsv) {
    xSemaphoreGive(provisionMutex);
    error = "provisioning_out_of_memory";
    return 0;
  }
  memcpy(provisionCsv, csv, size);
  provisionCsv[size] = 0;
  provisionSize = size;
  provisionBusy = true;
  xSemaphoreGive(provisionMutex);
  StorageJob job;
  job.type = JobType::PROVISION;
  job.id = nextCommand.fetch_add(1);
  if (xQueueSend(storageQ, &job, 0) != pdTRUE) {
    xSemaphoreTake(provisionMutex, portMAX_DELAY);
    if (provisionCsv) { wipe(provisionCsv, provisionSize); free(provisionCsv); provisionCsv = nullptr; }
    provisionSize = 0; provisionBusy = false;
    xSemaphoreGive(provisionMutex);
    error = "storage_queue_full";
    return 0;
  }
  return job.id;
}
uint32_t saveAccess(const char *ap, const char *code, const char *&error) {
  error = nullptr;
  if (!access::valid(ap) || !access::valid(code)) { error = "access_requires_8_to_63_printable_characters"; return 0; }
  auto *settings = new (std::nothrow) access::Settings;
  if (!settings) { error = "access_out_of_memory"; return 0; }
  memcpy(settings->ap, ap, strlen(ap) + 1);
  memcpy(settings->code, code, strlen(code) + 1);
  StorageJob job;
  job.type = JobType::ACCESS;
  job.access = settings;
  job.id = nextCommand.fetch_add(1);
  if (!storageQ || xQueueSend(storageQ, &job, 0) != pdTRUE) {
    wipe(settings, sizeof(*settings));
    delete settings;
    error = "storage_queue_full";
    return 0;
  }
  return job.id;
}
uint32_t waiveAirtime(const char *&error) {
  error = nullptr;
  if (!started.load()) { error = "runtime_not_started"; return 0; }
  const uint32_t id = nextCommand.fetch_add(1);
  waiverRequest.store(id);
  return id;
}
uint32_t consume(uint32_t upTo, const char *&error) {
  error = nullptr;
  StorageJob job;
  job.type = JobType::CONSUME;
  job.value = upTo;
  job.id = nextCommand.fetch_add(1);
  if (!storageQ || xQueueSend(storageQ, &job, 0) != pdTRUE) { error = "storage_queue_full"; return 0; }
  return job.id;
}

uint32_t queuePairing(JobType type, std::unique_ptr<PairingJob> request, const char *&error) {
  error = nullptr;
  if (!request) { error = "pairing_out_of_memory"; return 0; }
  HeapTurn turn(heapAdmission(), HeapUser::Pairing);
  if (!waitForTurn(turn, kTurnWaitMs)) { error = "gateway_busy_retry_in_a_few_seconds"; return 0; }
  StorageJob job;
  job.type = type;
  job.id = nextCommand.fetch_add(1);
  job.pairing = request.release();
  if (!started.load() || xQueueSend(storageQ, &job, 0) != pdTRUE) {
    delete job.pairing;
    error = "storage_queue_full";
    return 0;
  }
  turn.handOver();  // The storage task ends it after the job.
  return job.id;
}

uint32_t createNetwork(const PairingSettings &settings, bool confirmed, const char *&error) {
  DeviceConfig config;
  if ((error = wizardConfig(settings, config))) return 0;
  auto request = std::unique_ptr<PairingJob>(new (std::nothrow) PairingJob);
  if (request) { request->settings = settings; request->confirmed = confirmed; }
  return queuePairing(JobType::CREATE, std::move(request), error);
}

PairingReply *pairingRequest(PairingAction action, uint16_t position, const char *label, uint32_t generation,
                             const char *websiteDevice) {
  // The single HTTP task issues at most one request at a time. Discard any
  // timed-out reply, including secrets, instead of serving it to a later request.
  if (!pairingQ) return nullptr;
  PairingReply *reply;
  // A Client file needs NVS reads, one software P-256 point multiplication
  // (no ECC accelerator on the ESP32-S3) and a verified NVS write, and the
  // storage owner may first finish an outbox write. 1.5 s was too short and
  // the reply was dropped ("Storage owner busy"). Stay below the browser's
  // 12 s request timeout and httpd's 8 s send timeout.
  const uint64_t deadline = mono() + 7000;
  auto request = std::unique_ptr<PairingJob>(new (std::nothrow) PairingJob);
  if (request) {
    request->action = action;
    request->position = position;
    request->generation = generation;
    request->deadline = deadline;
    if (label) snprintf(request->label, sizeof(request->label), "%s", label);
    if (websiteDevice) snprintf(request->websiteDevice, sizeof(request->websiteDevice), "%s", websiteDevice);
  }
  const char *error;
  const uint32_t id = queuePairing(JobType::PAIRING, std::move(request), error);
  while (id && mono() < deadline) {
    if (xQueueReceive(pairingQ, &reply, pdMS_TO_TICKS(20)) != pdTRUE) continue;
    if (reply->id == id) return reply;
    delete reply;
  }
  xSemaphoreTake(provisionMutex, portMAX_DELAY);
  while (xQueueReceive(pairingQ, &reply, 0) == pdTRUE) delete reply;
  xSemaphoreGive(provisionMutex);
  return nullptr;
}
bool lastResult(CommandResult &out) {
  if (!viewMutex || xSemaphoreTake(viewMutex, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  out = result;
  xSemaphoreGive(viewMutex);
  return true;
}
void suspectOutboxFiles() { outboxFiles.suspect(); }
void wakeWebsiteStorage() {
  if (!storageQ) return;
  StorageJob job;
  job.type = JobType::WEBSITE_WAKE;
  xQueueSend(storageQ, &job, 0);
}

const RecordPage *records(uint32_t after) {
  if (!storageQ || !pageQ) return nullptr;
  StorageJob job;
  job.type = JobType::READ;
  job.id = pageTickets.issue();
  job.value = after;
  if (xQueueSend(storageQ, &job, 0) != pdTRUE) return nullptr;
  const TickType_t start = xTaskGetTickCount(), limit = pdMS_TO_TICKS(5000);
  const bool ready = pageTickets.answered([&](uint32_t &ticket) {
    const TickType_t spent = xTaskGetTickCount() - start;
    return spent < limit && xQueueReceive(pageQ, &ticket, limit - spent) == pdTRUE;
  });
  return ready ? &recordPage : nullptr;
}
const char *upstreamCommit() { return "c95ee94bd9d8a8faf2d600e053f406cc01cbeabe"; }
const char *clientCommit() { return "8da957ce3559611b13aa9241a086476d99b5a55a"; }

} // namespace adaptive
} // namespace gw
#endif
