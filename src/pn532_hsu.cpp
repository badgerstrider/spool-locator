#include "pn532_hsu.h"

#include <utility>

namespace {
constexpr uint8_t kHostToPn532 = 0xD4;
constexpr uint8_t kPn532ToHost = 0xD5;

constexpr uint8_t kCmdGetFirmwareVersion = 0x02;
constexpr uint8_t kCmdSamConfiguration = 0x14;
constexpr uint8_t kCmdRfConfiguration = 0x32;
constexpr uint8_t kCmdInListPassiveTarget = 0x4A;
constexpr uint8_t kCmdInDataExchange = 0x40;
}  // namespace

Pn532Hsu::Pn532Hsu(HardwareSerial& serial, int rxPin, int txPin, uint32_t baud)
    : serial_(serial), rxPin_(rxPin), txPin_(txPin), baud_(baud) {}

bool Pn532Hsu::tryConnect(int attempts) {
  const int kAttempts = attempts < 1 ? 1 : attempts;
  for (int attempt = 1; attempt <= kAttempts; ++attempt) {
    // Same per-attempt sequence as the drybox reader firmware, which works on this hardware:
    // restart the UART, send the short wake-up preamble, then ask for the firmware version.
    if (attempt > 1) {
      serial_.end();
      delay(5);
      serial_.begin(baud_, SERIAL_8N1, rxPin_, txPin_);
      delay(5);
    }
    drainInput();
    wakeup(attempt > 3);
    uint32_t version = 0;
    if (getFirmwareVersion(version) && samConfig() && setPassiveRetries()) {
      Serial.printf("[pn532] found chip PN5%02X, firmware %u.%u (attempt %d)\n",
                    (unsigned)((version >> 24) & 0xFF),
                    (unsigned)((version >> 16) & 0xFF),
                    (unsigned)((version >> 8) & 0xFF), attempt);
      return true;
    }
    Serial.printf("[pn532] no answer (attempt %d of %d)\n", attempt, kAttempts);
    delay(300);
  }
  return false;
}

// Reports whether anything is holding each signal wire high. An idle UART line sits high, so a
// powered PN532 in HSU mode holds the ESP's RX pin (its TX) high. LOW means nothing is driving it.
void Pn532Hsu::lineCheck() {
  pinMode(rxPin_, INPUT_PULLDOWN);
  pinMode(txPin_, INPUT_PULLDOWN);
  delay(5);
  const int rx = digitalRead(rxPin_);
  const int tx = digitalRead(txPin_);
  Serial.printf("[pn532] line check: GPIO%d (from PN532 TX/SDA) reads %s, GPIO%d (to PN532 RX/SCL) reads %s\n",
                rxPin_, rx ? "HIGH" : "LOW", txPin_, tx ? "HIGH" : "LOW");
  if (!rx) {
    Serial.printf("[pn532]   GPIO%d is LOW: nothing is driving it. Check that wire's joints at both ends,\n"
                  "[pn532]   that the PN532 is powered, and that its switches are on HSU.\n", rxPin_);
  }
}

// Sends one GetFirmwareVersion frame and prints whatever bytes come back, so the log shows
// whether the PN532 is silent, sending garbage, or answering.
void Pn532Hsu::rawProbe(const char* label) {
  wakeup(true);
  drainInput();
  static const uint8_t frame[] = {0x00, 0x00, 0xFF, 0x02, 0xFE, 0xD4, 0x02, 0x2A, 0x00};
  serial_.write(frame, sizeof(frame));
  serial_.flush();
  uint8_t got[24];
  int n = 0;
  const uint32_t start = millis();
  while (millis() - start < 300 && n < (int)sizeof(got)) {
    if (serial_.available()) {
      got[n++] = (uint8_t)serial_.read();
    }
  }
  Serial.printf("[pn532] raw test (%s): %d byte%s back", label, n, n == 1 ? "" : "s");
  for (int i = 0; i < n; ++i) {
    Serial.printf(" %02X", got[i]);
  }
  Serial.println(n == 0 ? " - the PN532 sent nothing" : "");
}

bool Pn532Hsu::begin(int attempts) {
  // Start the UART once and leave it running; later retries reuse it.
  if (!uartStarted_) {
    lineCheck();
    serial_.begin(baud_, SERIAL_8N1, rxPin_, txPin_);
    uartStarted_ = true;
    delay(250);  // let the PN532 finish starting up
  }
  drainInput();

  if (tryConnect(attempts)) {
    return true;
  }
  if (attempts < 10 || triedSwap_) {
    return false;  // quick retries from the main loop: no diagnostics each time
  }

  // Boot only: work out why, and check whether the TX/RX wires are simply crossed the other way.
  triedSwap_ = true;
  rawProbe("as wired");
  Serial.println("[pn532] trying with TX and RX swapped...");
  std::swap(rxPin_, txPin_);
  serial_.end();
  delay(5);
  serial_.begin(baud_, SERIAL_8N1, rxPin_, txPin_);
  delay(5);
  if (tryConnect(3)) {
    Serial.println("[pn532] works with TX/RX swapped: this board's TX/RX are the other way round. "
                   "The reader will keep using the swapped pins, no rewiring needed.");
    return true;
  }
  rawProbe("swapped");
  std::swap(rxPin_, txPin_);
  serial_.end();
  delay(5);
  serial_.begin(baud_, SERIAL_8N1, rxPin_, txPin_);
  return false;
}

