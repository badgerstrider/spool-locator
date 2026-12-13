#pragma once

#include <Arduino.h>

// Minimal PN532 driver for HSU (UART) mode: card UIDs and NTAG NDEF reads.
class Pn532Hsu {
 public:
  Pn532Hsu(HardwareSerial& serial, int rxPin, int txPin, uint32_t baud = 115200);

  // Starts the UART, wakes the PN532 and configures it. Returns false if no PN532 answers.
  // Boot uses the full 10 attempts; later retries use fewer so the reader stays responsive.
  bool begin(int attempts = 10);

  // Reads the PN532 firmware version (IC, version, revision, support bytes).
  bool getFirmwareVersion(uint32_t& version);

  // Looks for one ISO14443A card (NTAG, MIFARE). Returns true and fills uid/uidLen if one is
  // present. Returns false when there is no card or the PN532 did not answer.
  bool readPassiveTargetId(uint8_t* uid, uint8_t& uidLen, uint16_t timeoutMs = 1000);

  // Reads the NDEF message from the NTAG (Type 2) card found by the last readPassiveTargetId.
  // Returns the message length copied into out, kNdefNone if the tag holds no NDEF message,
  // or kNdefReadError if reading failed (e.g. the tag was pulled away mid-read).
  static constexpr int kNdefNone = -1;
  static constexpr int kNdefReadError = -2;
  int readNdefMessage(uint8_t* out, size_t maxLen);

  // True when the last readPassiveTargetId got no answer from the PN532 at all (as opposed to
  // "no card"). Used to notice a PN532 that has dropped out, e.g. after a power dip.
  bool lastPollFailed() const { return lastPollFailed_; }

 private:
  bool ntagRead16(uint8_t page, uint8_t* out16);
  bool samConfig();
  bool setPassiveRetries();
  void restartUart();
  void sendWakeSequence();
  void wakeup(bool extended);
  void sendFrame(uint8_t cmd, const uint8_t* data, uint8_t len);
  bool readAck();
  int readResponse(uint8_t cmd, uint8_t* buf, uint8_t bufLen, uint16_t timeoutMs);
  int exchange(uint8_t cmd, const uint8_t* data, uint8_t len, uint8_t* buf, uint8_t bufLen,
               uint16_t timeoutMs);
  int readBytes(uint8_t* buf, size_t len, uint16_t timeoutMs);
  void drainInput();

  HardwareSerial& serial_;
  int rxPin_;
  int txPin_;
  uint32_t baud_;
  bool lastPollFailed_ = false;
  bool uartStarted_ = false;
  bool trace_ = false;
};
