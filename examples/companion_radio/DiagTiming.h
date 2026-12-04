#pragma once

// Diagnostic timing for test builds only (-D DIAG_TIMING=1).
// Without that flag, DIAG_TIME(part, stmt) is just stmt and nothing else here is compiled.
//
// With it, the time each part of the main loop takes is added up per loop pass, and
// main.cpp prints a breakdown for any pass that runs long (see diagLoopEnd() there).

#ifdef DIAG_TIMING
  #include <Arduino.h>

  enum DiagPart {
    DIAG_RADIO,     // MyMesh::loop -> BaseChatMesh::loop (radio + mesh)
    DIAG_APP,       // MyMesh::loop -> checkSerialInterface (app link, contact sending)
    DIAG_SAVE,      // MyMesh::loop -> deferred saveContacts()
    DIAG_IFACE,     // interface_manager.loop()
    DIAG_SENSORS,   // sensors.loop() (GPS)
    DIAG_SCREEN,    // ui_task.loop()
    DIAG_CLOCK,     // rtc_clock.tick()
    DIAG_BOARD,     // board.loop()
    DIAG_PART_COUNT
  };

  extern uint32_t diag_part_us[DIAG_PART_COUNT];   // microseconds per part, this loop pass

  #define DIAG_TIME(part, stmt) do { uint32_t _diag_t0 = micros(); stmt; diag_part_us[part] += micros() - _diag_t0; } while (0)
#else
  #define DIAG_TIME(part, stmt) stmt
#endif
