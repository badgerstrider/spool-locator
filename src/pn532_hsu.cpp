#include "pn532_hsu.h"

// The serial protocol below follows the Snapmaker U1 drybox reader firmware
// (gitlab.com/baze/snapmaker-u1-drybox-nfc-reader) step for step, because that code is proven
// to wake and talk to these PN532 boards from a cold power-up.

namespace {
constexpr uint8_t kCmdGetFirmwareVersion = 0x02;
constexpr uint8_t kCmdSamConfiguration = 0x14;
constexpr uint8_t kCmdRfConfiguration = 0x32;
constexpr uint8_t kCmdInListPassiveTarget = 0x4A;
constexpr uint8_t kCmdInDataExchange = 0x40;

constexpr uint16_t kAckTimeoutMs = 10;         // per byte; the ACK comes straight away
constexpr uint16_t kInitCmdTimeoutMs = 1000;   // first command after waking
constexpr uint16_t kCmdTimeoutMs = 800;        // normal commands
constexpr uint16_t kBootSettleMs = 250;        // after starting the UART at power-up
constexpr uint16_t kWakeSettleMs = 10;
constexpr uint8_t kSamConfigAttempts = 6;
constexpr int kTraceAttempts = 3;              // log raw bytes for the first boot attempts

void printHex(const uint8_t* data, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    Serial.printf(i ? " %02X" : "%02X", data[i]);
  }
}
}  // namespace

Pn532Hsu::Pn532Hsu(HardwareSerial& serial, int rxPin, int txPin, uint32_t baud)
    : serial_(serial), rxPin_(rxPin), txPin_(txPin), baud_(baud) {}

// ------------------------------------------------------------------ low level

int Pn532Hsu::readBytes(uint8_t* buf, size_t len, uint16_t timeoutMs) {
  size_t got = 0;
  while (got < len) {
    const uint32_t start = millis();
    int b = -1;
    do {
      b = serial_.read();
      if (b >= 0) {
        break;
      }
    } while (millis() - start < timeoutMs);
    if (b < 0) {
      return got > 0 ? static_cast<int>(got) : -1;
    }
    buf[got++] = static_cast<uint8_t>(b);
  }
  return static_cast<int>(got);
}

void Pn532Hsu::drainInput() {
  while (serial_.available()) {
    serial_.read();
  }
}

void Pn532Hsu::restartUart() {
  serial_.end();
  delay(5);
  serial_.begin(baud_, SERIAL_8N1, rxPin_, txPin_);
  delay(5);
}

// The wake-up the PN532 library uses: 0x55 0x55 0x00 0x00 0x00, nothing else.
void Pn532Hsu::sendWakeSequence() {
  static const uint8_t wake[] = {0x55, 0x55, 0x00, 0x00, 0x00};
  serial_.write(wake, sizeof(wake));
}

void Pn532Hsu::wakeup(bool extended) {
  if (extended) {
    for (int i = 0; i < 20; ++i) {
      serial_.write(static_cast<uint8_t>(0x55));
    }
  }
  sendWakeSequence();
  serial_.flush();
  delay(kWakeSettleMs);
  drainInput();  // a cold PN532 can send stray bytes while waking
}

void Pn532Hsu::sendFrame(uint8_t cmd, const uint8_t* data, uint8_t len) {
  const uint8_t frameLen = len + 2;  // TFI + command + data
  uint8_t dcs = 0xD4 + cmd;
  for (uint8_t i = 0; i < len; ++i) {
    dcs += data[i];
  }
  dcs = ~dcs + 1;

  uint8_t frame[64];
  size_t n = 0;
  frame[n++] = 0x00;
  frame[n++] = 0x00;
  frame[n++] = 0xFF;
  frame[n++] = frameLen;
  frame[n++] = ~frameLen + 1;
  frame[n++] = 0xD4;
  frame[n++] = cmd;
  for (uint8_t i = 0; i < len && n < sizeof(frame) - 2; ++i) {
    frame[n++] = data[i];
  }
  frame[n++] = dcs;
  frame[n++] = 0x00;
  for (size_t i = 0; i < n; ++i) {
    serial_.write(frame[i]);
  }
  serial_.flush();

  if (trace_) {
    Serial.printf("[pn532][trace] tx=");
    printHex(frame, n);
    Serial.println();
  }
}

bool Pn532Hsu::readAck() {
  static const uint8_t kAck[6] = {0x00, 0x00, 0xFF, 0x00, 0xFF, 0x00};
  uint8_t ack[6] = {0};
  const int n = readBytes(ack, sizeof(ack), kAckTimeoutMs);
  if (trace_) {
    if (n <= 0) {
      Serial.println("[pn532][trace] ack=nothing back");
    } else {
      Serial.printf("[pn532][trace] ack=");
      printHex(ack, n);
      Serial.println();
    }
  }
  if (n != 6) {
    return false;
  }
  return memcmp(ack, kAck, sizeof(kAck)) == 0;
}

