// agentstore.h — persistent cloud-assistant memory and chat sessions (LCD 1.85B, agentcloud.h).
// Stored in the last 128 KB of the "ffat" partition (the free space after the music tracks), so it survives
// reboots and firmware is loaded without touching NVS. Everything lives in PSRAM; only a small summary is written
// to flash after a completed answer or a memory edit (only the used sectors are erased).
#pragma once
#include <esp_partition.h>
#include <Preferences.h>

#define AN_MAX_SESS 5
#define AN_MAX_MSGS 12
#define AN_MEM_MAX 1200
#define AN_STORE_SIZE 0x20000

struct AnStoredMsg {
  uint8_t role;  // 0 — user, 1 — assistant
  uint32_t ts;
  float cost;    // USD
  char *text;    // PSRAM
};
struct AnStoredSess {
  uint16_t id;
  uint32_t updated;
  float cost;
  char title[64];
  uint8_t n;
  AnStoredMsg msg[AN_MAX_MSGS];
};

static char *an_mem_txt;
static AnStoredSess *an_sessions;
static int an_nsess, an_active = -1;
static SemaphoreHandle_t an_store_mx;
static const esp_partition_t *an_store_part;
static uint8_t *an_store_buf;
static char *an_b64out;
static bool an_store_ready;

static inline uint32_t an_now_ts() {
  const time_t t = time(nullptr);
  return t > 1735689600 ? (uint32_t)t : (uint32_t)(millis() / 1000);
}

// ---------- base64 (for the serial protocol with PopkaStudio) ----------
static const char AN_B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static int an_b64_enc(const uint8_t *in, int n, char *out) {
  int o = 0;
  for (int i = 0; i < n; i += 3) {
    const uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
    out[o++] = AN_B64[(v >> 18) & 63];
    out[o++] = AN_B64[(v >> 12) & 63];
    out[o++] = i + 1 < n ? AN_B64[(v >> 6) & 63] : '=';
    out[o++] = i + 2 < n ? AN_B64[v & 63] : '=';
  }
  out[o] = 0;
  return o;
}
static int an_b64_val(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}
static int an_b64_dec(const char *in, uint8_t *out, int cap) {
  int o = 0;
  uint32_t v = 0;
  int bits = 0;
  for (; *in; in++) {
    if (*in == '=') break;
    const int d = an_b64_val(*in);
    if (d < 0) continue;
    v = (v << 6) | (uint32_t)d;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (o < cap) out[o++] = (uint8_t)((v >> bits) & 0xFF);
      else break;
    }
  }
  return o;
}

