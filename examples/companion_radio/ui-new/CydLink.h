// Link from the T-Beam 1W2 to a Freenove 2.8 inch CYD touch screen over ESP-NOW.
// Only compiled into builds with -D CYD_LINK=1 (ESP32 only). The CYD's own
// firmware is in examples/cyd_remote; the packets are in CydLinkProto.h there.
//
// What this end does:
//   - pairs with the first CYD it hears while it has no partner, then keeps that
//     partner's address and a key in flash and ignores every other board
//   - answers the CYD's hellos, and sends it the channel list when asked
//   - passes on each channel message the 1W2 receives
#pragma once

#if defined(CYD_LINK) && defined(ESP32)

#include <Arduino.h>
#include <helpers/ChannelDetails.h>

class CydLink {
  enum State : uint8_t {
    UNPAIRED,     // no partner: listening for a CYD's pairing request
    OFFER_SENT,   // key sent to a CYD, waiting to hear the send finished
    WAIT_DONE,    // waiting for that CYD's first encrypted packet
    PAIRED
  };

  bool    _started;
  uint8_t _state;
  uint8_t _peer[6];                 // partner's address
  uint8_t _key[16];                 // link key
  unsigned long _step_started;      // when the current pairing step began
  unsigned long _last_heard;        // when the partner was last heard
  bool    _heard;                   // partner heard since start-up
  int     _chan_pos;                // channel list transfer: slot being sent, -1 = none running
  bool    _chan_waiting;            // a packet of that transfer is on its way
  uint8_t _chan_tries;              // extra goes used for the packet on its way
  unsigned long _chan_sent_at;      // when it went out

  void handlePacket(const uint8_t* mac, const uint8_t* data, int len);
  void dropPending();
  void sendStatus();
  void sendListPacket();

public:
  CydLink() : _started(false), _state(UNPAIRED), _step_started(0), _last_heard(0),
              _heard(false), _chan_pos(-1), _chan_waiting(false), _chan_tries(0), _chan_sent_at(0) { }

  void begin();      // call once, after the mesh has started
  void loop();       // call from the main loop

  bool isPaired() const { return _state == PAIRED; }
  bool isLinked() const;   // paired, and the CYD was heard in the last few seconds
  void forget();           // drop the partner; the next CYD heard asking will be paired

  // A channel message arrived on the 1W2 (text is "Name: message")
  void onChannelMessage(const ChannelDetails& channel, const char* text);
};

extern CydLink cyd_link;

#endif
