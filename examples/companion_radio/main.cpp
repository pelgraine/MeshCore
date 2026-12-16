#include <Arduino.h>   // needed for PlatformIO
#include <Mesh.h>
#include "MyMesh.h"
#include "DiagTiming.h"
#include <helpers/DiagRadioTiming.h>

// Believe it or not, this std C function is busted on some platforms!
static uint32_t _atoi(const char* sp) {
  uint32_t n = 0;
  while (*sp && *sp >= '0' && *sp <= '9') {
    n *= 10;
    n += (*sp++ - '0');
  }
  return n;
}

// interface manager
#include <helpers/MultiSerialInterface.h>
#if defined(SCREEN_OFF_POWER_SAVE) && defined(ESP32)
  #include "esp_pm.h"   // screen-off power saving, see the end of loop()
#endif
MultiSerialInterface interface_manager;

// include bluetooth interface
#if defined(BLE_PIN_CODE)
  #ifdef ESP32
    // include esp32 bluetooth interface
    #include <helpers/esp32/SerialBLEInterface.h>
    SerialBLEInterface bluetooth_interface;
  #elif defined(NRF52_PLATFORM)
    // include nrf52 bluetooth interface
    #include <helpers/nrf52/SerialBLEInterface.h>
    SerialBLEInterface bluetooth_interface;
  #elif defined(RP2040_PLATFORM)
    // include rp2040 (Pico W / CYW43) bluetooth interface
    #include <helpers/rp2040/SerialBLEInterface.h>
    SerialBLEInterface bluetooth_interface;
  #else
    #error "SerialBLEInterface is not defined for this platform"
  #endif
#endif

// include wifi interface
#ifdef ENABLE_WIFI_INTERFACE
  #ifndef WIFI_SSID
    #define WIFI_SSID ""
  #endif
  #ifndef WIFI_PWD
    #define WIFI_PWD ""
  #endif
  #ifndef TCP_PORT
    #define TCP_PORT 5000
  #endif
  #ifndef WIFI_RETRY_INTERVAL
    #if defined(RP2040_PLATFORM)
      #define WIFI_RETRY_INTERVAL 30000   // each attempt blocks loop(), so retry less often
    #else
      #define WIFI_RETRY_INTERVAL 10000   // millis between reconnect attempts
    #endif
  #endif
  #ifndef WIFI_RETRY_TIMEOUT
    #define WIFI_RETRY_TIMEOUT 5000     // RP2040: cap on how long one join may block loop()
  #endif
  #if defined(ESP32) || defined(RP2040_PLATFORM)
    #include <helpers/wifi/SerialWifiInterface.h>
    SerialWifiInterface wifi_interface;
  #else
    #error "SerialWifiInterface is not defined for this platform"
  #endif
#endif

// include usb interface
#if defined(ENABLE_USB_INTERFACE)
  #include <helpers/ArduinoSerialInterface.h>
  ArduinoSerialInterface usb_serial_interface;
#endif

// include ethernet interface
#if defined(ETHERNET_ENABLED)
  #include <helpers/ethernet/EthernetInterface.h>
  ETHERNET_CLASS ethernet_interface;
#endif

// include hardware serial interface
#if defined(SERIAL_RX)
  #include <helpers/ArduinoSerialInterface.h>
  ArduinoSerialInterface hardware_serial_interface;
  HardwareSerial companion_serial(1);
#endif

// platform file system
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  #include <InternalFileSystem.h>
  #if defined(QSPIFLASH)
    #include <CustomLFS_QSPIFlash.h>
    DataStore store(InternalFS, QSPIFlash, rtc_clock);
  #else
    #if defined(EXTRAFS)
      #include <CustomLFS.h>
      CustomLFS ExtraFS(0xD4000, 0x19000, 128);
      DataStore store(InternalFS, ExtraFS, rtc_clock);
    #else
      DataStore store(InternalFS, rtc_clock);
    #endif
  #endif
#elif defined(RP2040_PLATFORM)
  #include <LittleFS.h>
  DataStore store(LittleFS, rtc_clock);
