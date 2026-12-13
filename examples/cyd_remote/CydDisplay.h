// Display and touch for the Freenove 2.8 inch CYD (ESP32, 240 x 320, XPT2046 touch),
// as proven on the board with the CYD screen test:
//   - asks the panel which chip it has (Freenove fits either ILI9341 or ST7789 on
//     the same pins) and starts it as that kind
//   - reads the touch chip with Touch_CYD (see the notes above that class)
// Included by main.cpp only.
#pragma once


#define LGFX_USE_V1
#include <Arduino.h>
#include <Preferences.h>
#include <LovyanGFX.hpp>
// Which panel chip to start: 0 = ask the panel (default), 7789 or 9341 = use that one
#ifndef CYD_PANEL
  #define CYD_PANEL 0
#endif

// Panel pins
#define PIN_LCD_SCLK 14
#define PIN_LCD_MOSI 13
#define PIN_LCD_MISO 12
#define PIN_LCD_DC    2
#define PIN_LCD_CS   15

// ---- touch reading ----------------------------------------------------------
// On this board LovyanGFX's own XPT2046 reader needed many taps to notice a
// press. Its reader differs from the touch chip's datasheet and from the usual
// Arduino library for this chip (PaulStoffregen/XPT2046_Touchscreen) in two ways:
//   - on separate touch pins it switches the clock pin with no waits at all;
//     the datasheet asks for at least 200 ns high and 200 ns low on each clock
//     and at least 1.5 us of sampling time
//   - it only accepts a press above a fixed firmness, and over most of the
//     panel that level is higher than the usual library's (about 960 in the
//     middle of the panel against 300, on the same scale)
// Touch_CYD keeps LovyanGFX's pin set-up, calibration and rotation handling and
// replaces only the reading: at least 1 us on each half of every clock, the
// usual library's measuring order, and the firmness level below.

// Lowest firmness that counts as a press (pressure reading 1 + 4095 - pressure
// reading 2). 300 is the usual library's figure.
static const int TOUCH_Z_MIN = 300;

class Touch_CYD : public lgfx::Touch_XPT2046 {
  // One byte out and one byte in, highest bit first
  uint8_t xfer8(uint8_t out) {
    uint8_t in = 0;
    for (uint8_t mask = 0x80; mask != 0; mask >>= 1) {
      digitalWrite(_cfg.pin_mosi, (out & mask) ? HIGH : LOW);
      delayMicroseconds(1);
      digitalWrite(_cfg.pin_sclk, HIGH);
      if (digitalRead(_cfg.pin_miso)) in |= mask;
      delayMicroseconds(1);
      digitalWrite(_cfg.pin_sclk, LOW);
    }
    return in;
  }

  // Reads the answer to the command before, while sending the next command.
  // The 12-bit answer sits one bit down from the top of the 16 bits read.
  int16_t xfer16(uint8_t next_cmd) {
    uint16_t hi = xfer8(0);
    uint16_t lo = xfer8(next_cmd);
    return (int16_t)(((hi << 8) | lo) >> 3);
  }

  // Average of the two closest of three readings
  static int16_t closestTwoAvg(int16_t a, int16_t b, int16_t c) {
    int dab = abs(a - b), dac = abs(a - c), dbc = abs(b - c);
    if (dab <= dac && dab <= dbc) return (int16_t)((a + b) >> 1);
    if (dac <= dab && dac <= dbc) return (int16_t)((a + c) >> 1);
    return (int16_t)((b + c) >> 1);
  }

public:
  // Raw panel position in tp->x and tp->y (same two channels as LovyanGFX's
  // reader: x from command D1h, y from command 91h), firmness in tp->size
  uint_fast8_t getTouchRaw(lgfx::touch_point_t* tp, uint_fast8_t count) override {
    if (!_inited || count == 0) return 0;
    tp->size = 0;

    int16_t d[6] = { 0, 0, 0, 0, 0, 0 };
    digitalWrite(_cfg.pin_cs, LOW);
    xfer8(0xB1);                    // ask for pressure reading 1
    int z1 = xfer16(0xC1);          // read it, ask for pressure reading 2
    int z2 = xfer16(0x91);          // read it, ask for a position reading
    int z = z1 + 4095 - z2;
    if (z >= TOUCH_Z_MIN) {
      xfer16(0x91);                 // the first position reading is thrown away
      d[0] = xfer16(0xD1);
      d[1] = xfer16(0x91);
      d[2] = xfer16(0xD1);
      d[3] = xfer16(0x91);
    }
    d[4] = xfer16(0xD0);            // last command also lets the chip power down
    d[5] = xfer16(0);
    digitalWrite(_cfg.pin_cs, HIGH);

    if (z < TOUCH_Z_MIN) return 0;
    tp->y    = closestTwoAvg(d[0], d[2], d[4]);
    tp->x    = closestTwoAvg(d[1], d[3], d[5]);
    tp->size = (uint16_t)z;
    return 1;
  }
};

class LGFX_CYD : public lgfx::LGFX_Device {
  lgfx::Panel_ILI9341 _panel_ili9341;
  lgfx::Panel_ST7789  _panel_st7789;
  lgfx::Bus_SPI       _bus_instance;
  lgfx::Light_PWM     _light_instance;
  Touch_CYD           _touch_instance;

