#pragma once

#include "../BaseSerialInterface.h"
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

// BLE_GARMIN (build flag): make the node usable from a Garmin Connect IQ watch.
//   1. Just-works pairing: the watch cannot enter a PIN, so the UART
//      characteristics require an encrypted but unauthenticated link.
//   2. Small-MTU slicing: the watch never raises the ATT MTU above 23, so
//      frames travel as tagged 20-byte slices in both directions.
//   3. Sensor advertising: the watch's own Connect IQ app never starts pairing
//      with an unknown node, but its Sensors & Accessories menu does. The node
//      also advertises as a heart-rate sensor so that menu lists it; the bond
//      made there is then used by the watch app. No heart-rate data is sent.
// Verified on a fenix 7S against a T-Deck Max (Meck) 2026-10-26.
// Phones still pair while the flag is on, without a PIN.

// BLE_OFF_AT_BOOT (build flag): Bluetooth is not started at boot (ported from
// Meck). begin() only keeps the device name and PIN; the Bluetooth controller
// and the services are started by the first enable(), which happens when the
// user switches Bluetooth on from the home screen's Bluetooth page. Once
// started, Bluetooth stays started until the next reboot; switching it off
// after that stops advertising and the services, as before. Start-up skips
// Bluetooth in MultiSerialInterface::enable() when this flag is set.

class SerialBLEInterface : public BaseSerialInterface, BLESecurityCallbacks, BLEServerCallbacks, BLECharacteristicCallbacks {
  BLEServer *pServer;
  BLEService *pService;
  BLECharacteristic * pTxCharacteristic;
#ifdef BLE_GARMIN
  BLEService *pSensorService;        // Heart Rate service, started and stopped with pService
  uint16_t _tx_off;                  // bytes of send_queue[0] already sent as slices (0 = none yet)
  uint8_t  _rx_buf[MAX_FRAME_SIZE];  // reassembly buffer for sliced writes
  int      _rx_len;                  // bytes collected so far (-1 = not mid-frame)
  uint8_t  _remote_bda[6];           // peer address, for the phone interval request in onMtuChanged()
  uint16_t _peer_mtu;                // MTU this peer negotiated (23 until it raises it; phones do, the watch doesn't)
#endif
#ifdef BLE_OFF_AT_BOOT
  char _dev_name[32+16];             // device name kept from begin() for the delayed start
  bool _begun;                       // true once Bluetooth has been started (by the first enable())
  void _realBegin();                 // starts the controller and services; called once, from enable()
#endif
  bool deviceConnected;
  bool oldDeviceConnected;
  bool _isEnabled;
  uint16_t last_conn_id;
  uint32_t _pin_code;
  unsigned long _last_write;
  unsigned long adv_restart_time;

  struct Frame {
    uint8_t len;
    uint8_t buf[MAX_FRAME_SIZE];
  };

  #define FRAME_QUEUE_SIZE  16
  StaticQueue_t recv_queue_state;
  uint8_t recv_queue_storage[FRAME_QUEUE_SIZE * sizeof(Frame)];
  QueueHandle_t recv_queue;
  int send_queue_len;
  Frame send_queue[FRAME_QUEUE_SIZE];

  void clearBuffers();

protected:
  // BLESecurityCallbacks methods
  uint32_t onPassKeyRequest() override;
  void onPassKeyNotify(uint32_t pass_key) override;
  bool onConfirmPIN(uint32_t pass_key) override;
  bool onSecurityRequest() override;
  void onAuthenticationComplete(esp_ble_auth_cmpl_t cmpl) override;

  // BLEServerCallbacks methods
  void onConnect(BLEServer* pServer) override;
  void onConnect(BLEServer* pServer, esp_ble_gatts_cb_param_t *param) override;
  void onMtuChanged(BLEServer* pServer, esp_ble_gatts_cb_param_t* param) override;
  void onDisconnect(BLEServer* pServer) override;

  // BLECharacteristicCallbacks methods
  void onWrite(BLECharacteristic* pCharacteristic, esp_ble_gatts_cb_param_t* param) override;

public:
  SerialBLEInterface() {
    pServer = NULL;
    pService = NULL;
#ifdef BLE_GARMIN
    pSensorService = NULL;
    _tx_off = 0; _rx_len = -1;
    memset(_remote_bda, 0, sizeof(_remote_bda));
    _peer_mtu = 23;
#endif
#ifdef BLE_OFF_AT_BOOT
    _dev_name[0] = 0;
    _begun = false;
#endif
    deviceConnected = false;
    oldDeviceConnected = false;
    adv_restart_time = 0;
    _isEnabled = false;
    _last_write = 0;
    last_conn_id = 0;
    recv_queue = xQueueCreateStatic(
      FRAME_QUEUE_SIZE, sizeof(Frame), recv_queue_storage, &recv_queue_state
    );
    send_queue_len = 0;
  }

  /**
   * init the BLE interface.
   * @param prefix   a prefix for the device name
   * @param name  IN/OUT - a name for the device (combined with prefix). If "@@MAC", is modified and returned
   * @param pin_code   the BLE security pin
   */
  void begin(const char* prefix, char* name, uint32_t pin_code);

  // BaseSerialInterface methods
  void enable() override;
  void disable() override;
  bool isEnabled() const override { return _isEnabled; }

  bool isConnected() const override;

  bool isWriteBusy() const override;
  size_t writeFrame(const uint8_t src[], size_t len) override;
  size_t checkRecvFrame(uint8_t dest[]) override;
};

#if BLE_DEBUG_LOGGING && ARDUINO
  #include <Arduino.h>
  #define BLE_DEBUG_PRINT(F, ...) Serial.printf("BLE: " F, ##__VA_ARGS__)
  #define BLE_DEBUG_PRINTLN(F, ...) Serial.printf("BLE: " F "\n", ##__VA_ARGS__)
#else
  #define BLE_DEBUG_PRINT(...) {}
  #define BLE_DEBUG_PRINTLN(...) {}
#endif