// ---------- session/memory bookkeeping (caller holds an_store_mx) ----------
static void an_sess_free_msgs(AnStoredSess &s) {
  for (int i = 0; i < s.n; i++)
    if (s.msg[i].text) heap_caps_free(s.msg[i].text), s.msg[i].text = nullptr;
  s.n = 0;
}
static int an_sess_index(uint16_t id) {
  for (int i = 0; i < an_nsess; i++)
    if (an_sessions[i].id == id) return i;
  return -1;
}
static int an_sess_new() {
  int at = an_nsess;
  if (an_nsess >= AN_MAX_SESS) {
    // drop the oldest session that is not the active one (or the oldest if all are)
    int oldest = 0;
    for (int i = 1; i < an_nsess; i++)
      if (an_sessions[i].updated < an_sessions[oldest].updated && i != an_active) oldest = i;
    if (oldest == an_active) oldest = 0;
    an_sess_free_msgs(an_sessions[oldest]);
    for (int i = oldest; i + 1 < an_nsess; i++) an_sessions[i] = an_sessions[i + 1];
    an_nsess--;
    if (an_active == an_nsess) an_active = an_active ? an_active - 1 : -1;
    else if (an_active > oldest) an_active--;
    at = an_nsess;
  }
  uint16_t maxid = 0;
  for (int i = 0; i < an_nsess; i++) if (an_sessions[i].id > maxid) maxid = an_sessions[i].id;
  AnStoredSess &s = an_sessions[at];
  memset(&s, 0, sizeof s);
  s.id = maxid >= 65535 ? 1 : (uint16_t)(maxid + 1);
  s.updated = an_now_ts();
  s.cost = 0;
  s.n = 0;
  an_nsess = at + 1;
  an_active = at;
  return at;
}
static void an_sess_del_at(int i) {
  if (i < 0 || i >= an_nsess) return;
  an_sess_free_msgs(an_sessions[i]);
  for (int k = i; k + 1 < an_nsess; k++) an_sessions[k] = an_sessions[k + 1];
  an_nsess--;
  if (an_active == i) an_active = an_nsess ? 0 : -1;
  else if (an_active > i) an_active--;
}
static void an_sess_add_msg(int idx, bool assistant, const char *text, float cost) {
  if (idx < 0 || idx >= an_nsess) return;
  AnStoredSess &s = an_sessions[idx];
  if (s.n >= AN_MAX_MSGS) {
    if (s.msg[0].text) heap_caps_free(s.msg[0].text);
    for (int i = 0; i + 1 < s.n; i++) s.msg[i] = s.msg[i + 1];
    s.n--;
  }
  const int len = min((int)strlen(text ? text : ""), 1400);
  char *t = (char *)heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM);
  if (!t) return;
  memcpy(t, text ? text : "", len);
  t[len] = 0;
  AnStoredMsg &m = s.msg[s.n++];
  m.role = assistant ? 1 : 0;
  m.ts = an_now_ts();
  m.cost = cost;
  m.text = t;
  s.updated = m.ts;
  s.cost += cost;
  if (!assistant && !s.title[0]) {
    int n = min(len, 48);
    while (n > 0 && ((const unsigned char *)t)[n] >> 6 == 2) n--;
    memcpy(s.title, t, n);
    s.title[n] = 0;
  }
}
static bool an_mem_append_raw(const char *s) {
  if (!an_mem_txt || !s || !*s) return false;
  const size_t n = strlen(an_mem_txt);
  const size_t room = n < AN_MEM_MAX ? AN_MEM_MAX - n : 0;
  if (!room) return false;
  size_t k = min(strlen(s), room);
  while (k > 0 && ((const unsigned char *)s)[k] >> 6 == 2) k--;
  memcpy(an_mem_txt + n, s, k);
  an_mem_txt[n + k] = 0;
  return k > 0;
}
static bool an_mem_append(const char *s) {
  if (!an_mem_txt || !s || !*s) return false;
  size_t n = strlen(an_mem_txt);
  if (n && n + 1 < AN_MEM_MAX) an_mem_txt[n++] = '\n', an_mem_txt[n] = 0;
  return an_mem_append_raw(s);
}

