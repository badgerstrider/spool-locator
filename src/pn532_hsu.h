#pragma once

#include <Arduino.h>

// Minimal PN532 driver for HSU (UART) mode: just enough to read card UIDs.
class Pn532Hsu {
 public:
  Pn532Hsu(HardwareSerial& serial, int rxPin, int txPin, uint32_t baud = 115200);

  // Starts the UART, wakes the PN532 and configures it. Returns false if no PN532 answers.
  bool begin();

  // Reads the PN532 firmware version (IC, version, revision, support bytes).
  bool getFirmwareVersion(uint32_t& version);

  // Looks for one ISO14443A card (NTAG, MIFARE). Returns true and fills uid/uidLen if one is
  // present. Returns false when there is no card or the PN532 did not answer.
  bool readPassiveTargetId(uint8_t* uid, uint8_t& uidLen, uint16_t timeoutMs = 1000);

 private:
  void wakeup();
  bool samConfig();
  bool setPassiveRetries();
  bool sendCommand(uint8_t cmd, const uint8_t* data, uint8_t len, uint16_t timeoutMs);
  int readResponse(uint8_t cmd, uint8_t* buf, uint8_t bufLen, uint16_t timeoutMs);
  bool waitStartCode(uint16_t timeoutMs);
  bool readAck(uint16_t timeoutMs);
  int readByte(uint16_t timeoutMs);
  void drainInput();

  HardwareSerial& serial_;
  int rxPin_;
  int txPin_;
  uint32_t baud_;
};
