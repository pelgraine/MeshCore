// Touch screen for the T-Beam 1W2, on a Freenove 2.8 inch CYD (ESP32, 240 x 320).
//
// The CYD is not a MeshCore node. It talks to one T-Beam 1W2 over ESP-NOW (the
// 1W2 runs env LilyGo_TBeam_1W2_companion_radio_ble_cyd) and shows what the 1W2
// passes on. Packets: CydLinkProto.h. Display and touch: CydDisplay.h.
//
// This version has:
//   - pairing with a 1W2 that has no partner (by itself, the first time)
//   - the channel list with unread counts (tap a channel to open it)
//   - the messages of a channel as they arrive (kept in memory only: they are
//     gone when the CYD restarts, and messages sent while the CYD is off or out
//     of reach are not caught up yet)
//   - a settings screen: calibrate the touch panel, forget the T-Beam
//   - the screen switches off after SCREEN_OFF_MS without a touch; press and hold
//     anywhere for WAKE_HOLD_MS to switch it back on (taps do nothing while it is off)
//   - holding the screen during start-up for BOOT_HOLD_MS runs the touch
//     calibration, for when the buttons cannot be hit any more
// Not yet: writing and sending messages.
//
// Colours: Meck Watch greys on black, as in the CYD screen test.

// Preferences is also included by CydDisplay.h, but PlatformIO's library finder
// only looks inside headers that sit in the project's src or include folders,
// so it has to be named here, in the .cpp, for the library to be found.
#include <Preferences.h>
#include "CydDisplay.h"
#include "CydLinkProto.h"
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

static const unsigned long SCREEN_OFF_MS = 30000;   // screen switches off after this long without a touch
static const unsigned long WAKE_HOLD_MS  = 750;     // hold this long to switch it back on (Meck Watch's long press)
static const unsigned long BOOT_HOLD_MS  = 2000;    // hold this long at start-up to calibrate the touch panel
static const int           BRIGHTNESS    = 200;

#define PREFS_NAMESPACE "cydremote"

// ---- colours ----------------------------------------------------------------
static const uint16_t COL_LIGHT_GREY = 0xC618;                    // Meck Watch light grey: titles, outlines, buttons
static const uint16_t COL_DARK_GREY  = 0x7BEF;                    // Meck Watch dark grey: rules between messages
static const uint16_t COL_BG     = lgfx::color565(0, 0, 0);
static const uint16_t COL_TEXT   = lgfx::color565(255, 255, 255);
static const uint16_t COL_GREY   = lgfx::color565(0x9E, 0x9E, 0x9E);   // hints
static const uint16_t COL_ORANGE = lgfx::color565(0xFF, 0x98, 0x00);   // warnings

// ---- layout (240 x 320) -----------------------------------------------------
static const int SCREEN_W   = 240;
static const int HEADER_H   = 30;
static const int BTN_W      = 48;    // header buttons: back on the left, SET on the right
static const int LIST_Y     = 32;    // channel rows start here
static const int ROW_H      = 40;
static const int ROWS       = 6;     // channel rows per page
static const int FOOTER_Y   = 276;
static const int FOOTER_H   = 44;
static const int MSG_Y      = 36;    // message lines start here
static const int MSG_LINE_H = 18;
static const int MSG_LINES  = 13;    // message lines per page
static const int MSG_COLS   = 19;    // characters per message line at text size 2
static const int MSG_X      = 6;

// ---- what the CYD knows ------------------------------------------------------
struct Channel {
  bool     used;
  char     name[CYD_LINK_NAME_LEN];
  uint16_t unread;
};
static Channel channels[CYD_LINK_MAX_CHANNELS];   // by slot number on the 1W2
static Channel incoming[CYD_LINK_MAX_CHANNELS];   // a channel list while it is arriving
static bool    incoming_active = false;
static unsigned long incoming_last_ms = 0;
static int     incoming_attempts = 0;             // transfers that ended incomplete since the last complete one

struct Msg {
  uint8_t  chan;
  uint32_t timestamp;
  char     text[CYD_LINK_TEXT_MAX];
};
static const int MSG_KEEP = 60;                   // newest messages kept, over all channels
static Msg msgs[MSG_KEEP];
static int msg_head = 0;                          // where the next message goes
static int msg_count = 0;