#elif defined(ESP32)
  #include <LittleFS.h>
  DataStore store(LittleFS, rtc_clock);
#endif

#if defined(ESP32) && defined(SD_SETTINGS_BACKUP)
// ---------------------------------------------------------------------------
// SD card settings backup / restore, ported from Meck's companion firmware.
// Enabled per build with -D SD_SETTINGS_BACKUP=1 (and SD_BACKUP_DIR).
//
// The SD card shares the radio's SPI bus, so it is mounted on the radio's own
// SPIClass (getRadioSPI() in the variant's target.cpp). Mounting it on a
// separate SPIClass would take over the shared pins and stop the radio.
//
// Logging uses MESH_DEBUG_PRINTLN, not Serial, because on USB companion builds
// Serial carries the companion protocol.
// ---------------------------------------------------------------------------
#include <SD.h>

#ifndef SD_BACKUP_DIR
  #define SD_BACKUP_DIR "/meshcore"
#endif

static bool sdCardReady = false;

// Copies a file byte-for-byte between two filesystem objects.
// Works across LittleFS <-> SD because both use the Arduino File API.
// Returns false if either file can't be opened or a write comes up short.
static bool copyFile(fs::FS& srcFS, const char* srcPath,
                     fs::FS& dstFS, const char* dstPath) {
  File src = srcFS.open(srcPath, "r");
  if (!src) return false;
  File dst = dstFS.open(dstPath, "w", true);
  if (!dst) { src.close(); return false; }

  uint8_t buf[128];
  bool ok = true;
  while (ok && src.available()) {
    int n = src.read(buf, sizeof(buf));
    if (n > 0 && dst.write(buf, n) != (size_t)n) ok = false;
  }
  src.close();
  dst.close();
  return ok;
}

// Mounts the SD card on the radio's SPI bus. Call after radio_init().
static void mountSDCard() {
  // Deselect both devices on the shared bus before SD init.
  pinMode(SDCARD_CS, OUTPUT);
  digitalWrite(SDCARD_CS, HIGH);
  pinMode(P_LORA_NSS, OUTPUT);
  digitalWrite(P_LORA_NSS, HIGH);

  // SD cards need 74+ SPI clock cycles after power stabilisation before
  // accepting CMD0.
  delay(100);

  // Some SD cards are slow to initialise: three attempts.
  for (int attempt = 0; attempt < 3 && !sdCardReady; attempt++) {
    if (attempt > 0) {
      digitalWrite(SDCARD_CS, HIGH);   // Ensure CS released between retries
      delay(250);
      MESH_DEBUG_PRINTLN("SD card retry %d/3", attempt + 1);
    }
    sdCardReady = SD.begin(SDCARD_CS, getRadioSPI(), 4000000);
  }
  if (sdCardReady) {
    MESH_DEBUG_PRINTLN("SD card mounted");
  } else {
    MESH_DEBUG_PRINTLN("SD card not available");
  }
}

// Backup prefs, channels, identity and contacts from LittleFS to SD card.
// Returns false if the card isn't mounted or any file fails to copy.
// Files missing from LittleFS are skipped and don't count as a failure.
static bool backupSettingsToSD() {
  if (!sdCardReady) return false;

  bool ok = true;

  if (!SD.exists("/meshcore")) SD.mkdir("/meshcore");
  if (!SD.exists(SD_BACKUP_DIR)) SD.mkdir(SD_BACKUP_DIR);

  if (LittleFS.exists("/prefs.json")) {
    ok = copyFile(LittleFS, "/prefs.json", SD, SD_BACKUP_DIR "/prefs.json") && ok;
  }
  if (LittleFS.exists("/channels2")) {
    ok = copyFile(LittleFS, "/channels2", SD, SD_BACKUP_DIR "/channels.bin") && ok;
  }
  if (LittleFS.exists("/identity/_main.id")) {
    if (!SD.exists(SD_BACKUP_DIR "/identity")) SD.mkdir(SD_BACKUP_DIR "/identity");
    ok = copyFile(LittleFS, "/identity/_main.id", SD, SD_BACKUP_DIR "/identity/_main.id") && ok;
  }
  if (LittleFS.exists("/contacts3")) {
    ok = copyFile(LittleFS, "/contacts3", SD, SD_BACKUP_DIR "/contacts.bin") && ok;
  }

  digitalWrite(SDCARD_CS, HIGH);  // Release SD CS
  if (ok) {
    MESH_DEBUG_PRINTLN("Settings backed up to SD");
  } else {
    MESH_DEBUG_PRINTLN("SD backup: a file failed to copy");
  }
  return ok;
}