  // Same settings for either panel chip; each keeps its own other defaults
  template <typename PANEL> void configPanel(PANEL& panel) {
    auto cfg = panel.config();
    cfg.pin_cs   = PIN_LCD_CS;
    cfg.pin_rst  = -1;      // panel reset is tied to the board reset
    cfg.pin_busy = -1;
    cfg.memory_width   = 240;
    cfg.memory_height  = 320;
    cfg.panel_width    = 240;
    cfg.panel_height   = 320;
    cfg.offset_x       = 0;
    cfg.offset_y       = 0;
    cfg.offset_rotation = 0;
    cfg.readable   = true;
    cfg.invert     = false;
    cfg.rgb_order  = false;
    cfg.dlen_16bit = false;
    cfg.bus_shared = false;
    panel.config(cfg);
  }

public:
  LGFX_CYD(void) {
    configPanel(_panel_ili9341);
    configPanel(_panel_st7789);

    {
      auto cfg = _light_instance.config();
      cfg.pin_bl      = 21;
      cfg.invert      = false;
      cfg.freq        = 12000;
      cfg.pwm_channel = 7;
      _light_instance.config(cfg);
    }

    {
      auto cfg = _touch_instance.config();
      cfg.pin_int    = -1;
      cfg.bus_shared = false;
      cfg.spi_host   = -1;    // touch chip is on its own pins, driven in software
      cfg.pin_sclk   = 25;
      cfg.pin_mosi   = 32;
      cfg.pin_miso   = 39;
      cfg.pin_cs     = 33;
      _touch_instance.config(cfg);
    }
  }

  // Choose the panel chip. Call once, before init().
  void selectPanel(bool st7789) {
    {
      auto cfg = _bus_instance.config();
      cfg.spi_host   = HSPI_HOST;
      cfg.spi_mode   = 0;
      cfg.freq_write = st7789 ? 80000000 : 40000000;   // Freenove's and LovyanGFX's figures for each chip
      cfg.freq_read  = 16000000;
      cfg.spi_3wire  = false;
      cfg.use_lock   = true;
      cfg.pin_sclk = PIN_LCD_SCLK;
      cfg.pin_mosi = PIN_LCD_MOSI;
      cfg.pin_miso = PIN_LCD_MISO;
      cfg.pin_dc   = PIN_LCD_DC;
      _bus_instance.config(cfg);
    }
    if (st7789) {
      _panel_st7789.setBus(&_bus_instance);
      _panel_st7789.setLight(&_light_instance);
      _panel_st7789.setTouch(&_touch_instance);
      setPanel(&_panel_st7789);
    } else {
      _panel_ili9341.setBus(&_bus_instance);
      _panel_ili9341.setLight(&_light_instance);
      _panel_ili9341.setTouch(&_touch_instance);
      setPanel(&_panel_ili9341);
    }
  }
};

static LGFX_CYD lcd;
static Preferences prefs;

static bool     panel_is_st7789 = false;
static uint32_t panel_id_04 = 0;    // answer to "read display ID" (04h): ST7789V 85h 85h 52h, ST7789P3 81h 81h B3h
static uint32_t panel_id_d3 = 0;    // answer to "read ID4" (D3h): an ILI9341 answers 00h 93h 41h

// Reads a register from the panel by driving its pins directly, before the
// display library starts. Sends one command byte, skips dummy_bits clock
// pulses, then reads 24 bits.
static uint32_t readPanelRegister(uint8_t cmd, int dummy_bits) {
  digitalWrite(PIN_LCD_CS, LOW);
  digitalWrite(PIN_LCD_DC, LOW);
  for (int i = 7; i >= 0; i--) {
    digitalWrite(PIN_LCD_MOSI, (cmd >> i) & 1);
    digitalWrite(PIN_LCD_SCLK, HIGH);
    digitalWrite(PIN_LCD_SCLK, LOW);
  }
  digitalWrite(PIN_LCD_DC, HIGH);
  uint32_t value = 0;
  for (int i = 0; i < dummy_bits + 24; i++) {
    digitalWrite(PIN_LCD_SCLK, HIGH);
    int bit = digitalRead(PIN_LCD_MISO);
    digitalWrite(PIN_LCD_SCLK, LOW);
    if (i >= dummy_bits) value = (value << 1) | (uint32_t)bit;
  }
  digitalWrite(PIN_LCD_CS, HIGH);
  return value;
}

// Works out which panel chip is fitted:
//   - ID4 (D3h) ending 93h 41h                      -> ILI9341
//   - display ID (04h) starting 85h (ST7789V, the value LovyanGFX's own board
//     detection looks for) or 81h (ST7789P3, the chip in Freenove's datasheet
//     folder for the ST7789 version of this board)  -> ST7789
//   - anything else                                 -> ST7789
static void detectPanel() {
  pinMode(PIN_LCD_CS, OUTPUT);   digitalWrite(PIN_LCD_CS, HIGH);
  pinMode(PIN_LCD_DC, OUTPUT);   digitalWrite(PIN_LCD_DC, HIGH);
  pinMode(PIN_LCD_SCLK, OUTPUT); digitalWrite(PIN_LCD_SCLK, LOW);
  pinMode(PIN_LCD_MOSI, OUTPUT); digitalWrite(PIN_LCD_MOSI, LOW);
  pinMode(PIN_LCD_MISO, INPUT);
  delay(150);                    // let the panel finish its own power-on reset

  panel_id_04 = readPanelRegister(0x04, 1);
  panel_id_d3 = readPanelRegister(0xD3, 8);

#if CYD_PANEL == 7789
  panel_is_st7789 = true;
#elif CYD_PANEL == 9341
  panel_is_st7789 = false;
#else
  if ((panel_id_d3 & 0xFFFF) == 0x9341) {
    panel_is_st7789 = false;
  } else {
    panel_is_st7789 = true;   // 85h or 81h as the first ID byte, or an answer this code does not know
  }
#endif
  Serial.printf("Panel ID 04h=%06lX  D3h=%06lX  -> starting as %s\n",
                (unsigned long)panel_id_04, (unsigned long)panel_id_d3,
                panel_is_st7789 ? "ST7789" : "ILI9341");
}
