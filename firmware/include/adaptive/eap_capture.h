// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>

// Learn mode for the Midea RADIUS trust anchor. A probe login with a throwaway
// identity records the certificate chain the server presents in the outer TLS
// phase and stops the handshake right there, before any inner MSCHAPv2 runs.
namespace gw::adaptive::eap {
constexpr size_t kMaxCerts = 4, kMaxDer = 2048;

// SHA-1 thumbprint of the root the managed Windows profile pins for the Midea
// SSID. Public data; the learned chain is trusted only when a certificate in
// it carries this exact thumbprint.
constexpr uint8_t kRadiusRootSha1[20] = {0x1a, 0x35, 0xbc, 0xa7, 0x90, 0x7c, 0x6e, 0x42, 0x89, 0xbc,
                                         0x8b, 0x77, 0x7c, 0x62, 0x29, 0xb9, 0x25, 0x88, 0xdd, 0xc5};

struct CertInfo {
  char subject[112]{}, issuer[112]{};
  uint8_t sha1[20]{}, sha256[32]{};
  uint16_t derLength = 0;
};

struct Capture {
  CertInfo certs[kMaxCerts];
  uint8_t count = 0;
  bool truncated = false;
  int8_t pinned = -1;   // index whose SHA-1 equals kRadiusRootSha1
  int8_t derIndex = -1; // which certificate der[] holds (pinned, else top of chain)
  uint16_t derLength = 0;
  uint8_t der[kMaxDer]{};
};

bool arm();      // allocate the capture slot; false when memory is short
bool captured();
const Capture *result();
void disarm();   // stop capturing or pin checking and free the slot

// Server-certificate pinning, the same trust the managed Windows profile
// uses for Midea: the RADIUS server presents a leaf issued by a CA it does not
// send, so the leaf itself is pinned. The handshake is stopped before the
// inner method unless the presented leaf has exactly this SHA-256 and is
// within its validity dates.
enum class PinState : uint8_t { Off, Pending, Ok, Mismatch, Expired };
void armPin(const uint8_t sha256[32]);
PinState pinState();
const char *pinLabel(PinState state);

// Parses one PEM certificate: SHA-256 of its DER and whether it is a CA.
bool fingerprintPem(const char *pem, uint8_t sha256[32], bool &isCa);
}  // namespace gw::adaptive::eap