// Restore prefs, channels, identity and contacts from SD card to LittleFS,
// each only if LittleFS is missing it (e.g. after a fresh flash).
// Returns true if anything was restored.
static bool restoreSettingsFromSD() {
  if (!sdCardReady) return false;

  bool restored = false;

  // DataStore::loadPrefs() reads /prefs.json, or converts the older
  // /new_prefs, so only restore when neither is present.
  if (!LittleFS.exists("/prefs.json") && !LittleFS.exists("/new_prefs")
      && SD.exists(SD_BACKUP_DIR "/prefs.json")) {
    if (copyFile(SD, SD_BACKUP_DIR "/prefs.json", LittleFS, "/prefs.json")) {
      MESH_DEBUG_PRINTLN("Restored prefs from SD");
      restored = true;
    }
  }

  if (!LittleFS.exists("/channels2") && SD.exists(SD_BACKUP_DIR "/channels.bin")) {
    if (copyFile(SD, SD_BACKUP_DIR "/channels.bin", LittleFS, "/channels2")) {
      MESH_DEBUG_PRINTLN("Restored channels from SD");
      restored = true;
    }
  }

  // Identity - keeps the same device public key across reflashes
  if (!LittleFS.exists("/identity/_main.id") && SD.exists(SD_BACKUP_DIR "/identity/_main.id")) {
    LittleFS.mkdir("/identity");
    if (copyFile(SD, SD_BACKUP_DIR "/identity/_main.id", LittleFS, "/identity/_main.id")) {
      MESH_DEBUG_PRINTLN("Restored identity from SD");
      restored = true;
    }
  }

  if (!LittleFS.exists("/contacts3") && SD.exists(SD_BACKUP_DIR "/contacts.bin")) {
    if (copyFile(SD, SD_BACKUP_DIR "/contacts.bin", LittleFS, "/contacts3")) {
      MESH_DEBUG_PRINTLN("Restored contacts from SD");
      restored = true;
    }
  }

  digitalWrite(SDCARD_CS, HIGH);
  return restored;
}

// On-demand backup for the home screen's SD backup tile (ui-new/UITask.cpp).
// If no card was found at boot, tries to mount it again first.
// Returns 1 = saved, 0 = no SD card, -1 = a file failed to copy.
int sdSettingsBackupNow() {
  if (!sdCardReady) mountSDCard();
  if (!sdCardReady) return 0;
  return backupSettingsToSD() ? 1 : -1;
}
#endif

/* GLOBAL OBJECTS */
#ifdef DISPLAY_CLASS
  #include "UITask.h"
  UITask ui_task(&board, &interface_manager);
#endif

#ifdef CYD_LINK
  #include "CydLink.h"   // ESP-NOW link to a CYD touch screen (ui-new/CydLink.cpp)
#endif

StdRNG fast_rng;
SimpleMeshTables tables;
MyMesh the_mesh(radio_driver, fast_rng, rtc_clock, tables, store);

/* END GLOBAL OBJECTS */

#ifdef DIAG_TIMING
// ---------------------------------------------------------------------------
// Test-build diagnostics (-D DIAG_TIMING=1): a start-up step log and loop timing,
// printed on USB serial. Not compiled into any other build.
//
// On boards whose USB serial is the ESP32-S3's own USB port, anything printed
// before the computer has the port open is lost, and every reset drops the
// connection. So the start-up log is also kept in memory, and a separate task
// re-prints it every 2 seconds until setup() finishes (forever, if start-up stops).
// ---------------------------------------------------------------------------
#include <esp_system.h>
#include <stdarg.h>

