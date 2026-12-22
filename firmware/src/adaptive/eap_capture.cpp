// SPDX-License-Identifier: GPL-3.0-only
#if defined(GATEWAY_STACK_ADAPTIVE)
// The handshake session is private in mbedTLS 3; only this unit reads it.
#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#include "adaptive/eap_capture.h"
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <atomic>
#include <cstring>
#include <new>

#if !defined(MBEDTLS_SSL_KEEP_PEER_CERTIFICATE)
#error "RADIUS learn mode needs MBEDTLS_SSL_KEEP_PEER_CERTIFICATE"
#endif

namespace gw::adaptive::eap {
namespace {
Capture *slot = nullptr;
std::atomic<bool> armed{false}, done{false};
std::atomic<PinState> pin{PinState::Off};
std::atomic<bool> tunnel{false};
uint8_t pinHash[32]{};

PinState checkPin(const mbedtls_x509_crt &leaf) {
  uint8_t hash[32];
  mbedtls_sha256(leaf.raw.p, leaf.raw.len, hash, 0);
  if (memcmp(hash, pinHash, sizeof(hash))) return PinState::Mismatch;
  if (mbedtls_x509_time_is_past(&leaf.valid_to) || mbedtls_x509_time_is_future(&leaf.valid_from))
    return PinState::Expired;
  return PinState::Ok;
}

void keepDer(const mbedtls_x509_crt &crt, int8_t index) {
  if (crt.raw.len > kMaxDer) return;
  memcpy(slot->der, crt.raw.p, crt.raw.len);
  slot->derLength = uint16_t(crt.raw.len);
  slot->derIndex = index;
}
}  // namespace

void record(const mbedtls_x509_crt *crt) {
  for (; crt && slot->count < kMaxCerts; crt = crt->next) {
    auto &info = slot->certs[slot->count];
    const auto index = int8_t(slot->count);
    mbedtls_x509_dn_gets(info.subject, sizeof(info.subject), &crt->subject);
    mbedtls_x509_dn_gets(info.issuer, sizeof(info.issuer), &crt->issuer);
    mbedtls_sha1(crt->raw.p, crt->raw.len, info.sha1);
    mbedtls_sha256(crt->raw.p, crt->raw.len, info.sha256, 0);
    info.derLength = crt->raw.len > 0xffff ? 0xffff : uint16_t(crt->raw.len);
    keepDer(*crt, index);  // top of the chain so far: a CA when the server sends one
    ++slot->count;
  }
  if (crt) slot->truncated = true;
}

bool arm() {
  disarm();
  slot = new (std::nothrow) Capture;
  if (!slot) return false;
  done.store(false);
  armed.store(true);
  return true;
}

bool captured() { return done.load(); }
const Capture *result() { return done.load() ? slot : nullptr; }

void disarm() {
  armed.store(false);
  done.store(false);
  pin.store(PinState::Off);
  delete slot;
  slot = nullptr;
}

void armPin(const uint8_t sha256[32]) {
  memcpy(pinHash, sha256, sizeof(pinHash));
  pin.store(PinState::Pending);
}

PinState pinState() { return pin.load(); }

void resetTunnel() { tunnel.store(false); }
bool tunnelOpened() { return tunnel.load(); }

const char *pinLabel(PinState state) {
  switch (state) {
    case PinState::Ok: return "pin_ok";
    case PinState::Mismatch: return "CERT_PIN_MISMATCH";
    case PinState::Expired: return "CERT_OUTSIDE_VALIDITY";
    case PinState::Pending: return "pin_pending";
    default: return "pin_off";
  }
}

bool fingerprintPem(const char *pem, uint8_t sha256[32], bool &isCa) {
  mbedtls_x509_crt crt;
  mbedtls_x509_crt_init(&crt);
  const bool ok = mbedtls_x509_crt_parse(&crt, reinterpret_cast<const unsigned char *>(pem), strlen(pem) + 1) == 0;
  if (ok) {
    mbedtls_sha256(crt.raw.p, crt.raw.len, sha256, 0);
    isCa = crt.ca_istrue != 0;
  }
  mbedtls_x509_crt_free(&crt);
  return ok;
}
}  // namespace gw::adaptive::eap

// The ESP-IDF supplicant drives PEAP through mbedtls_ssl_handshake_step from
// libwpa_supplicant.a, so -Wl,--wrap reaches it without touching other users.
extern "C" int __real_mbedtls_ssl_handshake_step(mbedtls_ssl_context *ssl);
extern "C" int __wrap_mbedtls_ssl_handshake_step(mbedtls_ssl_context *ssl) {
  namespace eap = gw::adaptive::eap;
  const int result = __real_mbedtls_ssl_handshake_step(ssl);
  const auto accepted = [&] {
    if (!result && mbedtls_ssl_is_handshake_over(ssl)) eap::tunnel.store(true);
    return result;
  };
  const auto mode = eap::pin.load();
  if (mode != eap::PinState::Off) {
    // Check every step that carries a server certificate, including later
    // re-authentication handshakes, and keep a failure sticky until the next
    // armPin(). A handshake that never shows a certificate (for example a
    // resumed session) leaves the state Pending; uplink.cpp refuses to go
    // online unless the state is Ok.
    if (mode == eap::PinState::Mismatch || mode == eap::PinState::Expired) return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
    const auto *session = ssl->session_negotiate;
    if (!session || !session->peer_cert) return accepted();
    const auto verdict = eap::checkPin(*session->peer_cert);
    eap::pin.store(verdict);
    // Stop before the inner method: credentials go only to the pinned server.
    return verdict == eap::PinState::Ok ? accepted() : MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
  }
  if (!eap::armed.load() || eap::done.load() || !eap::slot) return accepted();
  const auto *session = ssl->session_negotiate;
  if (!session || !session->peer_cert) return result;
  eap::record(session->peer_cert);
  eap::done.store(true);
  // Stop before the inner method: no credential leaves the device while learning.
  return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
}
#endif
