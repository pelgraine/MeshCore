// Packets for the link between the T-Beam 1W2 and the Freenove 2.8 inch CYD touch
// screen, carried over ESP-NOW. Both firmwares include this one file, so the two
// ends always agree:
//   - T-Beam 1W2 side: examples/companion_radio/ui-new/CydLink.cpp (builds with -D CYD_LINK=1)
//   - CYD side:        examples/cyd_remote/main.cpp
//
// Pairing (first time only; nothing is encrypted until it is done):
//   CYD   -> everyone : PAIR_REQ     "I have no partner"
//   1W2   -> CYD      : PAIR_OFFER   a new random key (only a 1W2 with no partner answers)
//   CYD   -> 1W2      : PAIR_DONE    first encrypted packet, repeated until answered
//   1W2   -> CYD      : STATUS       both ends now save the partner's address and the key
// After that every packet is encrypted by ESP-NOW with that key, and each end only
// listens to its partner's address.
//
// Normal running:
//   CYD -> 1W2 : HELLO every few seconds        1W2 -> CYD : STATUS (channel count and signature,
//                                                             the 1W2's clock and node name)
//   CYD -> 1W2 : GET_CHANS when its list differs 1W2 -> CYD : one CHAN per channel, then CHANS_END
//   1W2 -> CYD : MSG for each channel message the 1W2 receives
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define CYD_LINK_WIFI_CHANNEL   1      // both ends stay on this Wi-Fi channel
#define CYD_LINK_VERSION        1
#define CYD_LINK_KEY_LEN        16
#define CYD_LINK_NAME_LEN       32     // channel name with its end marker (as ChannelDetails::name)
#define CYD_LINK_TEXT_MAX       200    // message text ("Name: text") with its end marker
#define CYD_LINK_MAX_CHANNELS   40     // most channels any 1W2 build has (MAX_GROUP_CHANNELS)

#define CYD_LINK_HELLO_MS       3000   // the CYD says hello this often
#define CYD_LINK_ALIVE_MS       10000  // nothing heard for this long = not linked
#define CYD_LINK_PAIR_REQ_MS    2000   // an unpaired CYD asks this often
#define CYD_LINK_PAIR_DONE_MS   500    // PAIR_DONE is repeated this often until answered
#define CYD_LINK_PAIR_WAIT_MS   5000   // an unfinished pairing is dropped after this long

enum CydPktType {
  CYD_PKT_PAIR_REQ   = 1,
  CYD_PKT_PAIR_OFFER = 2,
  CYD_PKT_PAIR_DONE  = 3,
  CYD_PKT_HELLO      = 4,
  CYD_PKT_STATUS     = 5,
  CYD_PKT_GET_CHANS  = 6,
  CYD_PKT_CHAN       = 7,
  CYD_PKT_CHANS_END  = 8,
  CYD_PKT_MSG        = 9
};

struct __attribute__((packed)) CydPktHeader {
  uint8_t magic[2];      // 'M', 'C'
  uint8_t version;
  uint8_t type;          // CydPktType
};

// PAIR_REQ, PAIR_DONE, HELLO and GET_CHANS are a header only

struct __attribute__((packed)) CydPktPairOffer {
  CydPktHeader h;
  uint8_t key[CYD_LINK_KEY_LEN];
};

// STATUS and CHANS_END
struct __attribute__((packed)) CydPktChanSummary {
  CydPktHeader h;
  uint8_t  chan_count;   // channels in use on the 1W2
  uint32_t chan_sig;     // signature of their slots and names (cydSigAdd)
};

// STATUS as newer 1W2 firmware sends it: the summary, then the 1W2's clock and name.
// Older 1W2 firmware sends only the summary; the CYD accepts either length.
struct __attribute__((packed)) CydPktStatus {
  CydPktChanSummary s;
  uint32_t time_now;     // 1W2 clock, seconds since 1970 (UTC); below 1700000000 = not set
  int8_t   tz_offset;    // hours to add for local time (the 1W2's tz_offset setting)
  char     node_name[CYD_LINK_NAME_LEN];
};

struct __attribute__((packed)) CydPktChan {
  CydPktHeader h;
  uint8_t idx;           // channel slot on the 1W2
  char    name[CYD_LINK_NAME_LEN];
};

struct __attribute__((packed)) CydPktMsg {
  CydPktHeader h;
  uint8_t  chan_idx;
  uint32_t timestamp;    // 1W2 clock when the message arrived (seconds)
  char     text[CYD_LINK_TEXT_MAX];   // only the used part and its end marker are sent
};

static inline void cydPktInit(CydPktHeader* h, uint8_t type) {
  h->magic[0] = 'M';
  h->magic[1] = 'C';
  h->version = CYD_LINK_VERSION;
  h->type = type;
}

// True when data is one of our packets and at least need bytes long
static inline bool cydPktValid(const uint8_t* data, int len, size_t need) {
  if (len < (int)sizeof(CydPktHeader) || len < (int)need) return false;
  return data[0] == 'M' && data[1] == 'C' && data[2] == CYD_LINK_VERSION;
}

// Signature of a channel list: start with cydSigStart(), then cydSigAdd() for each
// channel in use, in slot order. Both ends work it out the same way, so the CYD can
// tell when its copy of the list is out of date.
static inline uint32_t cydSigStart() { return 2166136261u; }
static inline uint32_t cydSigAdd(uint32_t sig, uint8_t idx, const char* name) {
  sig = (sig ^ idx) * 16777619u;
  for (int i = 0; i < CYD_LINK_NAME_LEN - 1 && name[i] != 0; i++) {
    sig = (sig ^ (uint8_t)name[i]) * 16777619u;
  }
  sig = (sig ^ 0xFFu) * 16777619u;   // end of this name
  return sig;
}
