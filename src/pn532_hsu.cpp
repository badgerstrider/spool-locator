#include "pn532_hsu.h"

namespace {
constexpr uint8_t kHostToPn532 = 0xD4;
constexpr uint8_t kPn532ToHost = 0xD5;

constexpr uint8_t kCmdGetFirmwareVersion = 0x02;
constexpr uint8_t kCmdSamConfiguration = 0x14;
constexpr uint8_t kCmdRfConfiguration = 0x32;
constexpr uint8_t kCmdInListPassiveTarget = 0x4A;
}  // namespace

Pn532Hsu::Pn532Hsu(HardwareSerial& serial, int rxPin, int txPin, uint32_t baud)
    : serial_(serial), rxPin_(rxPin), txPin_(txPin), baud_(baud) {}

bool Pn532Hsu::begin() {
  serial_.begin(baud_, SERIAL_8N1, rxPin_, txPin_);
  delay(50);

  for (int attempt = 0; attempt < 5; ++attempt) {
    wakeup();
    uint32_t version = 0;
    if (getFirmwareVersion(version) && samConfig() && setPassiveRetries()) {
      Serial.printf("[pn532] found chip PN5%02X, firmware %u.%u\n",
                    (unsigned)((version >> 24) & 0xFF),
                    (unsigned)((version >> 16) & 0xFF),
                    (unsigned)((version >> 8) & 0xFF));
      return true;
    }
    delay(200);
  }
  return false;
}

bool Pn532Hsu::getFirmwareVersion(uint32_t& version) {
  if (!sendCommand(kCmdGetFirmwareVersion, nullptr, 0, 500)) {
    return false;
  }
  uint8_t buf[4];
  if (readResponse(kCmdGetFirmwareVersion, buf, sizeof(buf), 500) != 4) {
    return false;
  }
  version = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) | ((uint32_t)buf[2] << 8) | buf[3];
  return true;
}

bool Pn532Hsu::readPassiveTargetId(uint8_t* uid, uint8_t& uidLen, uint16_t timeoutMs) {
  uidLen = 0;
  // 1 target, 106 kbps type A (ISO14443A).
  const uint8_t params[] = {0x01, 0x00};
  if (!sendCommand(kCmdInListPassiveTarget, params, sizeof(params), 500)) {
    return false;
  }

  // NbTg, Tg, SENS_RES(2), SEL_RES, NFCIDLength, NFCID...
  uint8_t buf[20];
  const int n = readResponse(kCmdInListPassiveTarget, buf, sizeof(buf), timeoutMs);
  if (n < 1 || buf[0] == 0) {
    return false;  // no card in the field
  }
  if (n < 6) {
    return false;
  }
  const uint8_t idLen = buf[5];
  if (idLen == 0 || idLen > 10 || n < 6 + idLen) {
    return false;
  }
  memcpy(uid, &buf[6], idLen);
  uidLen = idLen;
  return true;
}

void Pn532Hsu::wakeup() {
  // HSU wake-up: 0x55 0x55 followed by a long run of zeros.
  static const uint8_t wake[] = {0x55, 0x55, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  serial_.write(wake, sizeof(wake));
  serial_.flush();
  delay(5);
  drainInput();
}

bool Pn532Hsu::samConfig() {
  // Normal mode, 1 s virtual-card timeout, use IRQ.
  const uint8_t params[] = {0x01, 0x14, 0x01};
  if (!sendCommand(kCmdSamConfiguration, params, sizeof(params), 500)) {
    return false;
  }
  uint8_t buf[2];
  return readResponse(kCmdSamConfiguration, buf, sizeof(buf), 500) >= 0;
}

bool Pn532Hsu::setPassiveRetries() {
  // CfgItem 0x05 (MaxRetries): MxRtyATR, MxRtyPSL, MxRtyPassiveActivation.
  // A finite passive-activation retry count makes InListPassiveTarget return "no card"
  // after a short time instead of waiting forever.
  const uint8_t params[] = {0x05, 0xFF, 0x01, 0x10};
  if (!sendCommand(kCmdRfConfiguration, params, sizeof(params), 500)) {
    return false;
  }
  uint8_t buf[2];
  return readResponse(kCmdRfConfiguration, buf, sizeof(buf), 500) >= 0;
}

bool Pn532Hsu::sendCommand(uint8_t cmd, const uint8_t* data, uint8_t len, uint16_t timeoutMs) {
  drainInput();

  const uint8_t frameLen = len + 2;  // TFI + command + data
  uint8_t sum = kHostToPn532 + cmd;
  for (uint8_t i = 0; i < len; ++i) {
    sum += data[i];
  }

  serial_.write((uint8_t)0x00);  // preamble
  serial_.write((uint8_t)0x00);  // start code
  serial_.write((uint8_t)0xFF);
  serial_.write(frameLen);
  serial_.write((uint8_t)(~frameLen + 1));  // length checksum
  serial_.write(kHostToPn532);
  serial_.write(cmd);
  if (len > 0) {
    serial_.write(data, len);
  }
  serial_.write((uint8_t)(~sum + 1));  // data checksum
  serial_.write((uint8_t)0x00);        // postamble
  serial_.flush();

  return readAck(timeoutMs);
}

bool Pn532Hsu::readAck(uint16_t timeoutMs) {
  // ACK frame: 00 00 FF 00 FF 00
  if (!waitStartCode(timeoutMs)) {
    return false;
  }
  const int len = readByte(timeoutMs);
  const int lcs = readByte(timeoutMs);
  readByte(timeoutMs);  // postamble
  return len == 0x00 && lcs == 0xFF;
}

int Pn532Hsu::readResponse(uint8_t cmd, uint8_t* buf, uint8_t bufLen, uint16_t timeoutMs) {
  if (!waitStartCode(timeoutMs)) {
    return -1;
  }
  const int len = readByte(timeoutMs);
  const int lcs = readByte(timeoutMs);
  if (len < 2 || lcs < 0 || ((len + lcs) & 0xFF) != 0) {
    return -1;
  }
  const int tfi = readByte(timeoutMs);
  const int code = readByte(timeoutMs);
  if (tfi != kPn532ToHost || code != cmd + 1) {
    return -1;
  }

  uint8_t sum = (uint8_t)(tfi + code);
  const int dataLen = len - 2;
  for (int i = 0; i < dataLen; ++i) {
    const int b = readByte(timeoutMs);
    if (b < 0) {
      return -1;
    }
    sum += (uint8_t)b;
    if (i < bufLen) {
      buf[i] = (uint8_t)b;
    }
  }
  const int dcs = readByte(timeoutMs);
  if (dcs < 0 || ((sum + dcs) & 0xFF) != 0) {
    return -1;
  }
  readByte(timeoutMs);  // postamble
  return dataLen > bufLen ? bufLen : dataLen;
}

bool Pn532Hsu::waitStartCode(uint16_t timeoutMs) {
  const uint32_t start = millis();
  int prev = -1;
  while (millis() - start < timeoutMs) {
    const int b = readByte(timeoutMs);
    if (b < 0) {
      return false;
    }
    if (prev == 0x00 && b == 0xFF) {
      return true;
    }
    prev = b;
  }
  return false;
}

int Pn532Hsu::readByte(uint16_t timeoutMs) {
  const uint32_t start = millis();
  while (!serial_.available()) {
    if (millis() - start >= timeoutMs) {
      return -1;
    }
    delay(1);
  }
  return serial_.read();
}

void Pn532Hsu::drainInput() {
  while (serial_.available()) {
    serial_.read();
  }
}
