// SPDX-License-Identifier: GPL-3.0-only
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include "adaptive/pairing_assignments.h"

namespace pairing = gw::adaptive;
using adaptive_lora::regulatory::ProfileId;
namespace fs = std::filesystem;

// Public deterministic test vectors. These scalars and keys are fixtures only.
struct Fixture {
  unsigned call = 0;
  static int read(void *self, unsigned char *out, size_t n) {
    const unsigned call = static_cast<Fixture *>(self)->call++;
    if (!call && n == pairing::kPrivateKeyBytes) {
      memset(out, 0, n);
      out[n - 1] = 7;
    } else {
      for (size_t i = 0; i < n; ++i) out[i] = uint8_t(16 * call + i);
    }
    return 0;
  }
};

static bool save(const fs::path &path, const char *data, size_t size) {
  std::ofstream file(path, std::ios::binary);
  return bool(file.write(data, size));
}

int main(int argc, char **argv) {
  if (argc != 2) return 2;
  pairing::PairingSettings settings;
  adaptive_lora::DeviceConfig config;
  const auto reasonIs = [&](const char *expected) {
    const char *actual = pairing::wizardConfig(settings, config);
    return actual && !strcmp(actual, expected);
  };
  if (!reasonIs("rf_band_filter_required")) return 1;
  settings.filter = true;
  settings.power = 22;
  if (!reasonIs("rf_eirp_exceeds_limit")) return 1;
  settings.power = 10;
  settings.capacity = adaptive_lora::multiclient::kPopulationLimit + 1;
  if (!pairing::wizardConfig(settings, config) || !pairing::replacementError(true, false) ||
      pairing::replacementError(false, false) || pairing::replacementError(true, true)) return 1;
  std::puts("PASS pairing negatives: missing filter, excessive EIRP, invalid capacity and missing CONFIRM");

  for (const auto profile : {ProfileId::ID_920_923, ProfileId::US_FCC_15_249}) {
    const bool id = profile == ProfileId::ID_920_923;
    settings.profile = profile;
    settings.network = 7;
    settings.frequency = id ? 922000 : 915000;
    settings.power = id ? 10 : -9;
    settings.antenna = 20;
    settings.feeder = 5;
    settings.filter = id;
    for (const uint16_t capacity : {1, 2, 8}) {
      settings.capacity = capacity;
      auto b = std::make_unique<pairing::GatewayBundle>();
      Fixture fixture;
      if (const char *error = pairing::generateGateway(settings, Fixture::read, &fixture, *b)) {
        std::printf("FAIL wizard profile=%u capacity=%u: %s\n", unsigned(profile), capacity, error);
        return 1;
      }
      char csv[pairing::kGatewayCsvBytes];
      const size_t length = pairing::writeBoardCsv(csv, b->device, b->record, b->recordSize);
      const auto *p = adaptive_lora::regulatory::find(profile);
      const fs::path out = fs::path(argv[1]) / (std::string(p->name) + "-" + std::to_string(capacity));
      fs::create_directories(out);
      if (const char *error = pairing::parseGatewayCsv(csv, length, *b)) {
        std::printf("FAIL wizard Gateway CSV: %s\n", error);
        return 1;
      }
      if (!save(out / "gateway-1.csv", csv, length)) return 1;
      pairing::BundleStorage store(*b);
      adaptive_lora::SecureLink link;
      const auto entropy = [](void *, unsigned char *data, size_t n) {
        for (size_t i = 0; i < n; ++i) data[i] = uint8_t(3 + i * 29);
        return 0;
      };
      if (link.load(store, b->config, entropy)) return 1;
      pairing::PairingEnrollment enrollment;
      enrollment.start(*b);
      if (!enrollment.matches(*b)) return 1;
      enrollment.bytes[5] ^= 1;
      if (enrollment.matches(*b)) return 1;
      auto table = std::make_unique<pairing::PairingAssignments>();
      table->start(*b);
      for (uint16_t pos = 0; pos < capacity; ++pos) {
        if (table->add("Panel") != pos) return 1;
        char first[pairing::kClientCsvBytes], second[pairing::kClientCsvBytes];
        size_t n1 = 0, n2 = 0;
        if (pairing::clientCsv(*b, pos, Fixture::read, &fixture, first, n1)) return 1;
        table->downloaded(pos, 0, 100, 1);
        table->seal();
        if (!table->valid(table->size()) || !table->matches(*b) || table->downloadedUptime(pos) != 100) return 1;
        table->bytes[table->size() - 1] ^= 1;
        if (table->valid(table->size())) return 1;
        table->seal();
        if (pairing::clientCsv(*b, pos, Fixture::read, &fixture, second, n2) || n1 != n2 ||
            memcmp(first, second, n1) || !save(out / ("client-" + std::to_string(pos + 2) + ".csv"), second, n2)) return 1;
      }
      table->unassign(0);
      table->seal();
      char back[pairing::kGatewayCsvBytes];
      if (table->assigned(0) || !table->valid(table->size()) ||
          pairing::writeBoardCsv(back, b->device, b->record, b->recordSize) != length || memcmp(csv, back, length)) return 1;
      std::printf("PASS wizard Gateway gate, SecureLink, assignment CRC, re-download and unchanged AL08: %s capacity=%u\n",
                  p->name, capacity);
    }
  }
}