uint32_t diag_part_us[DIAG_PART_COUNT];
uint32_t diag_radio_us[DIAG_R_PART_COUNT];   // parts of the radio figure (DiagRadioTiming.h)
int16_t diag_radio_first_status = 0;  // set by CustomLR2021::std_init() in DIAG_TIMING builds:
int16_t diag_radio_init_status = 0;   //   first begin() attempt, and the final result

static char diag_log[1536];
static volatile size_t diag_log_len = 0;
static char diag_last_step[64] = "start";
static volatile uint32_t diag_last_step_ms = 0;
static volatile bool diag_setup_done = false;

static const char* diagResetReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_EXT:       return "external reset pin";
    case ESP_RST_SW:        return "software restart";
    case ESP_RST_PANIC:     return "crash (panic)";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "task watchdog";
    case ESP_RST_WDT:       return "other watchdog";
    case ESP_RST_DEEPSLEEP: return "wake from deep sleep";
    case ESP_RST_BROWNOUT:  return "brownout (supply voltage dropped)";
    case ESP_RST_SDIO:      return "SDIO";
    default:                return "unknown";
  }
}

// Records one start-up step: prints it now and adds it to the in-memory log.
static void diagStepf(const char* fmt, ...) {
  char step[64];
  va_list args;
  va_start(args, fmt);
  vsnprintf(step, sizeof(step), fmt, args);
  va_end(args);

  uint32_t now = millis();
  strncpy(diag_last_step, step, sizeof(diag_last_step) - 1);
  diag_last_step[sizeof(diag_last_step) - 1] = 0;
  diag_last_step_ms = now;

  size_t len = diag_log_len;
  int n = snprintf(&diag_log[len], sizeof(diag_log) - len, "  %6lu ms  %s\n", (unsigned long)now, step);
  if (n > 0 && len + n < sizeof(diag_log)) diag_log_len = len + n;

  Serial.printf("[diag] %lu ms: %s\n", (unsigned long)now, step);
}
#define DIAG_STEP(...) diagStepf(__VA_ARGS__)

static void diagPrintStartupLog() {
  Serial.printf("[diag] start-up log (reset reason: %s):\n", diagResetReason());
  Serial.write((const uint8_t*)diag_log, diag_log_len);
}

// Re-prints the start-up log every 2 s until setup() finishes.
static void diagWatcherTask(void*) {
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(2000));
    if (diag_setup_done) break;
    Serial.printf("[diag] %lu ms: start-up not finished, last step: %s (at %lu ms)\n",
                  (unsigned long)millis(), diag_last_step, (unsigned long)diag_last_step_ms);
    diagPrintStartupLog();
  }
  vTaskDelete(NULL);
}

// Loop timing: a breakdown for any loop pass over DIAG_SLOW_PASS_US, plus a summary
// every DIAG_SUMMARY_MS. Parts are timed with DIAG_TIME() (DiagTiming.h).
#define DIAG_SLOW_PASS_US  100000UL   // 100 ms
#define DIAG_SUMMARY_MS     10000UL   // 10 s

static uint32_t diag_pass_start_us = 0;
static uint32_t diag_window_start_ms = 0;
static uint32_t diag_window_passes = 0;
static uint32_t diag_window_max_us = 0;
static uint64_t diag_window_total_us = 0;

static void diagLoopStart() {
  diag_pass_start_us = micros();
  memset(diag_part_us, 0, sizeof(diag_part_us));
  memset(diag_radio_us, 0, sizeof(diag_radio_us));
}

