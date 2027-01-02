// battcal.h — the battery's calibration log (the LCD 1.85B with its BQ27220): wake every period in the dark, read the
// gauge (voltage, current, SOC, remaining/full/design mAh), keep the samples in PSRAM and the flash, and (if a host is
// set) send each one as a UDP line while Wi-Fi is up for a few seconds. When the cell is empty (<= BTCAL_OFF_MV twice,
// or BTCAL_HARD_MV once) the log is kept and the board goes into deep sleep; it wakes every 5 minutes to look for the
// charger (a current into the cell or a computer on USB) and stays off until there is one.
// Commands: battcal on [s] | off | host IP [port] | clear | log — the samples; no argument — the state.
#pragma once

#if defined(HALO_BOARD_LCD185B) && !defined(__EMSCRIPTEN__)
#include <Preferences.h>
#include <WiFiUdp.h>
#include <esp_sleep.h>
#include <driver/gpio.h>

#define BTCAL_MAX 256
#define BTCAL_DEFAULT_S 300
#define BTCAL_OFF_MV 3450
#define BTCAL_HARD_MV 3300
#define BTCAL_MAGIC 0xB47C0FFEu

struct BtCalSample {
  uint32_t t;       // unix time (or uptime s when the clock is not set yet)
  uint16_t mv;
  int16_t ma;
  uint16_t mah;     // BQ27220 RemainingCapacity
  uint16_t fcc;     // BQ27220 FullChargeCapacity
  int8_t soc;       // BQ27220 StateOfCharge
  uint8_t flags;    // 1 — on USB, 2 — charging
  uint16_t design;  // BQ27220 DesignCapacity
};

static BtCalSample *bt_ring;
static int bt_n;              // samples kept (append; stops at BTCAL_MAX)
static bool bt_on;
static bool bt_full_told;
static uint32_t bt_every_s = BTCAL_DEFAULT_S;
static int64_t bt_last_us;    // the last sample (esp_timer, µs)
static char bt_host[40];
static uint16_t bt_port = 34567;
static int bt_pending = -1;   // a sample for the Wi-Fi hook to send
static volatile bool bt_sent;
RTC_NOINIT_ATTR static uint32_t bt_rtc_magic;
RTC_NOINIT_ATTR static uint8_t bt_rtc_off;

static void bt_save(bool log_too) {
  Preferences p;
  if (!p.begin("battcal", false)) return;
  p.putBool("on", bt_on), p.putUInt("every", bt_every_s), p.putString("host", bt_host), p.putUShort("port", bt_port);
  if (log_too) p.putBytes("log", bt_ring, (size_t)bt_n * sizeof(BtCalSample));
  p.end();
}

static void bt_load() {
  bt_host[0] = 0;
  Preferences p;
  if (!p.begin("battcal", true)) return;
  bt_on = p.getBool("on", false), bt_every_s = p.getUInt("every", BTCAL_DEFAULT_S);
  String h = p.getString("host", "");
  strlcpy(bt_host, h.c_str(), sizeof bt_host);
  bt_port = p.getUShort("port", 34567);
  const size_t len = p.getBytesLength("log");
  if (bt_ring && len && len <= (size_t)BTCAL_MAX * sizeof(BtCalSample) && len % sizeof(BtCalSample) == 0) {
    p.getBytes("log", bt_ring, len);
    bt_n = (int)(len / sizeof(BtCalSample));
  }
  p.end();
  if (bt_every_s < 30) bt_every_s = 30;
  if (bt_every_s > 3600) bt_every_s = 3600;
}

static void bt_print_sample(int i, const BtCalSample &s) {
  LOG("battcal: %d t=%lu mv=%u ma=%+d soc=%d mah=%u/%u design=%u%s%s\n", i + 1, (unsigned long)s.t, s.mv, s.ma, s.soc,
      s.mah, s.fcc, s.design, s.flags & 1 ? " USB" : "", s.flags & 2 ? " charging" : "");
}

