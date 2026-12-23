// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// An open file whose write() succeeds only after the file system has committed
// the bytes. File::flush() of Arduino drops the results of fflush() and
// fsync(). After a failed commit LittleFS still shows the new bytes through the
// open handle, so a readback passes, and a power loss takes back a record that
// was already acknowledged. Pure C++17 for the native tests.
#include <cstddef>
#include <cstdint>
#include <cstdio>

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

}  // namespace gw::adaptive