static void diagLoopEnd() {
  uint32_t pass_us = micros() - diag_pass_start_us;

  if (pass_us >= DIAG_SLOW_PASS_US) {
    uint32_t parts_us = 0;
    for (int i = 0; i < DIAG_PART_COUNT; i++) parts_us += diag_part_us[i];
    uint32_t other_us = (pass_us > parts_us) ? pass_us - parts_us : 0;
    Serial.printf("[diag] slow loop pass %lu ms: radio %lu, app %lu, save %lu, iface %lu, gps %lu, screen %lu, clock %lu, board %lu, other %lu (ms)\n",
                  (unsigned long)(pass_us / 1000),
                  (unsigned long)(diag_part_us[DIAG_RADIO] / 1000),
                  (unsigned long)(diag_part_us[DIAG_APP] / 1000),
                  (unsigned long)(diag_part_us[DIAG_SAVE] / 1000),
                  (unsigned long)(diag_part_us[DIAG_IFACE] / 1000),
                  (unsigned long)(diag_part_us[DIAG_SENSORS] / 1000),
                  (unsigned long)(diag_part_us[DIAG_SCREEN] / 1000),
                  (unsigned long)(diag_part_us[DIAG_CLOCK] / 1000),
                  (unsigned long)(diag_part_us[DIAG_BOARD] / 1000),
                  (unsigned long)(other_us / 1000));
    Serial.printf("[diag]   radio parts: calib %lu, sampling %lu (irq %lu, rssi %lu), rx-mode %lu, send-wait %lu, agc %lu, inbound %lu, receive %lu, send %lu (ms)\n",
                  (unsigned long)(diag_radio_us[DIAG_R_CALIB] / 1000),
                  (unsigned long)(diag_radio_us[DIAG_R_LOOP] / 1000),
                  (unsigned long)(diag_radio_us[DIAG_R_IRQ] / 1000),
                  (unsigned long)(diag_radio_us[DIAG_R_RSSI] / 1000),
                  (unsigned long)(diag_radio_us[DIAG_R_RXMODE] / 1000),
                  (unsigned long)(diag_radio_us[DIAG_R_OUTBOUND] / 1000),
                  (unsigned long)(diag_radio_us[DIAG_R_AGC] / 1000),
                  (unsigned long)(diag_radio_us[DIAG_R_INBOUND] / 1000),
                  (unsigned long)(diag_radio_us[DIAG_R_RECV] / 1000),
                  (unsigned long)(diag_radio_us[DIAG_R_SEND] / 1000));
  }

  diag_window_passes++;
  diag_window_total_us += pass_us;
  if (pass_us > diag_window_max_us) diag_window_max_us = pass_us;

  uint32_t now = millis();
  if (now - diag_window_start_ms >= DIAG_SUMMARY_MS) {
    Serial.printf("[diag] last %lu s: %lu loop passes, average %lu us, longest %lu ms\n",
                  (unsigned long)((now - diag_window_start_ms) / 1000),
                  (unsigned long)diag_window_passes,
                  (unsigned long)(diag_window_total_us / diag_window_passes),
                  (unsigned long)(diag_window_max_us / 1000));
    diag_window_start_ms = now;
    diag_window_passes = 0;
    diag_window_total_us = 0;
    diag_window_max_us = 0;
  }
}
#else
  #define DIAG_STEP(...)
#endif

void halt() {
  while (1) ;
}

/* WIFI RECONNECT TRACKERS */
#ifdef ENABLE_WIFI_INTERFACE
  bool wifi_needs_reconnect = false;
  unsigned long last_wifi_reconnect_attempt = 0;
  char wifi_ssid[33] = WIFI_SSID;   // replaced by stored prefs at boot, if set
  char wifi_pwd[64] = WIFI_PWD;
  bool wifi_was_connected = false;
  bool wifi_enabled = false;   // set at boot from prefs; false also when the effective SSID is blank
#endif