// Off for good: the log kept, the board in deep sleep; it wakes every 5 min to look for the charger (battcal_build)
static void battcal_power_off(uint16_t mv) {
  LOG("power: battery %u mV — off (deep sleep, the cable is looked for every 5 min)\n", mv);
  if (bt_on) bt_save(true);
  Serial.flush();
  bt_rtc_magic = BTCAL_MAGIC, bt_rtc_off = 1;
  halo_power_off_deep(5u * 60u * 1000u);
}

#if FN_WIFI
// Called by the clock's task while Wi-Fi is joined (before it turns it off): one UDP line, nothing else
static void bt_wifi_hook() {
  if (bt_pending < 0 || bt_pending >= bt_n || !bt_host[0]) return;
  const BtCalSample &s = bt_ring[bt_pending];
  WiFiUDP udp;
  udp.begin(0);
  char line[140];
  const int n = snprintf(line, sizeof line, "BC %lu %u %d %d %u %u %u %u\n", (unsigned long)s.t, s.mv, s.ma, s.soc,
                         s.mah, s.fcc, s.design, s.flags);
  // (the station sleeps between beacons right after joining: the first datagram often sat in the modem when Wi-Fi went
  // off below — keep the radio awake for the send and send a few times, 29 Dec 2026: ~1 of 3 got out)
  WiFi.setSleep(false);
  for (int k = 0; k < 3; k++) {
    udp.beginPacket(bt_host, bt_port);
    udp.write((const uint8_t *)line, n);
    udp.endPacket();
    vTaskDelay(pdMS_TO_TICKS(150));
  }
  udp.stop();
  WiFi.setSleep(true);
  bt_pending = -1, bt_sent = true;
}
#endif

// Called from power_tick when due: one sample; may join Wi-Fi for a couple of seconds when allowed
static void bt_take(bool allow_send) {
  const HaloBattery b = halo_battery_refresh();
  // (a power-on: the gauge is not up yet — b.ok, b.present true with every reading 0; 2 Jan 2027, the boot sample 57
  // was mv=0 soc=-1 design=0 — kept as a real one. Not due till a reading is: bt_last_us stays as it was)
  if (!b.ok || !b.present || !b.mv) {
    LOG("battcal: no battery reading\n");
    return;
  }
  bt_last_us = esp_timer_get_time();
  BtCalSample s = {};
  s.t = halo_clock_valid() ? (uint32_t)time(nullptr) : (uint32_t)(esp_timer_get_time() / 1000000);
  s.mv = b.mv, s.ma = b.ma, s.mah = b.mah, s.fcc = b.fcc_mah, s.soc = b.percent, s.design = b.design_mah;
  s.flags = (b.usb ? 1 : 0) | (b.charging ? 2 : 0);
  if (bt_n < BTCAL_MAX) bt_ring[bt_n++] = s, bt_print_sample(bt_n - 1, s);
  else if (!bt_full_told) bt_full_told = true, LOG("battcal: log is full (%d samples)\n", BTCAL_MAX);
#if FN_WIFI
  if (allow_send && bt_host[0]) {
    bt_pending = bt_n - 1, bt_sent = false;
    halo_clock_join_now();
    // (the clock's join can take up to HCLK_JOIN_MS = 15 s after the radio woke from light sleep: wait longer than that)
    for (int i = 0; i < 250 && !bt_sent && bt_pending >= 0; i++) vTaskDelay(pdMS_TO_TICKS(100));
    if (bt_pending >= 0) LOG("battcal: the send did not happen\n"), bt_pending = -1;
  }
#else
  (void)allow_send;
#endif
}

static bool battcal_due() {
  if (!bt_on) return false;
  if (!bt_last_us) return true;
  return esp_timer_get_time() - bt_last_us >= (int64_t)bt_every_s * 1000000ll;
}

