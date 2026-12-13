// Touch screen for the T-Beam 1W2, on a Freenove 2.8 inch CYD (ESP32, 240 x 320).
//
// The CYD is not a MeshCore node. It talks to one T-Beam 1W2 over ESP-NOW (the
// 1W2 runs env LilyGo_TBeam_1W2_companion_radio_ble_cyd) and shows what the 1W2
// passes on. Packets: CydLinkProto.h. Display and touch: CydDisplay.h.
//
// This version has:
//   - pairing with a 1W2 that has no partner (by itself, the first time)
//   - a home screen in the style of Meck Watch: the 1W2's node name and clock,
//     and tiles for Messages and Settings
//   - the channel list with unread counts (tap a channel to open it)
//   - the messages of a channel as they arrive (kept in memory only: they are
//     gone when the CYD restarts, and messages sent while the CYD is off or out
//     of reach are not caught up yet)
//   - a settings screen: calibrate the touch panel, forget the T-Beam, screen-off
//     time, screen brightness
//   - the screen switches off after the chosen time without a touch (5 minutes
//     unless changed in Settings); press and hold anywhere for WAKE_HOLD_MS to
//     switch it back on (taps do nothing while it is off)
//   - holding the screen during start-up for BOOT_HOLD_MS runs the touch
//     calibration, for when the buttons cannot be hit any more
// Not yet: writing and sending messages.
//
// Colours: Meck Watch greys on black, as in the CYD screen test. Home tiles as on
// Meck Watch: white icon and label on dark navy with a coloured, rounded border.
// Text is in the smooth proportional FreeSans fonts that come with LovyanGFX (the
// family of Meck's "Classic" font style).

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

static const unsigned long WAKE_HOLD_MS  = 750;     // hold this long to switch the screen back on (Meck Watch's long press)
static const unsigned long BOOT_HOLD_MS  = 2000;    // hold this long at start-up to calibrate the touch panel

// Screen-off times and brightness levels offered in Settings. A tap on the setting
// moves to the next one; the choice is saved.
static const uint16_t SCREEN_OFF_SECS[]  = { 30, 60, 120, 300, 600, 1800 };
static const int      SCREEN_OFF_COUNT   = 6;
static const int      SCREEN_OFF_DEFAULT = 3;       // 300 s = 5 minutes
static const uint8_t  BRIGHT_PERCENT[]   = { 25, 50, 75, 100 };
static const int      BRIGHT_COUNT       = 4;
static const int      BRIGHT_DEFAULT     = 2;       // 75 %
static uint8_t screen_off_idx = SCREEN_OFF_DEFAULT;
static uint8_t bright_idx     = BRIGHT_DEFAULT;

static unsigned long screenOffMs() { return (unsigned long)SCREEN_OFF_SECS[screen_off_idx] * 1000UL; }
static uint8_t brightnessNow()     { return (uint8_t)((int)BRIGHT_PERCENT[bright_idx] * 255 / 100); }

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
static const int MSG_LINE_H = 20;
static const int MSG_LINES  = 12;    // message lines per page
static const int MSG_X      = 6;
static const int MSG_W      = 226;   // widest a message line may be, in pixels
static const int MSG_LINE_MAX = 64;  // room for the characters of one message line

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
enum Screen { SCR_PAIRING, SCR_HOME, SCR_CHANNELS, SCR_MESSAGES, SCR_SETTINGS, SCR_CONFIRM_FORGET };
static Screen screen = SCR_PAIRING;