void setup() {
  Serial.begin(115200);
#ifdef DIAG_TIMING
  xTaskCreatePinnedToCore(diagWatcherTask, "diag", 3072, NULL, 1, NULL, 0);
#endif
  DIAG_STEP("setup start, reset reason: %s", diagResetReason());
  board.begin();
  DIAG_STEP("board.begin done (radio power on)");

#ifdef HAS_EXTERNAL_WATCHDOG
  external_watchdog.begin();
#endif

#ifdef DISPLAY_CLASS
  DisplayDriver* disp = NULL;
  if (display.begin()) {
    disp = &display;
    disp->startFrame();
  #ifdef ST7789
    disp->setTextSize(2);
  #endif
    disp->drawTextCentered(disp->width() / 2, 28, "Loading...");
    disp->endFrame();
  }
  DIAG_STEP("display %s", disp ? "showing Loading..." : "not found");
#endif

  DIAG_STEP("radio init start");
  if (!radio_init()) {
    DIAG_STEP("radio init FAILED, codes %d then %d", (int)diag_radio_first_status, (int)diag_radio_init_status);
    halt();
  }
  DIAG_STEP("radio init ok, first try code %d", (int)diag_radio_first_status);

  fast_rng.begin(radio_driver.getRngSeed());

#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  InternalFS.begin();
  #if defined(QSPIFLASH)
    if (!QSPIFlash.begin()) {
      // debug output might not be available at this point, might be too early. maybe should fall back to InternalFS here?
      MESH_DEBUG_PRINTLN("CustomLFS_QSPIFlash: failed to initialize");
    } else {
      MESH_DEBUG_PRINTLN("CustomLFS_QSPIFlash: initialized successfully");
    }
  #else
  #if defined(EXTRAFS)
      ExtraFS.begin();
  #endif
  #endif
  store.begin();
  the_mesh.begin();
#elif defined(RP2040_PLATFORM)
  LittleFS.begin();
  store.begin();
  the_mesh.begin();
#elif defined(ESP32)
  LittleFS.begin(true);
  DIAG_STEP("LittleFS mounted");
  #ifdef SD_SETTINGS_BACKUP
  mountSDCard();
  DIAG_STEP("SD mount done, card %s", sdCardReady ? "found" : "not found");
  restoreSettingsFromSD();   // before store/mesh begin() load prefs, identity, contacts, channels
  DIAG_STEP("SD restore done");
  #endif
  store.begin();
  DIAG_STEP("store.begin done");
  the_mesh.begin();
  DIAG_STEP("mesh.begin done, %d contacts", the_mesh.getNumContacts());
  #ifdef SD_SETTINGS_BACKUP
  backupSettingsToSD();      // after begin(), so a first-boot identity is included
  DIAG_STEP("SD backup done");
  #endif
#else
  #error "need to define filesystem"
#endif

#ifdef BLE_PIN_CODE // 123456 by default
  if (the_mesh.getNodePrefs()->ble_pin == 0) {
#ifdef DISPLAY_CLASS
    if (disp != NULL && BLE_PIN_CODE == 123456) {
      StdRNG rng;
      the_mesh.setBLEPin(rng.nextInt(100000, 999999)); // random pin each session
    } else {
      the_mesh.setBLEPin(BLE_PIN_CODE); // otherwise static pin
    }
#else
    the_mesh.setBLEPin(BLE_PIN_CODE); // otherwise static pin
#endif
  } else {
    the_mesh.setBLEPin(the_mesh.getNodePrefs()->ble_pin);
  }
#else
  the_mesh.setBLEPin(0);
#endif

// add bluetooth interface
#if defined(BLE_PIN_CODE)
  bluetooth_interface.begin(BLE_NAME_PREFIX, the_mesh.getNodePrefs()->node_name, the_mesh.getBLEPin());
  interface_manager.addInterface(InterfaceType::Bluetooth, &bluetooth_interface);
  DIAG_STEP("Bluetooth started");
#endif

// add wifi interface
#ifdef ENABLE_WIFI_INTERFACE
  // use wifi ssid and password from prefs if ssid is not empty, otherwise use the build flag defaults
  if (the_mesh.getNodePrefs()->wifi_ssid[0]) {
    strcpy(wifi_ssid, the_mesh.getNodePrefs()->wifi_ssid);
    strcpy(wifi_pwd, the_mesh.getNodePrefs()->wifi_pwd);
  }
  // only start wifi if enabled and ssid is not empty
  wifi_enabled = the_mesh.getNodePrefs()->wifi_enabled;
  if (wifi_enabled && wifi_ssid[0]) {
#if defined(ESP32)
    board.setInhibitSleep(true);   // prevent sleep when WiFi is active
    WiFi.setAutoReconnect(true);

    WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info){
        if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
            WIFI_DEBUG_PRINTLN("WiFi disconnected (reason=%s). Flagging for reconnect...",
              WiFi.disconnectReasonName((wifi_err_reason_t)info.wifi_sta_disconnected.reason));
            wifi_needs_reconnect = true;
        } else if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
            WIFI_DEBUG_PRINTLN("WiFi connected successfully!");
            wifi_needs_reconnect = false;
        }
    });
