// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// An open file whose write() succeeds only after the file system has committed
// the bytes. File::flush() of Arduino drops the results of fflush() and
// fsync(). After a failed commit LittleFS still shows the new bytes through the
// open handle, so a readback passes, and a power loss takes back a record that
// was already acknowledged. Pure C++17 for the native tests.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace gw::adaptive {

class SyncedFile {
 public:
  using Commit = bool (*)(FILE *);  // fsync() of the stream's descriptor
  explicit SyncedFile(Commit commit) : commit_(commit) {}
  ~SyncedFile() { close(); }
  SyncedFile(const SyncedFile &) = delete;
  SyncedFile &operator=(const SyncedFile &) = delete;

  bool open(const char *path, const char *mode) {
    close();
    file_ = fopen(path, mode);
    if (!file_) return false;
    // Every access is one slot or row, so the files do not need the default
    // stream buffer of one 4 KB flash block each.
    setvbuf(file_, nullptr, _IOFBF, 512);
    const long end = fseek(file_, 0, SEEK_END) == 0 ? ftell(file_) : -1;
    if (end < 0) close();
    else size_ = size_t(end);
    return file_ != nullptr;
  }
  void close() {
    if (file_) fclose(file_);
    file_ = nullptr;
    size_ = 0;
  }
  explicit operator bool() const { return file_ != nullptr; }
  size_t size() const { return size_; }  // without the bytes of a failed write

  bool read(size_t offset, uint8_t *bytes, size_t length) {
    return file_ && fseek(file_, long(offset), SEEK_SET) == 0 && fread(bytes, 1, length, file_) == length;
  }
  bool write(size_t offset, const uint8_t *bytes, size_t length) {
    if (!file_ || fseek(file_, long(offset), SEEK_SET) != 0 || fwrite(bytes, 1, length, file_) != length ||
        fflush(file_) != 0 || !commit_(file_)) return false;
    if (offset + length > size_) size_ = offset + length;
    return true;
  }

 private:
  Commit commit_;
  FILE *file_ = nullptr;
  size_t size_ = 0;
};

// Copies a file in units of at most 64 bytes. A unit that cannot be read becomes
// zeros when its bit in `needed` is clear and stops the copy when it is set.
template <class Read, class Write>
bool copyUnits(size_t size, size_t unit, const uint8_t *needed, Read &&read, Write &&write) {
  uint8_t bytes[64];
  if (!unit || unit > sizeof(bytes) || size % unit) return false;
  for (size_t i = 0; i < size / unit; ++i) {
    if (!read(i * unit, bytes, unit)) {
      if (needed[i / 8] >> (i % 8) & 1) return false;
      memset(bytes, 0, unit);
    }
    if (!write(i * unit, bytes, unit)) return false;
  }
  return true;
}

// The two outbox files, which stay open. LittleFS can report a change of a
// directory as failed although the flash holds it. It then no longer keeps the
// open files of that directory up to date: a later write succeeds and stores
// nothing, or changes the entry of another file. So after any failed change in
// the directory both files are closed and opened again before the next access.
struct KeptFiles {
  explicit KeptFiles(SyncedFile::Commit commit) : ring(commit), state(commit) {}
  SyncedFile ring, state;

  void suspect() { suspect_.store(true); }  // any task
  bool changed(bool ok) {
    if (!ok) suspect();
    return ok;
  }
  void refresh() {  // owner of the files, before each access
    if (!suspect_.exchange(false)) return;
    ring.close();
    state.close();
  }

 private:
  std::atomic<bool> suspect_{false};
};

}  // namespace gw::adaptive