// Home screen tiles, two to a row. Icons are Meck Watch's 12 x 12 home icons
// (HomeIcons.h there): 2 bytes per row, highest bit first.
static const uint8_t ICON_ENVELOPE[] = {
  0xFF,0xF0, 0x80,0x10, 0xC0,0x30, 0xA0,0x50, 0x90,0x90, 0x89,0x10,
  0x86,0x10, 0x80,0x10, 0x80,0x10, 0x80,0x10, 0x80,0x10, 0xFF,0xF0,
};
static const uint8_t ICON_SLIDERS[] = {
  0x22,0x20, 0x22,0x20, 0x72,0x70, 0x72,0x70, 0x27,0x20, 0x27,0x20,
  0x22,0x20, 0x72,0x20, 0x72,0x70, 0x22,0x70, 0x22,0x20, 0x22,0x20,
};
struct Tile {
  const uint8_t* icon;
  const char*    label;
  uint16_t       border;
  Screen         target;
};
static const Tile TILES[] = {
  { ICON_ENVELOPE, "Messages", 0x0CB1, SCR_CHANNELS },   // Meck Watch's Messages border colour
  { ICON_SLIDERS,  "Settings", 0xC618, SCR_SETTINGS },   // light grey (Meck Watch uses green here)
};
static const int      TILE_COUNT = 2;
static const int      TILE_W = 108, TILE_H = 84, TILE_GAP = 8, TILE_X0 = 8, TILE_Y0 = 56;
static const uint16_t TILE_FILL = 0x18C5;                 // Meck Watch's dark navy

// What the 1W2 says about itself (newer 1W2 firmware only), for the home screen
static char     node_name[CYD_LINK_NAME_LEN] = "";
static bool     clock_valid = false;
static uint32_t clock_base = 0;            // 1W2 clock when last heard, seconds since 1970
static unsigned long clock_base_ms = 0;    // our millis() at that moment
static int8_t   clock_tz = 0;
static int      shown_minute = -1;         // minute drawn in the home header, -1 = no clock drawn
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

// ---- fonts ------------------------------------------------------------------------
// Text styles: 1 = hints and status lines, 2 = bold (titles, tiles, buttons,
// channel names), 3 = message text. Styles 1 and 3 use the same regular font. The
// pixel figures were measured from the font data: ascent = top of the line box
// down to the baseline, cap = height of a capital letter (the line box is 18
// pixels high). The fonts have characters 20h to 7Eh only (plain ASCII).
static const int TXT_SMALL = 1, TXT_BOLD = 2, TXT_BODY = 3;
struct TextFont {
  const lgfx::IFont* font;
  int ascent;
  int cap;
};
static const TextFont TEXT_FONTS[4] = {
  { &fonts::FreeSans9pt7b,     13, 12 },   // (0 is not used)
  { &fonts::FreeSans9pt7b,     13, 12 },   // 1 hints
  { &fonts::FreeSansBold9pt7b, 13, 12 },   // 2 bold
  { &fonts::FreeSans9pt7b,     13, 12 },   // 3 message text
};

// Width of s in pixels in the given text style
static int textW(const char* s, int style) {
  lcd.setFont(TEXT_FONTS[style].font);
  lcd.setTextSize(1);
  return (int)lcd.textWidth(s);
}

// Width of each printable character in the message font, filled in at start-up,
// so that long messages can be wrapped without measuring every piece of them
static uint8_t body_adv[96];
static void measureBodyFont() {
  char one[2] = { 0, 0 };
  for (int c = 0x20; c < 0x7F; c++) {
    one[0] = (char)c;
    body_adv[c - 0x20] = (uint8_t)textW(one, TXT_BODY);
  }
}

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

// Copies src into dest (which must have room for 40 characters), cut with ".." at
// the end when it is wider than max_px pixels in the given text style
static void fitText(char* dest, const char* src, int style, int max_px) {
  int n = (int)strlen(src);
  if (n > 36) n = 36;
  memcpy(dest, src, n);
  dest[n] = 0;
  if (textW(dest, style) <= max_px) return;
  while (n > 0) {
    n--;
    dest[n] = '.';
    dest[n + 1] = '.';
    dest[n + 2] = 0;
    if (textW(dest, style) <= max_px) return;
  }
  dest[0] = 0;
}