// ---------- binary snapshot ----------
struct AnOut { uint8_t *p; size_t at, cap; bool ok; };
static void an_o8(AnOut &b, uint8_t v) { if (b.at + 1 <= b.cap) b.p[b.at++] = v; else b.ok = false; }
static void an_o16(AnOut &b, uint16_t v) { an_o8(b, v); an_o8(b, v >> 8); }
static void an_o32(AnOut &b, uint32_t v) { an_o8(b, v); an_o8(b, v >> 8); an_o8(b, v >> 16); an_o8(b, v >> 24); }
static void an_ob(AnOut &b, const void *p, size_t n) {
  if (b.at + n <= b.cap) memcpy(b.p + b.at, p, n), b.at += n;
  else b.ok = false;
}
static size_t an_store_pack(uint8_t *buf, size_t cap) {
  AnOut b{buf, 0, cap, true};
  an_o8(b, 1);  // version
  an_o8(b, (uint8_t)an_nsess);
  an_o8(b, (uint8_t)(an_active + 1));
  an_o8(b, 0);
  const uint16_t ml = (uint16_t)strlen(an_mem_txt ? an_mem_txt : "");
  an_o16(b, ml);
  if (ml) an_ob(b, an_mem_txt, ml);
  for (int i = 0; i < an_nsess; i++) {
    const AnStoredSess &s = an_sessions[i];
    an_o16(b, s.id);
    an_o32(b, s.updated);
    const uint32_t cb = *(const uint32_t *)&s.cost;
    an_o32(b, cb);
    const int tl = (int)strlen(s.title);
    an_o8(b, (uint8_t)min(tl, 63));
    an_ob(b, s.title, min(tl, 63));
    an_o8(b, s.n);
    for (int k = 0; k < s.n; k++) {
      const AnStoredMsg &m = s.msg[k];
      an_o8(b, m.role);
      an_o32(b, m.ts);
      const uint32_t mb = *(const uint32_t *)&m.cost;
      an_o32(b, mb);
      const int l = m.text ? min((int)strlen(m.text), 1400) : 0;
      an_o16(b, (uint16_t)l);
      if (l) an_ob(b, m.text, l);
    }
  }
  return b.ok ? b.at : 0;
}
struct AnIn { const uint8_t *p; size_t at, n; bool ok; };
static uint8_t an_i8(AnIn &b) { if (b.at + 1 <= b.n) return b.p[b.at++]; b.ok = false; return 0; }
static uint16_t an_i16(AnIn &b) { const uint16_t v = an_i8(b); return v | (uint16_t)an_i8(b) << 8; }
static uint32_t an_i32(AnIn &b) {
  uint32_t v = an_i8(b);
  v |= (uint32_t)an_i8(b) << 8;
  v |= (uint32_t)an_i8(b) << 16;
  v |= (uint32_t)an_i8(b) << 24;
  return v;
}
static const uint8_t *an_ib(AnIn &b, size_t n) {
  if (b.at + n > b.n) return b.ok = false, (const uint8_t *)nullptr;
  const uint8_t *p = b.p + b.at;
  b.at += n;
  return p;
}
static bool an_store_parse(const uint8_t *p, size_t n) {
  AnIn b{p, 0, n, true};
  if (an_i8(b) != 1) return false;
  const int ns = an_i8(b);
  const int act = (int)an_i8(b) - 1;
  an_i8(b);
  const int ml = an_i16(b);
  if (!b.ok || ml > AN_MEM_MAX || ns > AN_MAX_SESS) return false;
  const uint8_t *mp = ml ? an_ib(b, ml) : nullptr;
  if (!b.ok) return false;
  if (mp) memcpy(an_mem_txt, mp, ml);
  an_mem_txt[ml] = 0;
  an_nsess = 0;
  for (int i = 0; i < ns; i++) {
    AnStoredSess &s = an_sessions[i];
    memset(&s, 0, sizeof s);
    s.id = an_i16(b);
    s.updated = an_i32(b);
    const uint32_t cb = an_i32(b);
    memcpy(&s.cost, &cb, 4);
    const int tl = an_i8(b);
    if (tl > 63 || !b.ok) return false;
    const uint8_t *tp = tl ? an_ib(b, tl) : nullptr;
    if (tp) memcpy(s.title, tp, tl);
    s.title[min(tl, 63)] = 0;
    const int nm = an_i8(b);
    if (nm > AN_MAX_MSGS) return false;
    s.n = 0;
    for (int k = 0; k < nm; k++) {
      AnStoredMsg &m = s.msg[s.n];
      m.role = an_i8(b);
      m.ts = an_i32(b);
      const uint32_t mb = an_i32(b);
      memcpy(&m.cost, &mb, 4);
      const int l = an_i16(b);
      if (l > 1400 || !b.ok) return false;
      const uint8_t *xp = l ? an_ib(b, l) : nullptr;
      if (!b.ok) return false;
      char *t = (char *)heap_caps_malloc(l + 1, MALLOC_CAP_SPIRAM);
      if (!t) return false;
      if (xp) memcpy(t, xp, l);
      t[l] = 0;
      m.text = t;
      s.n++;
    }
    an_nsess = i + 1;
  }
  an_active = act >= 0 && act < an_nsess ? act : (an_nsess ? 0 : -1);
  return b.ok;
}
static void an_store_init() {
  if (an_store_mx) return;
  an_store_mx = xSemaphoreCreateMutex();
  an_mem_txt = (char *)heap_caps_calloc(1, AN_MEM_MAX + 1, MALLOC_CAP_SPIRAM);
  an_sessions = (AnStoredSess *)heap_caps_calloc(AN_MAX_SESS, sizeof(AnStoredSess), MALLOC_CAP_SPIRAM);
  an_store_buf = (uint8_t *)heap_caps_malloc(AN_STORE_SIZE, MALLOC_CAP_SPIRAM);
  an_b64out = (char *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
  if (!an_mem_txt || !an_sessions || !an_store_buf || !an_b64out) return LOG("agent: no PSRAM for sessions\n");
  an_store_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, "ffat");
  if (!an_store_part) return (void)LOG("agent: no ffat partition — sessions live in RAM only\n");
  const size_t off = an_store_part->size > AN_STORE_SIZE ? an_store_part->size - AN_STORE_SIZE : 0;
  if (esp_partition_read(an_store_part, off, an_store_buf, 16) != ESP_OK || memcmp(an_store_buf, "PKA1", 4)) return;
  const uint32_t total = (uint32_t)an_store_buf[8] | (uint32_t)an_store_buf[9] << 8 | (uint32_t)an_store_buf[10] << 16 | (uint32_t)an_store_buf[11] << 24;
  if (total < 4 || total > AN_STORE_SIZE - 16) return;
  if (esp_partition_read(an_store_part, off + 16, an_store_buf, (total + 3) & ~3u) != ESP_OK) return;
  if (an_store_parse(an_store_buf, total)) {
    an_store_ready = true;
    LOG("agent: memory %u bytes, %d sessions\n", (unsigned)strlen(an_mem_txt), an_nsess);
  } else LOG("agent: session snapshot is damaged — starting clean\n");
}
static bool an_store_save() {
  if (!an_store_part || !an_store_buf) return false;
  const size_t n = an_store_pack(an_store_buf + 16, AN_STORE_SIZE - 16);
  if (!n) return false;
  memcpy(an_store_buf, "PKA1", 4);
  an_store_buf[4] = 1, an_store_buf[5] = 0, an_store_buf[6] = 0, an_store_buf[7] = 0;
  an_store_buf[8] = n, an_store_buf[9] = n >> 8, an_store_buf[10] = n >> 16, an_store_buf[11] = n >> 24;
  memset(an_store_buf + 12, 0, 4);
  const size_t total = (16 + n + 4095) & ~4095u;
  if (total > AN_STORE_SIZE) return LOG("agent: session store is full\n"), false;
  const size_t off = an_store_part->size - AN_STORE_SIZE;
  if (esp_partition_erase_range(an_store_part, off, total) != ESP_OK) return LOG("agent: flash erase failed\n"), false;
  if (esp_partition_write(an_store_part, off, an_store_buf, total) != ESP_OK) return LOG("agent: flash write failed\n"), false;
  an_store_ready = true;
  return true;
}

// Flash writes disable the cache and need an internal-RAM stack: the agent task's stack is in PSRAM, so a tiny
// internal-stack task does the snapshot (the agent just asks it).
static TaskHandle_t an_save_th;
static void an_save_task(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (!an_store_mx) continue;
    xSemaphoreTake(an_store_mx, portMAX_DELAY);
    an_store_save();
    xSemaphoreGive(an_store_mx);
  }
}
static void an_store_save_async() {
  if (!an_store_mx) return;
  if (!an_save_th)
    if (xTaskCreatePinnedToCore(an_save_task, "agent_save", 4096, nullptr, 2, &an_save_th, 0) != pdPASS) an_save_th = nullptr;
  if (an_save_th) xTaskNotifyGive(an_save_th);
}
