// SPDX-License-Identifier: GPL-3.0-only
#if defined(GATEWAY_STACK_ADAPTIVE)
#include "adaptive/uplink_serial.h"
#include "adaptive/website.h"
#include <Arduino.h>
#include <cstdlib>
#include <new>

namespace gw::adaptive::website {
namespace {
enum class Field { Idle, Ssid, Identity, Anonymous, Username, Password, Domain, RadiusCa, WebCa };

class Provision {
 public:
  bool start(bool forWebsite, char terminator) {
    if (forWebsite) certificate_.reset(new (std::nothrow) WebsiteCa);
    else profile_.reset(new (std::nothrow) enterprise::Profile);
    if (!certificate_ && !profile_) return false;
    skipLf_ = terminator == '\r';
    prompt(forWebsite ? Field::WebCa : Field::Ssid);
    return true;
  }

  void expire() {
    if (field_ != Field::Idle && uint32_t(millis() - updated_) >= 300000) cancel("timed out");
  }

  bool consume(char ch) {
    if (skipLf_) {
      skipLf_ = false;
      if (ch == '\n') return true;
    }
    if (field_ == Field::Idle) return false;
    updated_ = millis();
    if (ch == '\x03') { cancel("cancelled"); return true; }
    if (ch == '\r' || ch == '\n') {
      skipLf_ = ch == '\r';
      Serial.println();
      nextLine();
    } else if ((ch == '\b' || ch == '\x7f') && written_ > lineStart_) {
      buffer_[--written_] = '\0';
      lineChars_ = written_ - lineStart_;
      dot_ = lineChars_ == 1 && buffer_[lineStart_] == '.';
      Serial.print("\b \b");
    } else if (static_cast<unsigned char>(ch) >= 0x20 && ch != '\x7f') {
      dot_ = lineChars_ == 0 && ch == '.';
      ++lineChars_;
      if (written_ < capacity_ - 1) {
        buffer_[written_++] = ch;
        buffer_[written_] = '\0';
        Serial.print('*');
      } else rejected_ = true;
    } else if (ch != '\b' && ch != '\x7f') rejected_ = true;
    return true;
  }

 private:
  void prompt(Field field) {
    field_ = field;
    written_ = lineStart_ = lineChars_ = 0;
    dot_ = false;
    updated_ = millis();
    const char *label = nullptr;
    switch (field) {
      case Field::Ssid: buffer_ = profile_->ssid; capacity_ = sizeof(profile_->ssid); label = "SSID"; break;
      case Field::Identity: buffer_ = profile_->login.identity; capacity_ = sizeof(profile_->login.identity); label = "Identity"; break;
      case Field::Anonymous: buffer_ = profile_->login.anonymous; capacity_ = sizeof(profile_->login.anonymous); label = "Anonymous identity (optional)"; break;
      case Field::Username: buffer_ = profile_->login.username; capacity_ = sizeof(profile_->login.username); label = "Username"; break;
      case Field::Password: buffer_ = profile_->login.password; capacity_ = sizeof(profile_->login.password); label = "Password"; break;
      case Field::Domain: buffer_ = profile_->login.domain; capacity_ = sizeof(profile_->login.domain); label = "Server domain (optional)"; break;
      case Field::RadiusCa: buffer_ = profile_->ca; capacity_ = sizeof(profile_->ca); label = "RADIUS CA PEM (line with . to finish, empty to skip)"; break;
      case Field::WebCa: buffer_ = certificate_->pem; capacity_ = sizeof(certificate_->pem); label = "Website CA PEM (line with . to finish)"; break;
      case Field::Idle: return;
    }
    Serial.printf("INPUT: %s\n", label);
  }

  void nextLine() {
    if (field_ != Field::RadiusCa && field_ != Field::WebCa) {
      if (rejected_) { cancel("invalid or overlength input"); return; }
      prompt(static_cast<Field>(static_cast<int>(field_) + 1));
      return;
    }
    if (dot_ || (field_ == Field::RadiusCa && written_ == 0)) {
      buffer_[lineStart_] = '\0';
      if (rejected_ || (profile_ && !profile_->valid()) ||
          (certificate_ && !enterprise::pemText(certificate_->pem, capacity_))) {
        cancel("invalid profile or CA PEM");
        return;
      }
      const bool queued = profile_ ? saveEnterprise(std::move(profile_)) : saveWebsiteCa(std::move(certificate_));
      reset();
      Serial.println(queued ? "OUTPUT: settings queued" : "OUTPUT: settings busy or unavailable");
      return;
    }
    if (written_ < capacity_ - 1) {
      buffer_[written_++] = '\n';
      buffer_[written_] = '\0';
    }
    else rejected_ = true;
    lineStart_ = written_;
    lineChars_ = 0;
    dot_ = false;
  }