// Reads one response frame: 00 00 FF LEN LCS D5 (cmd+1) data... DCS 00.
// Returns the number of data bytes, or -1 if nothing valid arrived.
int Pn532Hsu::readResponse(uint8_t cmd, uint8_t* buf, uint8_t bufLen, uint16_t timeoutMs) {
  uint8_t head[5];
  if (readBytes(head, 5, timeoutMs) != 5) {
    if (trace_) Serial.println("[pn532][trace] rx=no response");
    return -1;
  }
  if (head[0] != 0x00 || head[1] != 0x00 || head[2] != 0xFF ||
      static_cast<uint8_t>(head[3] + head[4]) != 0x00 || head[3] < 2) {
    if (trace_) {
      Serial.printf("[pn532][trace] rx=bad header ");
      printHex(head, 5);
      Serial.println();
    }
    return -1;
  }
  const uint8_t dataLen = head[3] - 2;
  uint8_t code[2];
  if (readBytes(code, 2, timeoutMs) != 2 || code[0] != 0xD5 || code[1] != cmd + 1) {
    if (trace_) Serial.println("[pn532][trace] rx=wrong response code");
    return -1;
  }
  uint8_t data[255];
  if (dataLen > 0 && readBytes(data, dataLen, timeoutMs) != dataLen) {
    return -1;
  }
  uint8_t tail[2];
  if (readBytes(tail, 2, timeoutMs) != 2) {
    return -1;
  }
  uint8_t sum = 0xD5 + code[1];
  for (uint8_t i = 0; i < dataLen; ++i) {
    sum += data[i];
  }
  if (static_cast<uint8_t>(sum + tail[0]) != 0x00 || tail[1] != 0x00) {
    if (trace_) Serial.println("[pn532][trace] rx=bad checksum");
    return -1;
  }
  if (trace_) {
    Serial.printf("[pn532][trace] rx=");
    printHex(data, dataLen);
    Serial.println();
  }
  const uint8_t n = dataLen > bufLen ? bufLen : dataLen;
  memcpy(buf, data, n);
  return n;
}

int Pn532Hsu::exchange(uint8_t cmd, const uint8_t* data, uint8_t len, uint8_t* buf, uint8_t bufLen,
                       uint16_t timeoutMs) {
  drainInput();
  sendFrame(cmd, data, len);
  if (!readAck()) {
    return -1;
  }
  return readResponse(cmd, buf, bufLen, timeoutMs);
}

// ------------------------------------------------------------------ setup

bool Pn532Hsu::getFirmwareVersion(uint32_t& version) {
  uint8_t buf[24];
  if (exchange(kCmdGetFirmwareVersion, nullptr, 0, buf, sizeof(buf), kInitCmdTimeoutMs) < 4) {
    return false;
  }
  version = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) | ((uint32_t)buf[2] << 8) | buf[3];
  return true;
}

bool Pn532Hsu::samConfig() {
  // Normal mode, 1 s virtual-card timeout, use IRQ. Any valid reply counts as success.
  const uint8_t params[] = {0x01, 0x14, 0x01};
  uint8_t buf[16];
  return exchange(kCmdSamConfiguration, params, sizeof(params), buf, sizeof(buf), kCmdTimeoutMs) >= 0;
}

bool Pn532Hsu::setPassiveRetries() {
  // MaxRetries: a finite passive-activation retry count makes InListPassiveTarget answer
  // "no card" quickly instead of searching forever.
  const uint8_t params[] = {0x05, 0xFF, 0x01, 0x10};
  uint8_t buf[16];
  return exchange(kCmdRfConfiguration, params, sizeof(params), buf, sizeof(buf), kCmdTimeoutMs) >= 0;
}

bool Pn532Hsu::begin(int attempts) {
  const bool boot = !uartStarted_;
  if (boot) {
    serial_.begin(baud_, SERIAL_8N1, rxPin_, txPin_);
    uartStarted_ = true;
    delay(kBootSettleMs);
    drainInput();
    wakeup(false);
  }

  const int kAttempts = attempts < 1 ? 1 : attempts;
  for (int attempt = 1; attempt <= kAttempts; ++attempt) {
    trace_ = boot && attempt <= kTraceAttempts;
    if (trace_) {
      Serial.printf("[pn532][trace] attempt %d\n", attempt);
    }
    restartUart();
    drainInput();
    sendWakeSequence();  // no pause: the command frame follows straight away

    uint32_t version = 0;
    if (getFirmwareVersion(version)) {
      trace_ = false;
      bool samOk = false;
      for (int i = 1; i <= kSamConfigAttempts && !samOk; ++i) {
        samOk = samConfig();
        if (!samOk) {
          restartUart();
          wakeup(false);
        }
      }
      if (!samOk) {
        Serial.println("[pn532] SAMConfiguration failed, continuing anyway");
      }
      if (!setPassiveRetries()) {
        Serial.println("[pn532] couldn't set the tag search limit, continuing anyway");
      }
      Serial.printf("[pn532] found chip PN5%02X, firmware %u.%u (attempt %d)\n",
                    (unsigned)((version >> 24) & 0xFF),
                    (unsigned)((version >> 16) & 0xFF),
                    (unsigned)((version >> 8) & 0xFF), attempt);
      return true;
    }

    trace_ = false;
    Serial.printf("[pn532] no answer (attempt %d of %d)\n", attempt, kAttempts);
    wakeup(false);
    delay(kWakeSettleMs + 300);
  }
  return false;
}

// ------------------------------------------------------------------ tags

bool Pn532Hsu::readPassiveTargetId(uint8_t* uid, uint8_t& uidLen, uint16_t timeoutMs) {
  uidLen = 0;
  // 1 target, 106 kbps type A (ISO14443A).
  const uint8_t params[] = {0x01, 0x00};
  uint8_t buf[64];
  const int n = exchange(kCmdInListPassiveTarget, params, sizeof(params), buf, sizeof(buf), timeoutMs);
  lastPollFailed_ = n < 0;
  if (n < 1 || buf[0] == 0) {
    return false;  // no answer, or no card in the field
  }
  // NbTg, Tg, SENS_RES(2), SEL_RES, NFCIDLength, NFCID...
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
  uint8_t buf[32];
  const int n = exchange(kCmdInDataExchange, params, sizeof(params), buf, sizeof(buf), kCmdTimeoutMs);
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

