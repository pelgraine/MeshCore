// See CydLink.h. Compiles to nothing unless the build has -D CYD_LINK=1.
#if defined(CYD_LINK) && defined(ESP32)

#include "CydLink.h"
#include "CydLinkProto.h"      // examples/cyd_remote (the build adds that folder with -I)
#include "../MyMesh.h"
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_random.h>
#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

CydLink cyd_link;

#define CYD_PREFS_NAMESPACE  "cydlink"
#define CYD_CHAN_SEND_GAP_MS 50     // longest wait for one list packet to finish before sending the next
#define CYD_CHAN_SEND_TRIES  5      // extra goes for a list packet the CYD did not acknowledge
#define CYD_CHAN_LIMIT ((MAX_GROUP_CHANNELS < CYD_LINK_MAX_CHANNELS) ? MAX_GROUP_CHANNELS : CYD_LINK_MAX_CHANNELS)

// Packets arrive on the Wi-Fi task. They are copied into this queue and handled
// from the main loop, so the mesh code is only ever touched from one place.
struct CydRxItem {
  uint8_t mac[6];
  uint8_t len;
  uint8_t data[ESP_NOW_MAX_DATA_LEN];
};
static QueueHandle_t rx_queue = NULL;

// Set by the send-finished callback (Wi-Fi task), read in the main loop
static volatile uint8_t tx_result = 0;   // 0 = still sending, 1 = delivered, 2 = not delivered

static void onEspNowRecv(const uint8_t* mac, const uint8_t* data, int len) {
  if (rx_queue == NULL || len <= 0 || len > ESP_NOW_MAX_DATA_LEN) return;
  CydRxItem item;
  memcpy(item.mac, mac, 6);
  item.len = (uint8_t)len;
  memcpy(item.data, data, len);
  xQueueSend(rx_queue, &item, 0);    // if the queue is full the packet is dropped
}

static void onEspNowSent(const uint8_t* mac, esp_now_send_status_t status) {
  (void)mac;
  tx_result = (status == ESP_NOW_SEND_SUCCESS) ? 1 : 2;
}

// Adds the peer, or changes it if already there. key = NULL means not encrypted.
static bool setPeer(const uint8_t* mac, const uint8_t* key) {
  esp_now_peer_info_t peer;
  memset(&peer, 0, sizeof(peer));
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = CYD_LINK_WIFI_CHANNEL;
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = (key != NULL);
  if (key != NULL) memcpy(peer.lmk, key, CYD_LINK_KEY_LEN);
  if (esp_now_is_peer_exist(mac)) return esp_now_mod_peer(&peer) == ESP_OK;
  return esp_now_add_peer(&peer) == ESP_OK;
}

static void sendTo(const uint8_t* mac, const void* pkt, size_t len) {
  tx_result = 0;
  if (esp_now_send(mac, (const uint8_t*)pkt, len) != ESP_OK) tx_result = 2;
}

// Copies a channel name with a guaranteed end marker
static void copyChanName(char* dest, const char* src) {
  strncpy(dest, src, CYD_LINK_NAME_LEN - 1);
  dest[CYD_LINK_NAME_LEN - 1] = 0;
}

// Count and signature of the channels in use, as the CYD works them out too
static void chanSummary(uint8_t& count, uint32_t& sig) {
  count = 0;
  sig = cydSigStart();
  ChannelDetails ch;
  char name[CYD_LINK_NAME_LEN];
  for (int i = 0; i < MAX_GROUP_CHANNELS && i < CYD_LINK_MAX_CHANNELS; i++) {
    if (the_mesh.getChannel(i, ch) && ch.name[0] != 0) {
      copyChanName(name, ch.name);
      count++;
      sig = cydSigAdd(sig, (uint8_t)i, name);
    }
  }
}