#endif

    WIFI_DEBUG_PRINTLN("connecting to %s", wifi_ssid);

#if defined(RP2040_PLATFORM)
    // the join itself blocks inside the core (CYW43::begin busy-waits for the
    // association), so every attempt stalls the mesh loop. beginNoBlock() only skips the
    // extra DHCP wait. Give the first connect a full window, then bound the retries below.
    WiFi.beginNoBlock(wifi_ssid, wifi_pwd);
    last_wifi_reconnect_attempt = millis();   // let DHCP finish before the poll can retry
#else
    WiFi.begin(wifi_ssid, wifi_pwd);
#endif
    wifi_interface.begin(TCP_PORT);
    interface_manager.addInterface(InterfaceType::WiFi, &wifi_interface);
  } else {
    WIFI_DEBUG_PRINTLN("wifi disabled");
  }
#endif

// add usb interface
#if defined(ENABLE_USB_INTERFACE)
  usb_serial_interface.begin(Serial);
  interface_manager.addInterface(InterfaceType::USB, &usb_serial_interface);
#endif

// add ethernet interface
#if defined(ETHERNET_ENABLED)
  ethernet_interface.begin();
  interface_manager.addInterface(InterfaceType::Ethernet, &ethernet_interface);
#endif

// add hardware serial interface
#if defined(SERIAL_RX)
  companion_serial.setPins(SERIAL_RX, SERIAL_TX);
  companion_serial.begin(115200);
  hardware_serial_interface.begin(companion_serial);
  interface_manager.addInterface(InterfaceType::HardwareSerial, &hardware_serial_interface);
#endif

  the_mesh.startInterface(interface_manager);
  DIAG_STEP("app interfaces started");
  sensors.begin();
  DIAG_STEP("sensors started");

#if ENV_INCLUDE_GPS == 1
  the_mesh.applyGpsPrefs();
  DIAG_STEP("GPS settings applied");
#endif

#ifdef DISPLAY_CLASS
  ui_task.begin(disp, &sensors, the_mesh.getNodePrefs());  // still want to pass this in as dependency, as prefs might be moved
  the_mesh.setListener(&ui_task);
  DIAG_STEP("screen ready (home screen)");
#endif

#ifdef CYD_LINK
  cyd_link.begin();
  DIAG_STEP("CYD link started");
#endif

  board.onBootComplete();
  DIAG_STEP("setup done");
#ifdef DIAG_TIMING
  diag_setup_done = true;
  diagPrintStartupLog();
  diag_window_start_ms = millis();
#endif

  // [DEBUG] Uncomment to check free heap / offline queue sizing:
  // Serial.println("[HEAP] === After setup ===");
  // dbgMemInfo();
  // Serial.printf("[HEAP] OFFLINE_QUEUE_SIZE=%d, frame size=%d bytes, queue total=%d bytes\n",
  //   OFFLINE_QUEUE_SIZE, (int)(1 + MAX_FRAME_SIZE),
  //   OFFLINE_QUEUE_SIZE * (int)(1 + MAX_FRAME_SIZE));
}

