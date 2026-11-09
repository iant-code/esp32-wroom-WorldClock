// =============================================================================
// Diagnostics — persistent reboot/crash history retrievable over the network.
//
//   http://worldclock.local/          status, boot history, crash backtraces,
//                                     recent event log (plain text)
//   http://worldclock.local/coredump  raw ELF core dump of the last crash
//   curl -X POST http://worldclock.local/clear   wipe history + core dump
//   curl -X POST -d password=... http://worldclock.local/wifi/reset
//                                     erase saved WiFi, reboot into portal
//
// Firmware updates over WiFi:  pio run -e ota -t upload
// =============================================================================
#pragma once
#include <Arduino.h>

// Call first thing in setup(), before anything that might crash.
void diagBegin();

// Call once WiFi is connected (starts HTTP server + mDNS).
void diagStartServer();

// Call every pass through loop().
void diagLoop();

// printf-style event, kept in RTC RAM across resets and echoed to Serial.
void diagLog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// Deliberate restart that records *why* before rebooting.
[[noreturn]] void diagRestart(const char* cause);