void CydLink::begin() {
  Preferences prefs;
  if (prefs.begin(CYD_PREFS_NAMESPACE, true)) {
    if (prefs.getBytesLength("peer") == sizeof(_peer) && prefs.getBytesLength("key") == sizeof(_key)) {
      prefs.getBytes("peer", _peer, sizeof(_peer));
      prefs.getBytes("key", _key, sizeof(_key));
      _state = PAIRED;
    }
    prefs.end();
  }

  WiFi.mode(WIFI_STA);
  if (esp_wifi_set_channel(CYD_LINK_WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE) != ESP_OK) return;
  if (esp_now_init() != ESP_OK) return;

  rx_queue = xQueueCreate(8, sizeof(CydRxItem));
  if (rx_queue == NULL) return;
  esp_now_register_recv_cb(onEspNowRecv);
  esp_now_register_send_cb(onEspNowSent);

  if (_state == PAIRED) setPeer(_peer, _key);
  _started = true;
}

bool CydLink::isLinked() const {
  return _state == PAIRED && _heard && (millis() - _last_heard) < CYD_LINK_ALIVE_MS;
}

void CydLink::dropPending() {
  esp_now_del_peer(_peer);
  _state = UNPAIRED;
}

void CydLink::forget() {
  if (_started && esp_now_is_peer_exist(_peer)) esp_now_del_peer(_peer);
  Preferences prefs;
  if (prefs.begin(CYD_PREFS_NAMESPACE, false)) {
    prefs.remove("peer");
    prefs.remove("key");
    prefs.end();
  }
  memset(_key, 0, sizeof(_key));
  _state = UNPAIRED;
  _heard = false;
  _chan_pos = -1;
}

void CydLink::sendStatus() {
  CydPktStatus pkt;
  memset(&pkt, 0, sizeof(pkt));
  cydPktInit(&pkt.s.h, CYD_PKT_STATUS);
  uint8_t count;
  uint32_t sig;
  chanSummary(count, sig);
  pkt.s.chan_count = count;
  pkt.s.chan_sig = sig;
  // for the CYD's home screen: this node's clock, time zone setting and name
  pkt.time_now = the_mesh.getRTCClock()->getCurrentTime();
  pkt.tz_offset = the_mesh.getNodePrefs()->tz_offset;
  strncpy(pkt.node_name, the_mesh.getNodeName(), CYD_LINK_NAME_LEN - 1);
  sendTo(_peer, &pkt, sizeof(pkt));
}

// Sends the channel list packet for _chan_pos: the CHAN of that slot (moving on
// past empty slots), or CHANS_END with the count and signature once the slots
// are done. _chan_pos is left on what was sent, so the same packet can be sent again.
void CydLink::sendListPacket() {
  ChannelDetails ch;
  _chan_waiting = true;
  _chan_sent_at = millis();
  while (_chan_pos < CYD_CHAN_LIMIT) {
    if (the_mesh.getChannel(_chan_pos, ch) && ch.name[0] != 0) {
      CydPktChan pkt;
      cydPktInit(&pkt.h, CYD_PKT_CHAN);
      pkt.idx = (uint8_t)_chan_pos;
      copyChanName(pkt.name, ch.name);
      sendTo(_peer, &pkt, sizeof(pkt));
      return;
    }
    _chan_pos++;
  }
  CydPktChanSummary end;
  cydPktInit(&end.h, CYD_PKT_CHANS_END);
  uint8_t count;
  uint32_t sig;
  chanSummary(count, sig);
  end.chan_count = count;
  end.chan_sig = sig;
  sendTo(_peer, &end, sizeof(end));
}