// ---- screens -------------------------------------------------------------------
enum Screen { SCR_PAIRING, SCR_CHANNELS, SCR_MESSAGES, SCR_SETTINGS, SCR_CONFIRM_FORGET };
static Screen screen = SCR_PAIRING;
static bool   dirty = true;            // the screen needs drawing again
static bool   screen_on = true;
static unsigned long last_activity_ms = 0;
static int    chan_page = 0;           // page of the channel list
static int    open_chan = -1;          // slot of the channel shown on the messages screen
static int    msg_scroll = 0;          // message lines scrolled up from the newest

// ---- link ------------------------------------------------------------------------
enum LinkState { LINK_UNPAIRED, LINK_PAIRING, LINK_PAIRED };
static LinkState link_state = LINK_UNPAIRED;
static bool    radio_ok = false;
static uint8_t peer_mac[6];
static uint8_t link_key[CYD_LINK_KEY_LEN];
static unsigned long last_pair_req_ms = 0;
static unsigned long pairing_started_ms = 0;
static unsigned long last_pair_done_ms = 0;
static unsigned long last_hello_ms = 0;
static unsigned long last_heard_ms = 0;
static bool    heard = false;
static unsigned long last_get_chans_ms = 0;
static bool    was_linked = false;

static const uint8_t BROADCAST_MAC[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

// Packets arrive on the Wi-Fi task; they are copied here and handled in loop()
struct RxItem {
  uint8_t mac[6];
  uint8_t len;
  uint8_t data[ESP_NOW_MAX_DATA_LEN];
};
static QueueHandle_t rx_queue = NULL;

// ---- small helpers -------------------------------------------------------------

// The built-in font only has plain ASCII. Any other character becomes one '?',
// and line breaks and other control codes become a space.
static void copyAscii(char* dest, const char* src, int dest_size) {
  int n = 0;
  for (int i = 0; src[i] != 0 && n < dest_size - 1; i++) {
    uint8_t c = (uint8_t)src[i];
    if (c >= 0x20 && c < 0x7F) {
      dest[n++] = (char)c;
    } else if (c < 0x20) {
      dest[n++] = ' ';
    } else if (c >= 0xC0) {
      dest[n++] = '?';         // first byte of a longer character; its other bytes are skipped
    }
  }
  dest[n] = 0;
}

// Copies src into dest, cut to max_chars with ".." at the end when it does not fit
static void fitText(char* dest, const char* src, int max_chars) {
  int n = (int)strlen(src);
  if (n <= max_chars) {
    strcpy(dest, src);
    return;
  }
  if (max_chars < 3) {
    dest[0] = 0;
    return;
  }
  memcpy(dest, src, max_chars - 2);
  dest[max_chars - 2] = '.';
  dest[max_chars - 1] = '.';
  dest[max_chars] = 0;
}

// Finds the next display line of s: at most width characters, broken at a space
// where there is one. Returns how many characters to draw; *next is where the
// line after it starts.
static int wrapLine(const char* s, int width, const char** next) {
  int n = (int)strlen(s);
  if (n <= width) {
    *next = s + n;
    return n;
  }
  int brk = width;
  for (int i = width; i > 0; i--) {
    if (s[i] == ' ') { brk = i; break; }
  }
  const char* p = s + brk;
  while (*p == ' ') p++;
  *next = p;
  return brk;
}

static int countLines(const char* text) {
  int lines = 0;
  const char* p = text;
  do {
    wrapLine(p, MSG_COLS, &p);
    lines++;
  } while (*p != 0);
  return lines;
}

// Message number i of those kept, oldest first
static Msg* msgAt(int i) {
  return &msgs[(msg_head - msg_count + i + MSG_KEEP) % MSG_KEEP];
}

static int usedChannelCount() {
  int n = 0;
  for (int i = 0; i < CYD_LINK_MAX_CHANNELS; i++) {
    if (channels[i].used) n++;
  }
  return n;
}

// Count and signature of a channel list, worked out as the 1W2 does (CydLinkProto.h)
static void chanSummary(const Channel* list, uint8_t* count, uint32_t* sig) {
  *count = 0;
  *sig = cydSigStart();
  for (int i = 0; i < CYD_LINK_MAX_CHANNELS; i++) {
    if (list[i].used) {
      (*count)++;
      *sig = cydSigAdd(*sig, (uint8_t)i, list[i].name);
    }
  }
}

static bool isLinked() {
  return link_state == LINK_PAIRED && heard && (millis() - last_heard_ms) < CYD_LINK_ALIVE_MS;
}

// ---- link: sending ---------------------------------------------------------------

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

// Sends a packet that is only a header (PAIR_REQ, PAIR_DONE, HELLO, GET_CHANS)
static void sendSimple(const uint8_t* mac, uint8_t type) {
  CydPktHeader h;
  cydPktInit(&h, type);
  esp_now_send(mac, (const uint8_t*)&h, sizeof(h));
}

static void onEspNowRecv(const uint8_t* mac, const uint8_t* data, int len) {
  if (rx_queue == NULL || len <= 0 || len > ESP_NOW_MAX_DATA_LEN) return;
  RxItem item;
  memcpy(item.mac, mac, 6);
  item.len = (uint8_t)len;
  memcpy(item.data, data, len);
  xQueueSend(rx_queue, &item, 0);    // if the queue is full the packet is dropped
}

static void linkForget() {
  if (radio_ok && link_state != LINK_UNPAIRED && esp_now_is_peer_exist(peer_mac)) esp_now_del_peer(peer_mac);
  prefs.remove("peer");
  prefs.remove("key");
  memset(link_key, 0, sizeof(link_key));
  link_state = LINK_UNPAIRED;
  heard = false;
  incoming_active = false;
  incoming_attempts = 0;
  memset(channels, 0, sizeof(channels));
  msg_count = 0;
  msg_head = 0;
  open_chan = -1;
  last_pair_req_ms = millis() - CYD_LINK_PAIR_REQ_MS;   // ask straight away
  Serial.println("Link: partner forgotten");
}

// ---- link: receiving ---------------------------------------------------------------

static void storeMessage(const uint8_t* data, int len) {
  int text_at = (int)offsetof(CydPktMsg, text);
  if (len <= text_at) return;
  const CydPktMsg* pkt = (const CydPktMsg*)data;

  char raw[CYD_LINK_TEXT_MAX];
  int n = len - text_at;
  if (n > CYD_LINK_TEXT_MAX - 1) n = CYD_LINK_TEXT_MAX - 1;
  memcpy(raw, pkt->text, n);
  raw[n] = 0;

  Msg* m = &msgs[msg_head];
  msg_head = (msg_head + 1) % MSG_KEEP;
  if (msg_count < MSG_KEEP) msg_count++;
  m->chan = pkt->chan_idx;
  m->timestamp = pkt->timestamp;
  copyAscii(m->text, raw, sizeof(m->text));

  if (m->chan < CYD_LINK_MAX_CHANNELS) {    // counted even if the channel list has not arrived yet
    bool showing = (screen == SCR_MESSAGES && open_chan == m->chan && screen_on);
    if (!showing) {
      if (channels[m->chan].unread < 999) channels[m->chan].unread++;
    } else if (msg_scroll > 0) {
      msg_scroll += countLines(m->text);     // scrolled up: keep showing the same lines
    }
  }
  dirty = true;
}

// A complete channel list has arrived: replace the list. A slot keeps its unread
// count if it holds the same channel as before, or was not known before (messages
// can arrive ahead of the list); a slot whose channel changed starts from zero.
static void commitChannels() {
  for (int i = 0; i < CYD_LINK_MAX_CHANNELS; i++) {
    bool changed = channels[i].used && strcmp(channels[i].name, incoming[i].name) != 0;
    incoming[i].unread = (incoming[i].used && !changed) ? channels[i].unread : 0;
  }
  memcpy(channels, incoming, sizeof(channels));
  if (open_chan >= 0 && !channels[open_chan].used) {   // the open channel has gone
    open_chan = -1;
    if (screen == SCR_MESSAGES) screen = SCR_CHANNELS;
  }
  int pages = (usedChannelCount() + ROWS - 1) / ROWS;
  if (chan_page >= pages) chan_page = pages > 0 ? pages - 1 : 0;
  dirty = true;
}

static void handlePacket(const uint8_t* mac, const uint8_t* data, int len) {
  if (!cydPktValid(data, len, sizeof(CydPktHeader))) return;
  uint8_t type = data[3];
  unsigned long now = millis();

  if (link_state == LINK_UNPAIRED) {
    if (type == CYD_PKT_PAIR_OFFER && len >= (int)sizeof(CydPktPairOffer)) {
      // A 1W2 with no partner answered: take its key and answer encrypted
      const CydPktPairOffer* offer = (const CydPktPairOffer*)data;
      memcpy(peer_mac, mac, 6);
      memcpy(link_key, offer->key, sizeof(link_key));
      if (!setPeer(peer_mac, link_key)) return;
      link_state = LINK_PAIRING;
      pairing_started_ms = now;
      last_pair_done_ms = now - CYD_LINK_PAIR_DONE_MS;   // send PAIR_DONE straight away
      Serial.println("Link: key received, finishing pairing");
    }
    return;
  }

  if (memcmp(mac, peer_mac, 6) != 0) return;     // only the partner is listened to

  if (link_state == LINK_PAIRING) {
    if (type != CYD_PKT_STATUS || len < (int)sizeof(CydPktChanSummary)) return;
    // The 1W2 answered the encrypted packet: both ends have the key. Keep it.
    prefs.putBytes("peer", peer_mac, sizeof(peer_mac));
    prefs.putBytes("key", link_key, sizeof(link_key));
    link_state = LINK_PAIRED;
    last_hello_ms = now;
    Serial.println("Link: paired");
    dirty = true;
  }

  last_heard_ms = now;
  heard = true;

  if (type == CYD_PKT_STATUS && len >= (int)sizeof(CydPktChanSummary)) {
    const CydPktChanSummary* st = (const CydPktChanSummary*)data;
    uint8_t count;
    uint32_t sig;
    chanSummary(channels, &count, &sig);
    bool arriving = incoming_active && (now - incoming_last_ms) < 2000;
    if ((count != st->chan_count || sig != st->chan_sig) && !arriving && (now - last_get_chans_ms) >= 2000) {
      // Our copy of the channel list is out of date: ask for it again. After an
      // incomplete transfer the channels that did arrive are kept, so a poor link
      // fills in the gaps over a few goes; after 4 incomplete goes it starts clean.
      if (incoming_attempts == 0 || incoming_attempts >= 4) {
        memset(incoming, 0, sizeof(incoming));
        incoming_attempts = 0;
      }
      incoming_active = true;
      incoming_last_ms = now;
      last_get_chans_ms = now;
      sendSimple(peer_mac, CYD_PKT_GET_CHANS);
    }
  } else if (type == CYD_PKT_CHAN && len >= (int)sizeof(CydPktChan)) {
    const CydPktChan* ch = (const CydPktChan*)data;
    if (incoming_active && ch->idx < CYD_LINK_MAX_CHANNELS) {
      char raw[CYD_LINK_NAME_LEN];
      memcpy(raw, ch->name, sizeof(raw));
      raw[sizeof(raw) - 1] = 0;
      incoming[ch->idx].used = true;
      strcpy(incoming[ch->idx].name, raw);   // kept as sent, so the signature matches the 1W2's
      incoming_last_ms = now;
    }
  } else if (type == CYD_PKT_CHANS_END && len >= (int)sizeof(CydPktChanSummary)) {
    const CydPktChanSummary* end = (const CydPktChanSummary*)data;
    if (incoming_active) {
      uint8_t count;
      uint32_t sig;
      chanSummary(incoming, &count, &sig);
      incoming_active = false;
      // Only a complete list is used. If a packet went missing the counts differ,
      // and the next STATUS makes us ask again.
      if (count == end->chan_count && sig == end->chan_sig) {
        incoming_attempts = 0;
        commitChannels();
      } else {
        incoming_attempts++;
      }
    }
  } else if (type == CYD_PKT_MSG) {
    storeMessage(data, len);
  }
}

static void linkBegin() {
  if (prefs.getBytesLength("peer") == sizeof(peer_mac) && prefs.getBytesLength("key") == sizeof(link_key)) {
    prefs.getBytes("peer", peer_mac, sizeof(peer_mac));
    prefs.getBytes("key", link_key, sizeof(link_key));
    link_state = LINK_PAIRED;
  }

  WiFi.mode(WIFI_STA);
  if (esp_wifi_set_channel(CYD_LINK_WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE) != ESP_OK) {
    Serial.println("Link: could not set the Wi-Fi channel");
    return;
  }
  if (esp_now_init() != ESP_OK) {
    Serial.println("Link: ESP-NOW did not start");
    return;
  }
  rx_queue = xQueueCreate(8, sizeof(RxItem));
  if (rx_queue == NULL) return;
  esp_now_register_recv_cb(onEspNowRecv);

  setPeer(BROADCAST_MAC, NULL);
  if (link_state == LINK_PAIRED) setPeer(peer_mac, link_key);
  radio_ok = true;

  unsigned long now = millis();
  last_pair_req_ms = now - CYD_LINK_PAIR_REQ_MS;   // first request or hello goes out straight away
  last_hello_ms = now - CYD_LINK_HELLO_MS;
  last_get_chans_ms = now - 2000;                  // and the first channel list request is not held back
  Serial.printf("Link: started, %s\n", link_state == LINK_PAIRED ? "paired" : "no partner yet");
}

static void linkLoop() {
  if (!radio_ok) return;

  RxItem item;
  for (int i = 0; i < 8 && xQueueReceive(rx_queue, &item, 0) == pdTRUE; i++) {
    handlePacket(item.mac, item.data, item.len);
  }

  unsigned long now = millis();
  if (link_state == LINK_UNPAIRED) {
    if (now - last_pair_req_ms >= CYD_LINK_PAIR_REQ_MS) {
      last_pair_req_ms = now;
      sendSimple(BROADCAST_MAC, CYD_PKT_PAIR_REQ);
    }
  } else if (link_state == LINK_PAIRING) {
    if (now - pairing_started_ms >= CYD_LINK_PAIR_WAIT_MS) {
      esp_now_del_peer(peer_mac);                  // the 1W2 never answered: start again
      link_state = LINK_UNPAIRED;
      Serial.println("Link: pairing not finished, asking again");
    } else if (now - last_pair_done_ms >= CYD_LINK_PAIR_DONE_MS) {
      last_pair_done_ms = now;
      sendSimple(peer_mac, CYD_PKT_PAIR_DONE);
    }
  } else if (now - last_hello_ms >= CYD_LINK_HELLO_MS) {
    last_hello_ms = now;
    sendSimple(peer_mac, CYD_PKT_HELLO);
  }

  bool linked = isLinked();
  if (linked != was_linked) {
    was_linked = linked;
    dirty = true;
    Serial.printf("Link: %s\n", linked ? "up" : "down");
  }
}

// ---- drawing ---------------------------------------------------------------------

// Built-in font is 6 x 8 pixels per character at size 1
static int textW(const char* s, int size) { return (int)strlen(s) * 6 * size; }

static void drawText(int x, int y, const char* s, int size, uint16_t col) {
  lcd.setTextSize(size);
  lcd.setTextColor(col);
  lcd.setCursor(x, y);
  lcd.print(s);
}

// Text centred in the box x..x+w, y..y+h
static void drawTextIn(int x, int y, int w, int h, const char* s, int size, uint16_t col) {
  drawText(x + (w - textW(s, size)) / 2, y + (h - 8 * size) / 2, s, size, col);
}

// An outlined button with its label centred
static void drawButton(int x, int y, int w, int h, const char* label, uint16_t col) {
  lcd.drawRect(x, y, w, h, col);
  drawTextIn(x, y, w, h, label, 2, col);
}

// Header: optional back button on the left, title, optional SET button on the right
static void drawHeader(const char* title, bool back, bool set) {
  lcd.fillRect(0, 0, SCREEN_W, HEADER_H, COL_BG);
  int x = 4;
  int room = SCREEN_W - 8;
  if (back) {
    drawButton(0, 2, BTN_W, HEADER_H - 5, "<", COL_GREY);
    x = BTN_W + 8;
    room -= BTN_W + 4;
  }
  if (set) {
    drawButton(SCREEN_W - BTN_W, 2, BTN_W, HEADER_H - 5, "SET", COL_GREY);
    room -= BTN_W + 4;
  }
  char cut[24];
  fitText(cut, title, room / 12 < 20 ? room / 12 : 20);
  drawText(x, 7, cut, 2, COL_LIGHT_GREY);
  lcd.fillRect(0, HEADER_H - 2, SCREEN_W, 1, COL_TEXT);
}

static void drawPairing() {
  drawHeader("CYD screen", false, true);
  drawTextIn(0, 90, SCREEN_W, 16, "Looking for", 2, COL_TEXT);
  drawTextIn(0, 112, SCREEN_W, 16, "the T-Beam", 2, COL_TEXT);
  if (!radio_ok) {
    drawTextIn(0, 160, SCREEN_W, 8, "The radio did not start.", 1, COL_ORANGE);
  } else if (link_state == LINK_PAIRING) {
    drawTextIn(0, 160, SCREEN_W, 8, "Found one, pairing...", 1, COL_GREY);
  } else {
    drawTextIn(0, 160, SCREEN_W, 8, "Switch the T-Beam on. It pairs by", 1, COL_GREY);
    drawTextIn(0, 172, SCREEN_W, 8, "itself if it has no CYD screen yet.", 1, COL_GREY);
    drawTextIn(0, 196, SCREEN_W, 8, "If its CYD screen page says paired,", 1, COL_GREY);
    drawTextIn(0, 208, SCREEN_W, 8, "long press there to forget, then wait.", 1, COL_GREY);
  }
}

static void drawChannels() {
  drawHeader("Channels", false, true);
  if (!isLinked()) drawText(108, 11, "no link", 1, COL_ORANGE);

  int total = usedChannelCount();
  if (total == 0) {
    drawTextIn(0, 120, SCREEN_W, 8, isLinked() ? "No channels on the T-Beam yet" : "Waiting for the T-Beam", 1, COL_GREY);
    return;
  }

  int pages = (total + ROWS - 1) / ROWS;
  int seen = 0;
  int row = 0;
  for (int i = 0; i < CYD_LINK_MAX_CHANNELS && row < ROWS; i++) {
    if (!channels[i].used) continue;
    if (seen++ < chan_page * ROWS) continue;
    int y = LIST_Y + row * ROW_H;
    lcd.drawRect(0, y, SCREEN_W, ROW_H - 2, COL_LIGHT_GREY);

    int name_room = SCREEN_W - 16;
    if (channels[i].unread > 0) {
      char num[8];
      snprintf(num, sizeof(num), "%u", (unsigned)channels[i].unread);
      int bw = textW(num, 2) + 10;
      lcd.fillRect(SCREEN_W - bw - 4, y + 6, bw, ROW_H - 14, COL_LIGHT_GREY);
      drawTextIn(SCREEN_W - bw - 4, y + 6, bw, ROW_H - 14, num, 2, COL_BG);
      name_room -= bw + 6;
    }
    char shown[CYD_LINK_NAME_LEN];
    char cut[CYD_LINK_NAME_LEN];
    copyAscii(shown, channels[i].name, sizeof(shown));
    fitText(cut, shown, name_room / 12);
    drawText(8, y + 11, cut, 2, COL_TEXT);
    row++;
  }

  if (pages > 1) {
    char pg[24];
    snprintf(pg, sizeof(pg), "%d/%d", chan_page + 1, pages);
    drawButton(0, FOOTER_Y, 80, FOOTER_H, "<", COL_LIGHT_GREY);
    drawTextIn(80, FOOTER_Y, 80, FOOTER_H, pg, 2, COL_GREY);
    drawButton(160, FOOTER_Y, 80, FOOTER_H, ">", COL_LIGHT_GREY);
  }
}

static void drawMessages() {
  char shown[CYD_LINK_NAME_LEN];
  copyAscii(shown, (open_chan >= 0) ? channels[open_chan].name : "", sizeof(shown));
  drawHeader(shown, true, false);

  // All the wrapped lines of this channel, oldest first; show one page of them
  int total = 0;
  for (int i = 0; i < msg_count; i++) {
    if (msgAt(i)->chan == open_chan) total += countLines(msgAt(i)->text);
  }
  int max_scroll = total > MSG_LINES ? total - MSG_LINES : 0;
  if (msg_scroll > max_scroll) msg_scroll = max_scroll;
  if (msg_scroll < 0) msg_scroll = 0;
  int first = total > MSG_LINES ? total - MSG_LINES - msg_scroll : 0;

  if (total == 0) {
    drawTextIn(0, 120, SCREEN_W, 8, "No messages yet", 1, COL_GREY);
  }

  int line = 0;
  for (int i = 0; i < msg_count; i++) {
    Msg* m = msgAt(i);
    if (m->chan != open_chan) continue;
    const char* p = m->text;
    bool first_of_msg = true;
    do {
      const char* next;
      int n = wrapLine(p, MSG_COLS, &next);
      if (line >= first && line < first + MSG_LINES) {
        int y = MSG_Y + (line - first) * MSG_LINE_H;
        if (first_of_msg && line > first) lcd.fillRect(0, y - 2, SCREEN_W, 1, COL_DARK_GREY);   // rule above each message
        char buf[MSG_COLS + 1];
        memcpy(buf, p, n);
        buf[n] = 0;
        drawText(MSG_X, y, buf, 2, COL_TEXT);
      }
      first_of_msg = false;
      line++;
      p = next;
    } while (*p != 0);
  }

  uint16_t up_col = (msg_scroll < max_scroll) ? COL_LIGHT_GREY : COL_DARK_GREY;   // dim when there is nothing further
  uint16_t dn_col = (msg_scroll > 0) ? COL_LIGHT_GREY : COL_DARK_GREY;
  drawButton(0, FOOTER_Y, 120, FOOTER_H, "Up", up_col);
  drawButton(120, FOOTER_Y, 120, FOOTER_H, "Down", dn_col);
}

static void drawSettings() {
  drawHeader("Settings", true, false);
  drawButton(10, 50, 220, 60, "Calibrate touch", COL_LIGHT_GREY);
  if (link_state != LINK_UNPAIRED) drawButton(10, 130, 220, 60, "Forget T-Beam", COL_LIGHT_GREY);

  char line[40];
  snprintf(line, sizeof(line), "Panel: %s", panel_is_st7789 ? "ST7789" : "ILI9341");
  drawText(10, 220, line, 1, COL_GREY);
  const char* link = "no T-Beam paired";
  if (!radio_ok) link = "radio did not start";
  else if (isLinked()) link = "linked";
  else if (link_state == LINK_PAIRED) link = "paired, T-Beam not in reach";
  snprintf(line, sizeof(line), "Link: %s", link);
  drawText(10, 234, line, 1, COL_GREY);
}

static void drawConfirmForget() {
  drawHeader("Settings", false, false);
  drawTextIn(0, 70, SCREEN_W, 16, "Forget this T-Beam?", 2, COL_TEXT);
  drawTextIn(0, 110, SCREEN_W, 8, "To pair the two again, also long press", 1, COL_GREY);
  drawTextIn(0, 122, SCREEN_W, 8, "on the T-Beam's CYD screen page.", 1, COL_GREY);
  drawButton(10, 190, 105, 60, "Yes", COL_ORANGE);
  drawButton(125, 190, 105, 60, "No", COL_LIGHT_GREY);
}

static void drawScreen() {
  lcd.fillScreen(COL_BG);
  switch (screen) {
    case SCR_PAIRING:        drawPairing();       break;
    case SCR_CHANNELS:       drawChannels();      break;
    case SCR_MESSAGES:       drawMessages();      break;
    case SCR_SETTINGS:       drawSettings();      break;
    case SCR_CONFIRM_FORGET: drawConfirmForget(); break;
  }
}

// ---- touch calibration -----------------------------------------------------------

// Press and hold the four corner arrows; the result is saved for next start-up.
// LovyanGFX's routine wants 8 pairs of matching readings per arrow, about a
// tenth of a second of steady contact, so a hold works where a quick tap does not.
static void runCalibration() {
  uint16_t cal[8];
  lcd.fillScreen(COL_BG);
  drawTextIn(0, 130, SCREEN_W, 16, "Hold each arrow", 2, COL_TEXT);
  drawTextIn(0, 160, SCREEN_W, 8, "press and hold its tip until it goes", 1, COL_GREY);
  lcd.calibrateTouch(cal, COL_TEXT, COL_BG, 20);
  prefs.putBytes("cal", cal, sizeof(cal));
  dirty = true;
  last_activity_ms = millis();
}

// True if the panel is pressed for all of BOOT_HOLD_MS, starting now
static bool heldAtStartup() {
  lgfx::touch_point_t tp;
  if (lcd.getTouchRaw(&tp) == 0) return false;
  lcd.fillScreen(COL_BG);
  drawTextIn(0, 140, SCREEN_W, 16, "Keep holding", 2, COL_TEXT);
  drawTextIn(0, 170, SCREEN_W, 8, "to calibrate the touch panel", 1, COL_GREY);
  unsigned long start = millis();
  int misses = 0;
  while (millis() - start < BOOT_HOLD_MS) {
    if (lcd.getTouchRaw(&tp) == 0) {
      if (++misses >= 3) return false;
    } else {
      misses = 0;
    }
    delay(20);
  }
  return true;
}

// ---- taps -------------------------------------------------------------------------

static void openChannelAtRow(int row) {
  int seen = 0;
  for (int i = 0; i < CYD_LINK_MAX_CHANNELS; i++) {
    if (!channels[i].used) continue;
    if (seen++ == chan_page * ROWS + row) {
      open_chan = i;
      channels[i].unread = 0;
      msg_scroll = 0;
      screen = SCR_MESSAGES;
      return;
    }
  }
}

// Acts on a finished tap at screen position x, y
static void onTap(int x, int y) {
  bool in_header = (y < HEADER_H);
  bool on_back = in_header && x < BTN_W;
  bool on_set = in_header && x >= SCREEN_W - BTN_W;

  switch (screen) {
    case SCR_PAIRING:
      if (on_set) screen = SCR_SETTINGS;
      break;

    case SCR_CHANNELS:
      if (on_set) {
        screen = SCR_SETTINGS;
      } else if (y >= LIST_Y && y < LIST_Y + ROWS * ROW_H) {
        openChannelAtRow((y - LIST_Y) / ROW_H);
      } else if (y >= FOOTER_Y) {
        int pages = (usedChannelCount() + ROWS - 1) / ROWS;
        if (x < 80 && chan_page > 0) chan_page--;
        else if (x >= 160 && chan_page < pages - 1) chan_page++;
      }
      break;

    case SCR_MESSAGES:
      if (on_back) {
        if (open_chan >= 0) channels[open_chan].unread = 0;
        open_chan = -1;
        screen = SCR_CHANNELS;
      } else if (y >= FOOTER_Y) {
        if (x < 120) msg_scroll += MSG_LINES - 1;     // drawMessages() keeps it in range
        else         msg_scroll -= MSG_LINES - 1;
      }
      break;

    case SCR_SETTINGS:
      if (on_back) {
        screen = (link_state == LINK_PAIRED) ? SCR_CHANNELS : SCR_PAIRING;
      } else if (y >= 50 && y < 110) {
        runCalibration();
      } else if (y >= 130 && y < 190 && link_state != LINK_UNPAIRED) {
        screen = SCR_CONFIRM_FORGET;
      }
      break;

    case SCR_CONFIRM_FORGET:
      if (y >= 190 && y < 250) {
        if (x < 120) {
          linkForget();
          screen = SCR_PAIRING;
        } else {
          screen = SCR_SETTINGS;
        }
      }
      break;
  }
  dirty = true;
}

// A resistive panel reads less steadily as the stylus lands and lifts, so the
// position used is the reading before the last one of each press, and a press
// only counts as finished after three "not touched" readings in a row (30 ms).
// While the screen is off a press does nothing except, held for WAKE_HOLD_MS,
// switch the screen back on.
static void touchLoop() {
  static bool down = false;
  static bool ignore_press = false;     // this press began with the screen off
  static int  samples = 0;
  static int  cur_x = 0, cur_y = 0, prev_x = 0, prev_y = 0;
  static int  up_count = 0;
  static unsigned long down_at = 0;

  lgfx::touch_point_t tp;
  bool now = lcd.getTouch(&tp) > 0;

  if (now) {
    up_count = 0;
    if (!down) {
      down = true;
      samples = 0;
      down_at = millis();
      ignore_press = !screen_on;
    }
    prev_x = cur_x; prev_y = cur_y;
    cur_x = tp.x; cur_y = tp.y;
    samples++;
    if (screen_on) {
      last_activity_ms = millis();
    } else if (millis() - down_at >= WAKE_HOLD_MS) {
      screen_on = true;
      last_activity_ms = millis();
      drawScreen();
      dirty = false;
      lcd.setBrightness(BRIGHTNESS);
    }
  } else if (down) {
    up_count++;
    if (up_count >= 3) {
      down = false;
      up_count = 0;
      if (!ignore_press) {
        if (samples >= 2) onTap(prev_x, prev_y);
        else              onTap(cur_x, cur_y);
      }
    }
  }
}

// ---- start-up and main loop ------------------------------------------------------

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.println("CYD screen for the T-Beam 1W2");

  detectPanel();
  lcd.selectPanel(panel_is_st7789);
  lcd.init();
  lcd.setRotation(0);              // portrait, USB socket at the bottom
  lcd.setBrightness(BRIGHTNESS);
  lcd.setTextWrap(false);

  prefs.begin(PREFS_NAMESPACE, false);
  uint16_t cal[8];
  bool have_cal = (prefs.getBytesLength("cal") == sizeof(cal));
  if (have_cal) {
    prefs.getBytes("cal", cal, sizeof(cal));
    lcd.setTouchCalibrate(cal);
  }
  if (!have_cal || heldAtStartup()) runCalibration();

  linkBegin();
  screen = (link_state == LINK_PAIRED) ? SCR_CHANNELS : SCR_PAIRING;
  last_activity_ms = millis();
  dirty = true;
}

void loop() {
  linkLoop();

  // Keep the screen in step with the link: no partner -> pairing screen, and back
  if (link_state == LINK_PAIRED && screen == SCR_PAIRING) {
    screen = SCR_CHANNELS;
    dirty = true;
  } else if (link_state != LINK_PAIRED && (screen == SCR_CHANNELS || screen == SCR_MESSAGES)) {
    screen = SCR_PAIRING;
    dirty = true;
  }
  static LinkState shown_link_state = LINK_UNPAIRED;
  if (link_state != shown_link_state) {
    shown_link_state = link_state;
    dirty = true;
  }

  touchLoop();

  if (screen_on && millis() - last_activity_ms >= SCREEN_OFF_MS) {
    screen_on = false;
    lcd.setBrightness(0);
  }
  if (screen_on && dirty) {
    dirty = false;
    drawScreen();
  }
  delay(10);
}