bool Pn532Hsu::getFirmwareVersion(uint32_t& version) {
  if (!sendCommand(kCmdGetFirmwareVersion, nullptr, 0, 1000)) {
    return false;
  }
  uint8_t buf[4];
  if (readResponse(kCmdGetFirmwareVersion, buf, sizeof(buf), 1000) != 4) {
    return false;
  }
  version = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) | ((uint32_t)buf[2] << 8) | buf[3];
  return true;
}

bool Pn532Hsu::readPassiveTargetId(uint8_t* uid, uint8_t& uidLen, uint16_t timeoutMs) {
  uidLen = 0;
  // 1 target, 106 kbps type A (ISO14443A).
  const uint8_t params[] = {0x01, 0x00};
  lastPollFailed_ = true;
  if (!sendCommand(kCmdInListPassiveTarget, params, sizeof(params), 500)) {
    return false;
  }

  // NbTg, Tg, SENS_RES(2), SEL_RES, NFCIDLength, NFCID...
  uint8_t buf[20];
  const int n = readResponse(kCmdInListPassiveTarget, buf, sizeof(buf), timeoutMs);
  if (n < 0) {
    return false;  // no answer
  }
  lastPollFailed_ = false;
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

bool Pn532Hsu::ntagRead16(uint8_t page, uint8_t* out16) {
  // InDataExchange to target 1 with the NTAG READ command (0x30): returns 4 pages = 16 bytes.
  const uint8_t params[] = {0x01, 0x30, page};
  if (!sendCommand(kCmdInDataExchange, params, sizeof(params), 500)) {
    return false;
  }
  uint8_t buf[20];
  const int n = readResponse(kCmdInDataExchange, buf, sizeof(buf), 500);
  if (n < 17 || (buf[0] & 0x3F) != 0) {  // buf[0] is the PN532 status byte
    return false;
  }
  memcpy(out16, &buf[1], 16);
  return true;
}

int Pn532Hsu::readNdefMessage(uint8_t* out, size_t maxLen) {
  // NTAG user memory starts at page 4 and holds a sequence of TLV blocks.
  uint8_t mem[528];
  size_t have = 0;
  auto ensure = [&](size_t needed) -> bool {
    while (have < needed) {
      if (have + 16 > sizeof(mem)) {
        return false;
      }
      if (!ntagRead16(static_cast<uint8_t>(4 + have / 4), mem + have)) {
        return false;
      }
      have += 16;
    }
    return true;
  };

  size_t pos = 0;
  while (pos < sizeof(mem)) {
    if (!ensure(pos + 1)) {
      return kNdefReadError;
    }
    const uint8_t type = mem[pos];
    if (type == 0x00) {  // NULL TLV
      ++pos;
      continue;
    }
    if (type == 0xFE) {  // terminator: no NDEF message found
      return kNdefNone;
    }
    if (!ensure(pos + 2)) {
      return kNdefReadError;
    }
    size_t len = mem[pos + 1];
    size_t header = 2;
    if (len == 0xFF) {  // 3-byte length format
      if (!ensure(pos + 4)) {
        return kNdefReadError;
      }
      len = (static_cast<size_t>(mem[pos + 2]) << 8) | mem[pos + 3];
      header = 4;
    }
    if (type == 0x03) {  // NDEF message TLV
      if (len == 0) {
        return kNdefNone;
      }
      if (len > maxLen || !ensure(pos + header + len)) {
        return kNdefReadError;
      }
      memcpy(out, mem + pos + header, len);
      return static_cast<int>(len);
    }
    pos += header + len;  // skip lock/memory control or proprietary TLVs
  }
  return kNdefNone;
}

void Pn532Hsu::wakeup(bool extended) {
  // HSU wake-up: 0x55 0x55 then a few zeros, followed IMMEDIATELY by the first command frame
  // (the caller sends it next). A PN532 coming out of power-down only stays awake if a command
  // follows straight away; pausing here, even 5-10 ms, let it fall back asleep, so a reader
  // fresh from power-up never answered. A longer run of 0x55 first on later attempts.
  if (extended) {
    static const uint8_t pre[] = {0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55};
    serial_.write(pre, sizeof(pre));
  }
  static const uint8_t wake[] = {0x55, 0x55, 0x00, 0x00, 0x00};
  serial_.write(wake, sizeof(wake));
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