// Finds the next display line of s: as many characters as fit in MSG_W pixels of
// the message font, broken at a space where there is one. Returns how many
// characters to draw; *next is where the line after it starts.
static int wrapLine(const char* s, const char** next) {
  int w = 0;
  int n = 0;
  int last_space = -1;
  while (s[n] != 0 && n < MSG_LINE_MAX - 1) {
    uint8_t c = (uint8_t)s[n];
    int adv = (c >= 0x20 && c < 0x7F) ? body_adv[c - 0x20] : body_adv[0];
    if (w + adv > MSG_W) break;
    if (c == ' ') last_space = n;
    w += adv;
    n++;
  }
  if (s[n] == 0) {
    *next = s + n;
    return n;
  }
  int brk = n;
  if (s[n] != ' ' && last_space > 0) brk = last_space;
  if (brk == 0) brk = 1;               // always move on
  const char* p = s + brk;
  while (*p == ' ') p++;
  *next = p;
  return brk;
}

static int countLines(const char* text) {
  int lines = 0;
  const char* p = text;
  do {
    wrapLine(p, &p);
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

static int totalUnread() {
  int n = 0;
  for (int i = 0; i < CYD_LINK_MAX_CHANNELS; i++) n += channels[i].unread;
  return n;
}

// Local time by the 1W2's clock, carried on from when it was last heard.
// False if the 1W2 has not sent its clock, or its clock is not set.
static bool clockNow(int* hh, int* mm) {
  if (!clock_valid) return false;
  uint32_t now = clock_base + (millis() - clock_base_ms) / 1000;
  if (now < 1700000000u) return false;
  int32_t local = (int32_t)(now % 86400u) + (int32_t)clock_tz * 3600;
  local = ((local % 86400) + 86400) % 86400;
  *hh = local / 3600;
  *mm = (local / 60) % 60;
  return true;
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
  node_name[0] = 0;
  clock_valid = false;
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
    if (len >= (int)sizeof(CydPktStatus)) {
      // newer 1W2 firmware: its clock and node name follow the summary
      const CydPktStatus* full = (const CydPktStatus*)data;
      clock_base = full->time_now;
      clock_base_ms = now;
      clock_tz = full->tz_offset;
      clock_valid = true;
      char raw[CYD_LINK_NAME_LEN];
      char shown[CYD_LINK_NAME_LEN];
      memcpy(raw, full->node_name, sizeof(raw));
      raw[sizeof(raw) - 1] = 0;
      copyAscii(shown, raw, sizeof(shown));
      if (strcmp(shown, node_name) != 0) {
        strcpy(node_name, shown);
        if (screen == SCR_HOME) dirty = true;
      }
    }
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

// Draws s in the given text style, with the top of its line box at y
static void drawText(int x, int y, const char* s, int style, uint16_t col) {
  lcd.setFont(TEXT_FONTS[style].font);
  lcd.setTextSize(1);
  lcd.setTextColor(col);
  lcd.setCursor(x, y);
  lcd.print(s);
}

// Where the line box must start for capital letters to sit in the middle of the
// band that starts at y and is h pixels high
static int textTop(int y, int h, int style) {
  return y + (h - TEXT_FONTS[style].cap) / 2 - (TEXT_FONTS[style].ascent - TEXT_FONTS[style].cap);
}

// Text centred in the box x..x+w, y..y+h
static void drawTextIn(int x, int y, int w, int h, const char* s, int style, uint16_t col) {
  drawText(x + (w - textW(s, style)) / 2, textTop(y, h, style), s, style, col);
}

// A button with a rounded outline and its label centred
static void drawButton(int x, int y, int w, int h, const char* label, uint16_t col) {
  lcd.drawRoundRect(x, y, w, h, 6, col);
  drawTextIn(x, y, w, h, label, TXT_BOLD, col);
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
  char cut[40];
  fitText(cut, title, TXT_BOLD, room);
  drawText(x, textTop(0, HEADER_H - 2, TXT_BOLD), cut, TXT_BOLD, COL_LIGHT_GREY);
  lcd.fillRect(0, HEADER_H - 2, SCREEN_W, 1, COL_TEXT);
}

static void drawPairing() {
  drawHeader("CYD screen", false, true);
  drawTextIn(0, 90, SCREEN_W, 16, "Looking for", 2, COL_TEXT);
  drawTextIn(0, 112, SCREEN_W, 16, "the T-Beam", 2, COL_TEXT);
  if (!radio_ok) {
    drawTextIn(0, 156, SCREEN_W, 8, "The radio did not start.", 1, COL_ORANGE);
  } else if (link_state == LINK_PAIRING) {
    drawTextIn(0, 156, SCREEN_W, 8, "Found one, pairing...", 1, COL_GREY);
  } else {
    drawTextIn(0, 156, SCREEN_W, 8, "Switch the T-Beam on.", 1, COL_GREY);
    drawTextIn(0, 176, SCREEN_W, 8, "It pairs by itself if it", 1, COL_GREY);
    drawTextIn(0, 196, SCREEN_W, 8, "has no CYD screen yet.", 1, COL_GREY);
    drawTextIn(0, 228, SCREEN_W, 8, "If its CYD screen page", 1, COL_GREY);
    drawTextIn(0, 248, SCREEN_W, 8, "says paired, long press", 1, COL_GREY);
    drawTextIn(0, 268, SCREEN_W, 8, "there to forget, then wait.", 1, COL_GREY);
  }
}

// One of the 12 x 12 icons, each dot drawn as a square of scale pixels
static void drawIcon(int x, int y, const uint8_t* icon, int scale, uint16_t col) {
  for (int row = 0; row < 12; row++) {
    uint16_t bits = (uint16_t)((icon[row * 2] << 8) | icon[row * 2 + 1]);
    for (int c = 0; c < 12; c++) {
      if (bits & (0x8000 >> c)) lcd.fillRect(x + c * scale, y + row * scale, scale, scale, col);
    }
  }
}

// Home header: the 1W2's node name on the left, its clock on the right
static void drawHomeHeader() {
  lcd.fillRect(0, 0, SCREEN_W, HEADER_H, COL_BG);
  int top = textTop(0, HEADER_H - 2, TXT_BOLD);
  int name_room = SCREEN_W - 8;
  int hh, mm;
  if (clockNow(&hh, &mm)) {
    char t[16];
    snprintf(t, sizeof(t), "%02d:%02d", hh, mm);
    int tw = textW(t, TXT_BOLD);
    drawText(SCREEN_W - 4 - tw, top, t, TXT_BOLD, COL_TEXT);
    name_room -= tw + 10;
    shown_minute = mm;
  } else {
    shown_minute = -1;
  }
  char cut[40];
  fitText(cut, node_name[0] != 0 ? node_name : "T-Beam", TXT_BOLD, name_room);
  drawText(4, top, cut, TXT_BOLD, COL_LIGHT_GREY);
  lcd.fillRect(0, HEADER_H - 2, SCREEN_W, 1, COL_TEXT);
}

static void drawHome() {
  drawHomeHeader();
  if (!isLinked()) drawText(8, 33, "no link to the T-Beam", 1, COL_ORANGE);

  int unread = totalUnread();
  for (int i = 0; i < TILE_COUNT; i++) {
    int tx = TILE_X0 + (i % 2) * (TILE_W + TILE_GAP);
    int ty = TILE_Y0 + (i / 2) * (TILE_H + TILE_GAP);
    lcd.fillRoundRect(tx, ty, TILE_W, TILE_H, 12, TILE_FILL);
    lcd.drawRoundRect(tx, ty, TILE_W, TILE_H, 12, TILES[i].border);
    lcd.drawRoundRect(tx + 1, ty + 1, TILE_W - 2, TILE_H - 2, 11, TILES[i].border);
    drawIcon(tx + (TILE_W - 36) / 2, ty + 10, TILES[i].icon, 3, COL_TEXT);
    drawTextIn(tx, ty + 56, TILE_W, 16, TILES[i].label, 2, COL_TEXT);
    if (TILES[i].target == SCR_CHANNELS && unread > 0) {
      // unread messages over all channels, top right of the Messages tile
      char num[12];
      snprintf(num, sizeof(num), "%d", unread > 999 ? 999 : unread);
      int bw = textW(num, 2) + 10;
      lcd.fillRoundRect(tx + TILE_W - bw - 6, ty + 6, bw, 22, 6, COL_LIGHT_GREY);
      drawTextIn(tx + TILE_W - bw - 6, ty + 6, bw, 22, num, 2, COL_BG);
    }
  }
}

static void drawChannels() {
  drawHeader("Channels", true, false);
  if (!isLinked()) drawText(SCREEN_W - 4 - textW("no link", 1), textTop(0, HEADER_H - 2, 1), "no link", 1, COL_ORANGE);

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
    lcd.drawRoundRect(0, y, SCREEN_W, ROW_H - 2, 6, COL_LIGHT_GREY);

    int name_room = SCREEN_W - 20;
    if (channels[i].unread > 0) {
      char num[8];
      snprintf(num, sizeof(num), "%u", (unsigned)channels[i].unread);
      int bw = textW(num, 2) + 12;
      lcd.fillRoundRect(SCREEN_W - bw - 6, y + 7, bw, ROW_H - 16, 6, COL_LIGHT_GREY);
      drawTextIn(SCREEN_W - bw - 6, y + 7, bw, ROW_H - 16, num, 2, COL_BG);
      name_room -= bw + 8;
    }
    char shown[CYD_LINK_NAME_LEN];
    char cut[40];
    copyAscii(shown, channels[i].name, sizeof(shown));
    fitText(cut, shown, TXT_BOLD, name_room);
    drawText(10, textTop(y, ROW_H - 2, TXT_BOLD), cut, TXT_BOLD, COL_TEXT);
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
      int n = wrapLine(p, &next);
      if (line >= first && line < first + MSG_LINES) {
        int y = MSG_Y + (line - first) * MSG_LINE_H;
        if (first_of_msg && line > first) lcd.fillRect(0, y - 1, SCREEN_W, 1, COL_DARK_GREY);   // rule above each message
        char buf[MSG_LINE_MAX];
        memcpy(buf, p, n);
        buf[n] = 0;
        drawText(MSG_X, y, buf, TXT_BODY, COL_TEXT);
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
  char line[40];
  drawButton(10, 36, 220, 44, "Calibrate touch", COL_LIGHT_GREY);
  if (link_state != LINK_UNPAIRED) drawButton(10, 88, 220, 44, "Forget T-Beam", COL_LIGHT_GREY);
  // tap to move to the next choice
  int secs = SCREEN_OFF_SECS[screen_off_idx];
  if (secs < 60) snprintf(line, sizeof(line), "Screen off: %d s", secs);
  else           snprintf(line, sizeof(line), "Screen off: %d min", secs / 60);
  drawButton(10, 140, 220, 44, line, COL_LIGHT_GREY);
  snprintf(line, sizeof(line), "Brightness: %d%%", (int)BRIGHT_PERCENT[bright_idx]);
  drawButton(10, 192, 220, 44, line, COL_LIGHT_GREY);

  snprintf(line, sizeof(line), "Panel: %s", panel_is_st7789 ? "ST7789" : "ILI9341");
  drawText(10, 246, line, 1, COL_GREY);
  const char* link = "no T-Beam paired";
  if (!radio_ok) link = "radio did not start";
  else if (isLinked()) link = "linked";
  else if (link_state == LINK_PAIRED) link = "paired, not in reach";
  snprintf(line, sizeof(line), "Link: %s", link);
  drawText(10, 266, line, 1, COL_GREY);
}

static void drawConfirmForget() {
  drawHeader("Settings", false, false);
  drawTextIn(0, 70, SCREEN_W, 16, "Forget this T-Beam?", 2, COL_TEXT);
  drawTextIn(0, 108, SCREEN_W, 8, "To pair the two again, also", 1, COL_GREY);
  drawTextIn(0, 128, SCREEN_W, 8, "long press on the T-Beam's", 1, COL_GREY);
  drawTextIn(0, 148, SCREEN_W, 8, "CYD screen page.", 1, COL_GREY);
  drawButton(10, 190, 105, 60, "Yes", COL_ORANGE);
  drawButton(125, 190, 105, 60, "No", COL_LIGHT_GREY);
}

static void drawScreen() {
  lcd.fillScreen(COL_BG);
  switch (screen) {
    case SCR_PAIRING:        drawPairing();       break;
    case SCR_HOME:           drawHome();          break;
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
  drawTextIn(0, 162, SCREEN_W, 8, "press and hold its tip", 1, COL_GREY);
  drawTextIn(0, 182, SCREEN_W, 8, "until it goes", 1, COL_GREY);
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
  drawTextIn(0, 172, SCREEN_W, 8, "to calibrate the touch panel", 1, COL_GREY);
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

    case SCR_HOME:
      for (int i = 0; i < TILE_COUNT; i++) {
        int tx = TILE_X0 + (i % 2) * (TILE_W + TILE_GAP);
        int ty = TILE_Y0 + (i / 2) * (TILE_H + TILE_GAP);
        if (x >= tx && x < tx + TILE_W && y >= ty && y < ty + TILE_H) screen = TILES[i].target;
      }
      break;

    case SCR_CHANNELS:
      if (on_back) {
        screen = SCR_HOME;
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
        screen = (link_state == LINK_PAIRED) ? SCR_HOME : SCR_PAIRING;
      } else if (y >= 36 && y < 80) {
        runCalibration();
      } else if (y >= 88 && y < 132 && link_state != LINK_UNPAIRED) {
        screen = SCR_CONFIRM_FORGET;
      } else if (y >= 140 && y < 184) {
        screen_off_idx = (uint8_t)((screen_off_idx + 1) % SCREEN_OFF_COUNT);
        prefs.putBytes("scroff", &screen_off_idx, 1);
      } else if (y >= 192 && y < 236) {
        bright_idx = (uint8_t)((bright_idx + 1) % BRIGHT_COUNT);
        prefs.putBytes("bright", &bright_idx, 1);
        lcd.setBrightness(brightnessNow());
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
      lcd.setBrightness(brightnessNow());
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
  lcd.setTextWrap(false);
  measureBodyFont();

  prefs.begin(PREFS_NAMESPACE, false);
  uint8_t saved;
  if (prefs.getBytesLength("scroff") == 1 && prefs.getBytes("scroff", &saved, 1) == 1 && saved < SCREEN_OFF_COUNT) screen_off_idx = saved;
  if (prefs.getBytesLength("bright") == 1 && prefs.getBytes("bright", &saved, 1) == 1 && saved < BRIGHT_COUNT) bright_idx = saved;
  lcd.setBrightness(brightnessNow());
  uint16_t cal[8];
  bool have_cal = (prefs.getBytesLength("cal") == sizeof(cal));
  if (have_cal) {
    prefs.getBytes("cal", cal, sizeof(cal));
    lcd.setTouchCalibrate(cal);
  }
  if (!have_cal || heldAtStartup()) runCalibration();

  linkBegin();
  screen = (link_state == LINK_PAIRED) ? SCR_HOME : SCR_PAIRING;
  last_activity_ms = millis();
  dirty = true;
}

void loop() {
  linkLoop();

  // Keep the screen in step with the link: no partner -> pairing screen, and back
  if (link_state == LINK_PAIRED && screen == SCR_PAIRING) {
    screen = SCR_HOME;
    dirty = true;
  } else if (link_state != LINK_PAIRED && (screen == SCR_HOME || screen == SCR_CHANNELS || screen == SCR_MESSAGES)) {
    screen = SCR_PAIRING;
    dirty = true;
  }
  static LinkState shown_link_state = LINK_UNPAIRED;
  if (link_state != shown_link_state) {
    shown_link_state = link_state;
    dirty = true;
  }

  touchLoop();

  if (screen_on && millis() - last_activity_ms >= screenOffMs()) {
    screen_on = false;
    lcd.setBrightness(0);
  }
  if (screen_on && dirty) {
    dirty = false;
    drawScreen();
  } else if (screen_on && screen == SCR_HOME) {
    // keep the home clock up to date: redraw only the header when the minute changes
    int hh, mm;
    int minute = clockNow(&hh, &mm) ? mm : -1;
    if (minute != shown_minute) drawHomeHeader();
  }
  delay(10);
}