void CydLink::handlePacket(const uint8_t* mac, const uint8_t* data, int len) {
  if (!cydPktValid(data, len, sizeof(CydPktHeader))) return;
  uint8_t type = data[3];

  if (_state == PAIRED) {
    if (memcmp(mac, _peer, 6) != 0) return;     // only the partner is listened to
    _last_heard = millis();
    _heard = true;
    if (type == CYD_PKT_HELLO || type == CYD_PKT_PAIR_DONE) {
      sendStatus();
    } else if (type == CYD_PKT_GET_CHANS) {
      _chan_pos = 0;                             // (re)start a list transfer; loop() sends it
      _chan_waiting = false;
      _chan_tries = 0;
    }
    return;
  }

  if (_state == UNPAIRED && type == CYD_PKT_PAIR_REQ) {
    // A CYD with no partner: make a key and send it. Not encrypted yet.
    memcpy(_peer, mac, 6);
    esp_fill_random(_key, sizeof(_key));
    if (!setPeer(_peer, NULL)) return;
    CydPktPairOffer offer;
    cydPktInit(&offer.h, CYD_PKT_PAIR_OFFER);
    memcpy(offer.key, _key, sizeof(_key));
    _state = OFFER_SENT;
    _step_started = millis();
    sendTo(_peer, &offer, sizeof(offer));
  } else if (_state == WAIT_DONE && type == CYD_PKT_PAIR_DONE && memcmp(mac, _peer, 6) == 0) {
    // The CYD has the key: keep this partner
    Preferences prefs;
    if (prefs.begin(CYD_PREFS_NAMESPACE, false)) {
      prefs.putBytes("peer", _peer, sizeof(_peer));
      prefs.putBytes("key", _key, sizeof(_key));
      prefs.end();
    }
    _state = PAIRED;
    _last_heard = millis();
    _heard = true;
    sendStatus();
  }
}

void CydLink::loop() {
  if (!_started) return;

  CydRxItem item;
  for (int i = 0; i < 4 && xQueueReceive(rx_queue, &item, 0) == pdTRUE; i++) {
    handlePacket(item.mac, item.data, item.len);
  }

  if (_state == OFFER_SENT) {
    if (tx_result == 1) {
      // The CYD got the key: from here on this peer is encrypted
      if (setPeer(_peer, _key)) {
        _state = WAIT_DONE;
        _step_started = millis();
      } else {
        dropPending();
      }
    } else if (tx_result == 2 || millis() - _step_started >= CYD_LINK_PAIR_WAIT_MS) {
      dropPending();
    }
  } else if (_state == WAIT_DONE) {
    if (millis() - _step_started >= CYD_LINK_PAIR_WAIT_MS) dropPending();
  } else if (_state == PAIRED && _chan_pos >= 0) {
    // Channel list transfer, one packet at a time
    if (!_chan_waiting) {
      sendListPacket();
    } else if (tx_result == 2 && _chan_tries < CYD_CHAN_SEND_TRIES) {
      _chan_tries++;                             // not acknowledged: same packet again
      sendListPacket();
    } else if (tx_result != 0 || millis() - _chan_sent_at >= CYD_CHAN_SEND_GAP_MS) {
      _chan_tries = 0;
      if (_chan_pos >= CYD_CHAN_LIMIT) {
        _chan_pos = -1;                          // that was CHANS_END: transfer finished
        _chan_waiting = false;
      } else {
        _chan_pos++;
        sendListPacket();
      }
    }
  }
}

void CydLink::onChannelMessage(const ChannelDetails& channel, const char* text) {
  if (!_started || _state != PAIRED || text == NULL) return;
  int idx = the_mesh.findChannelIdx(channel.channel);
  if (idx < 0 || idx >= CYD_LINK_MAX_CHANNELS) return;

  CydPktMsg pkt;
  cydPktInit(&pkt.h, CYD_PKT_MSG);
  pkt.chan_idx = (uint8_t)idx;
  pkt.timestamp = the_mesh.getRTCClock()->getCurrentTime();
  strncpy(pkt.text, text, CYD_LINK_TEXT_MAX - 1);
  pkt.text[CYD_LINK_TEXT_MAX - 1] = 0;
  sendTo(_peer, &pkt, offsetof(CydPktMsg, text) + strlen(pkt.text) + 1);
}

#endif
