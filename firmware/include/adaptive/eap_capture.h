// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>

// Learn mode for the Midea RADIUS trust anchor. A probe login with a throwaway
// identity records the certificate chain the server presents in the outer TLS
// phase and stops the handshake right there, before any inner MSCHAPv2 runs.
namespace gw::adaptive::eap {
constexpr size_t kMaxCerts = 4, kMaxDer = 2048;

// Learn mode trusts nothing by itself: the operator compares the printed
// SHA-1/SHA-256 with a fingerprint from an already-trusted client (for
// example the Windows Wi-Fi profile) before provisioning the PEM.

struct CertInfo {
  char subject[112]{}, issuer[112]{};
  uint8_t sha1[20]{}, sha256[32]{};
  uint16_t derLength = 0;
};

struct Capture {
  CertInfo certs[kMaxCerts];
  uint8_t count = 0;
  bool truncated = false;
  int8_t derIndex = -1; // which certificate der[] holds: the top of the chain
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

// True once the TLS tunnel of the current login is finished. The supplicant
// sends the account password only after that point.
void resetTunnel();
bool tunnelOpened();

// Parses one PEM certificate: SHA-256 of its DER and whether it is a CA.
bool fingerprintPem(const char *pem, uint8_t sha256[32], bool &isCa);
}  // namespace gw::adaptive::eap
