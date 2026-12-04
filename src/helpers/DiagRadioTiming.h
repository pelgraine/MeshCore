#pragma once

// Radio loop timing for test builds only (-D DIAG_TIMING=1).
// Without that flag, the macros below do nothing (DIAG_RTIME(part, stmt) is just stmt).
//
// With it, the time each part of Dispatcher::loop() takes is added up per main loop pass,
// and examples/companion_radio/main.cpp prints them for any pass that runs long.
// These parts all sit inside the "radio" figure of examples/companion_radio/DiagTiming.h.

#ifdef DIAG_TIMING
  #include <Arduino.h>

  enum DiagRadioPart {
    DIAG_R_CALIB,     // Dispatcher::loop: noise floor calibration trigger
    DIAG_R_LOOP,      // Dispatcher::loop: _radio->loop() (noise floor sampling)
    DIAG_R_IRQ,       //   within it: isReceivingPacket() (reads the radio's IRQ status)
    DIAG_R_RSSI,      //   within it: getCurrentRSSI() (reads the radio's signal level)
    DIAG_R_RXMODE,    // Dispatcher::loop: isInRecvMode() and the stuck-out-of-Rx check
    DIAG_R_OUTBOUND,  // Dispatcher::loop: waiting for a send to finish
    DIAG_R_AGC,       // Dispatcher::loop: AGC reset
    DIAG_R_INBOUND,   // Dispatcher::loop: delayed inbound packet queue
    DIAG_R_RECV,      // Dispatcher::checkRecv()
    DIAG_R_SEND,      // Dispatcher::checkSend()
    DIAG_R_PART_COUNT
  };

  extern uint32_t diag_radio_us[DIAG_R_PART_COUNT];   // microseconds per part, this loop pass

  // DIAG_RSTART() starts a stopwatch; each DIAG_RLAP(part) adds the time since the last
  // start or lap to that part, then carries on timing from there.
  #define DIAG_RSTART()           uint32_t _diag_rt = micros()
  #define DIAG_RLAP(part)         do { uint32_t _diag_rn = micros(); diag_radio_us[part] += _diag_rn - _diag_rt; _diag_rt = _diag_rn; } while (0)
  #define DIAG_RTIME(part, stmt)  do { uint32_t _diag_r0 = micros(); stmt; diag_radio_us[part] += micros() - _diag_r0; } while (0)
#else
  #define DIAG_RSTART()           do { } while (0)
  #define DIAG_RLAP(part)         do { } while (0)
  #define DIAG_RTIME(part, stmt)  stmt
#endif