static void battcal_tick(bool allow_send) {
  if (battcal_due()) bt_take(allow_send);
}

static uint32_t battcal_due_ms() {
  if (!bt_on) return 0;
  if (!bt_last_us) return 500;
  const int64_t left = (bt_last_us + (int64_t)bt_every_s * 1000000ll - esp_timer_get_time()) / 1000;
  return left < 500 ? 500u : (uint32_t)left;
}

static void bt_cmd(const char *a) {
  while (*a == ' ') a++;
  if (!strncmp(a, "on", 2)) {
    const char *p = a + 2;
    while (*p == ' ') p++;
    if (*p) bt_every_s = (uint32_t)constrain(atoi(p), 30, 3600);
    bt_on = true, bt_last_us = 0, bt_full_told = false;
    bt_save(false);
    LOG("battcal: on, every %u s, host %s:%u, %d samples kept\n", (unsigned)bt_every_s, bt_host[0] ? bt_host : "-",
        (unsigned)bt_port, bt_n);
  } else if (!strncmp(a, "off", 3)) {
    bt_on = false, bt_last_us = 0;
    bt_save(false);
    LOG("battcal: off\n");
  } else if (!strncmp(a, "clear", 5)) {
    bt_n = 0, bt_full_told = false;
    bt_save(true);
    LOG("battcal: log cleared\n");
  } else if (!strncmp(a, "host", 4)) {
    const char *p = a + 4;
    while (*p == ' ') p++;
    char h[40] = {};
    int k = 0;
    while (*p && *p != ' ' && k < (int)sizeof h - 1) h[k++] = *p++;
    while (*p == ' ') p++;
    if (*p) bt_port = (uint16_t)constrain(atoi(p), 1, 65535);
    strlcpy(bt_host, h, sizeof bt_host);
    bt_save(false);
    LOG("battcal: host %s:%u\n", bt_host[0] ? bt_host : "-", (unsigned)bt_port);
  } else if (!strncmp(a, "log", 3)) {
    LOG("battcal: %d samples (t, mv, ma, soc, mah/fcc, design, flags)\n", bt_n);
    for (int i = 0; i < bt_n; i++) bt_print_sample(i, bt_ring[i]);
  } else {
    LOG("battcal: %s, every %u s, host %s:%u, %d/%d samples\n", bt_on ? "on" : "off", (unsigned)bt_every_s,
        bt_host[0] ? bt_host : "-", (unsigned)bt_port, bt_n, BTCAL_MAX);
  }
}

static void battcal_build() {
  bt_ring = (BtCalSample *)heap_caps_calloc(BTCAL_MAX, sizeof(BtCalSample), MALLOC_CAP_SPIRAM);
  if (!bt_ring) bt_ring = (BtCalSample *)calloc(BTCAL_MAX, sizeof(BtCalSample));
  bt_load();
  halo_command("battcal", bt_cmd);
#if FN_WIFI
  halo_clock_hook(bt_wifi_hook);
#endif
  // Woken from a low-battery deep sleep: still no charger — straight back to sleep; the charger — stay on
  if (bt_rtc_magic == BTCAL_MAGIC && bt_rtc_off) {
    const HaloBattery b = halo_battery_refresh();
    if (b.ok && b.present && (b.charging || b.usb)) {
      bt_rtc_off = 0;
      LOG("battcal: the charger is here — on\n");
    } else if (b.ok && b.present) {
      LOG("power: still no charger (%u mV) — off again\n", b.mv);
      battcal_power_off(b.mv);
    }
  } else {
    bt_rtc_magic = BTCAL_MAGIC, bt_rtc_off = 0;
  }
}

#else  // no BQ27220 (or the page's engine): nothing

static inline void battcal_build() {}
static inline bool battcal_due() { return false; }
static inline uint32_t battcal_due_ms() { return 0; }
static inline void battcal_tick(bool) {}

#endif