void loop() {
#ifdef DIAG_TIMING
  diagLoopStart();
#endif
  the_mesh.loop();   // its parts are timed inside MyMesh::loop()
  DIAG_TIME(DIAG_IFACE, interface_manager.loop());
  DIAG_TIME(DIAG_SENSORS, sensors.loop());
#ifdef DISPLAY_CLASS
  DIAG_TIME(DIAG_SCREEN, ui_task.loop());
#endif
  DIAG_TIME(DIAG_CLOCK, rtc_clock.tick());
  DIAG_TIME(DIAG_BOARD, board.loop());
#ifdef HAS_EXTERNAL_WATCHDOG
  external_watchdog.loop();
#endif
#ifdef CYD_LINK
  cyd_link.loop();
#endif

  if (!the_mesh.hasPendingWork()) {
#if defined(NRF52_PLATFORM)
    board.sleep(0);  // nRF52 ignores seconds param, sleeps until next interrupt
#endif
  }

  // [DEBUG] Uncomment for periodic heap monitoring:
  // static unsigned long next_heap_print = 30000;
  // if (millis() > next_heap_print) {
  //   Serial.println("[HEAP] === Periodic ===");
  //   dbgMemInfo();
  //   next_heap_print = millis() + 60000;
  // }

#ifdef ENABLE_WIFI_INTERFACE
  if (wifi_enabled) {
    // RP2040 has no WiFi event callbacks, so poll the link state instead
  #if defined(RP2040_PLATFORM)
      wifi_needs_reconnect = (WiFi.status() != WL_CONNECTED);
      if (wifi_was_connected == wifi_needs_reconnect) {   // link state changed
        wifi_was_connected = !wifi_needs_reconnect;
        if (wifi_was_connected) {
          WIFI_DEBUG_PRINTLN("connected, listening on %s:%d", WiFi.localIP().toString().c_str(), TCP_PORT);
        } else {
          WIFI_DEBUG_PRINTLN("link lost");
        }
      }
  #endif

    // Safely attempt to reconnect if flagged. On RP2040 each attempt blocks the mesh loop
    // for up to WIFI_RETRY_TIMEOUT, so retry less often and cap how long a join may stall.
    if (wifi_needs_reconnect && (millis() - last_wifi_reconnect_attempt > WIFI_RETRY_INTERVAL)) {
      WIFI_DEBUG_PRINTLN("Attempting manual WiFi reconnect to %s (status %d)...", wifi_ssid, WiFi.status());
    #if defined(RP2040_PLATFORM)
        WiFi.setTimeout(WIFI_RETRY_TIMEOUT);
        WiFi.beginNoBlock(wifi_ssid, wifi_pwd);   // no reconnect() on this platform
    #else
        WiFi.disconnect();
        WiFi.reconnect();
    #endif
      last_wifi_reconnect_attempt = millis();
    }
  }
#endif

#if defined(SCREEN_OFF_POWER_SAVE) && defined(ESP32) && defined(DISPLAY_CLASS)
  // ---------------------------------------------------------------------------
  // Screen-off power saving, ported from Meck's T-Deck Max locked power saving.
  // Needs IoTThinks' PowerSaving Arduino Core 2.0.17 (see the build file); on
  // the stock core esp_pm_configure() answers "not supported" and only the loop
  // rest below applies.
  //
  // While the screen is off (the screen-off state stands in for Meck's lock
  // screen), and GPS is off (its serial data needs a steady clock), ESP-IDF
  // power management takes over the clock: code still runs at ESP32_CPU_FREQ,
  // the clock drops to 10 MHz while every task is resting, and the chip may
  // light-sleep. The loop then rests 50 ms per pass so that resting happens.
  // RadioLibWrapper checks the radio's interrupt pin for any interrupt that
  // light sleep hid (see RadioLibWrappers.cpp). With the screen on, power
  // management is parked with all speeds equal, so the clock stays fixed.
  // ---------------------------------------------------------------------------
  {
    static bool pmEngaged = false;
    bool pmWanted = !display.isOn();
  #if ENV_INCLUDE_GPS == 1
    if (the_mesh.getNodePrefs()->gps_enabled) pmWanted = false;   // GPS serial data
  #endif
    if (pmWanted != pmEngaged) {
      pmEngaged = pmWanted;
      esp_pm_config_esp32s3_t pmCfg;
      pmCfg.max_freq_mhz = ESP32_CPU_FREQ;
      pmCfg.min_freq_mhz = pmWanted ? 10 : ESP32_CPU_FREQ;   // 10 MHz resting clock, as in Meck
      pmCfg.light_sleep_enable = pmWanted;
      esp_pm_configure(&pmCfg);
      if (!pmWanted) setCpuFrequencyMhz(ESP32_CPU_FREQ);
    }
    if (pmEngaged) delay(50);
  }
#endif

#ifdef DIAG_TIMING
  diagLoopEnd();
#endif
}