  void reset() {
    profile_.reset();
    certificate_.reset();
    buffer_ = nullptr;
    field_ = Field::Idle;
    rejected_ = false;
  }
  void cancel(const char *reason) {
    reset();
    Serial.printf("\nOUTPUT: provisioning %s\n", reason);
  }

  std::unique_ptr<enterprise::Profile> profile_;
  std::unique_ptr<WebsiteCa> certificate_;
  Field field_ = Field::Idle;
  char *buffer_ = nullptr;
  size_t capacity_ = 0, written_ = 0, lineStart_ = 0, lineChars_ = 0;
  uint32_t updated_ = 0;
  bool rejected_ = false, skipLf_ = false, dot_ = false;
};

Provision provisioning;

void printEnterpriseStatus() {
  View view;
  if (!website::view(view)) { Serial.println("OUTPUT: website status unavailable"); return; }
  Serial.printf("OUTPUT: enterprise=%s ssid=%s username_length=%u radius_ca=%s CA_validation=ON "
                "state=%s reason=%s reason_code=%u auth_failures=%u website_ca=%s settings=%s\n",
                view.enterpriseConfigured ? "set" : "unset", view.enterpriseSsid, unsigned(view.enterpriseUsernameLength),
                view.radiusCaConfigured ? "set" : "unset", view.enterprise.state, view.enterprise.reasonLabel,
                view.enterprise.reason, unsigned(view.enterprise.authFailures), view.websiteCaConfigured ? "set" : "unset",
                view.settingsPending ? "pending" : view.settingsResult[0] ? view.settingsResult : "idle");
}
}  // namespace

void expireUplinkSerial() { provisioning.expire(); }
bool uplinkSerialByte(char byte) { return provisioning.consume(byte); }

bool uplinkSerialCommand(const char *line, char terminator) {
  if (!strcmp(line, "wifi-enterprise") || !strcmp(line, "website-ca")) {
    if (!provisioning.start(!strcmp(line, "website-ca"), terminator)) Serial.println("OUTPUT: insufficient memory");
  } else if (!strcmp(line, "wifi-enterprise-status")) {
    printEnterpriseStatus();
  } else if (!strcmp(line, "wifi-enterprise-learn") || !strncmp(line, "wifi-enterprise-learn ", 22)) {
    // Probe with a throwaway identity, print the presented chain; stores nothing.
    const bool queued = requestEnterpriseLearn(line[21] ? line + 22 : "");
    Serial.println(queued ? "OUTPUT: learn queued; read the [EAP-LEARN] lines" : "OUTPUT: learn rejected: invalid SSID or busy");
  } else if (!strcmp(line, "wifi-enterprise-clear") || !strcmp(line, "website-ca-clear")) {
    const bool queued = !strcmp(line, "wifi-enterprise-clear") ? saveEnterprise(nullptr) : saveWebsiteCa(nullptr);
    Serial.println(queued ? "OUTPUT: settings queued" : "OUTPUT: settings busy or unavailable");
  } else if (!strncmp(line, "wifi-time ", 10)) {
    const char *number = line + 10;
    char *end = nullptr;
    const auto epoch = strtoull(number, &end, 10);
    const bool ok = *number >= '0' && *number <= '9' && end && !*end && setClock(epoch);
    Serial.println(ok ? "OUTPUT: clock set" : "OUTPUT: expected trusted UTC as Unix seconds");
  } else if (!strncmp(line, "wifi-ntp ", 9)) {
    const char *host = strcmp(line + 9, "clear") ? line + 9 : "";
    const bool queued = (host[0] || !strcmp(line + 9, "clear")) && saveNtpHost(host);
    Serial.println(queued ? "OUTPUT: time server queued" : "OUTPUT: wifi-ntp <host or address, 64 characters> | wifi-ntp clear");
  } else return false;
  return true;
}
}  // namespace gw::adaptive::website
#endif
