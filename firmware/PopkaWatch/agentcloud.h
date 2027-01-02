// agentcloud.h — the Agent on a board that talks to a cloud API directly over Wi-Fi (no phone, no computer relay).
// Talks to any OpenAI-compatible API (OpenAI, Groq, ...):
//   POST {url}/audio/transcriptions  — speech to text (multipart WAV upload, model an_stt)
//   POST {url}/chat/completions      — the answer (model an_llm)
//   POST {url}/audio/speech          — the answer spoken (model an_tts, voice an_voice, response_format an_fmt)
// talk.h calls the same wxv_* functions as voice.h / agentnet.h: wxv_arm at the press (0.12 s) — microphones on and
// Wi-Fi joining; wxv_start at the hold — the question is committed, the voice is kept from the press; let go — upload
// and ask; the question's words come, then the answer's, and its voice streams into the speaker as it arrives.
// Wi-Fi is only held during a question and for ~8 s after it: no standing link on the watch face.
// Incoming audio from /audio/speech is 24 kHz 16-bit (WAV or raw PCM); it is resampled to the microphone/speaker rate.
// Settings (kept in flash via Preferences, commands on the serial port):
//   agent                        — status (no key shown)
//   agent key <API key>          — set the Bearer key (empty clears it)
//   agent url <base URL>         — default https://api.openai.com/v1 (http:// is allowed for local tests)
//   agent stt <model>            — default gpt-4o-mini-transcribe
//   agent llm <model>            — default gpt-4o-mini
//   agent tts <model>            — default gpt-4o-mini-tts
//   agent voice <voice>          — default nova
//   agent fmt pcm|wav            — default pcm (what /audio/speech returns)
//   agent ask <text>             — test the LLM + speech path with a typed question (no microphones)
// Included from PopkaWatch.ino (HAS_AGENT_CLOUD: face.h).
#pragma once
// (face.h leaves gallery.h's DP, and PopkaWatch.ino W/H, defined — mbedtls has parameters of those names)
#pragma push_macro("DP")
#pragma push_macro("W")
#pragma push_macro("H")
#undef DP
#undef W
#undef H
#include <WiFi.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <NetworkClient.h>
#include <NetworkClientSecure.h>
#include <lwip/netdb.h>
#include <mbedtls/platform.h>
#pragma pop_macro("H")
#pragma pop_macro("W")
#pragma pop_macro("DP")
#include "agentstore.h"  // persistent memory and chat sessions

#define AN_RING (1 << 18)   // microphones kept: 16 s at 16 kHz (512 KB PSRAM)
#define AN_SPK (1 << 19)    // answer's voice kept: 32 s at 16 kHz (1 MB PSRAM)
#define AN_Q_MAX 640
#define AN_A_MAX 1400
#define AN_TAIL_S 45
#define AN_TLS_MIN (24 * 1024)
#define AN_TTS_HZ 24000
#define AN_MSG_CAP 16384
#define AN_ESC_CAP 4096
#define AN_IDLE_MS 15000

struct AnText {
  char q[AN_Q_MAX + 1], a[AN_A_MAX + 1];
  uint16_t qn, an, qseq, aseq;
  bool qdone, adone;
  char err[220];
};

// ArduinoJson's memory in PSRAM (the TLS session needs the internal heap)
struct AnPsram : ArduinoJson::Allocator {
  void *allocate(size_t n) override { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }
  void deallocate(void *p) override { heap_caps_free(p); }
  void *reallocate(void *p, size_t n) override { return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM); }
  static AnPsram *instance() {
    static AnPsram a;
    return &a;
  }
};

static AnText *an_tx;
static uint8_t *an_msg, *an_esc;
static portMUX_TYPE an_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool an_want, an_mic, an_commit, an_answered, an_task_on, an_flush;
static volatile int8_t an_fail;  // 4 — no microphones (1/2 are agentnet's relay errors)
static volatile int an_rate = 16000;
static int16_t *an_ring, *an_spk;
static volatile uint32_t an_w, an_r, an_sw, an_sr;  // microphones written / start; voice written / played
static volatile uint32_t an_agent_ms;
static volatile uint32_t an_t0, an_up_ms, an_sess;
static uint32_t an_commit_ms, an_link_ms, an_first_ms, an_final_ms, an_answer_ms, an_voice_ms;
static uint32_t an_join_at;
static char an_key[200] = "";
static char an_url[180] = "https://api.openai.com/v1";
static char an_stt[64] = "gpt-4o-mini-transcribe";
static char an_llm[64] = "gpt-4o-mini";
static char an_tts[64] = "gpt-4o-mini-tts";
static char an_voice[32] = "nova";
static char an_fmt[12] = "pcm";
static char an_ask[AN_Q_MAX + 1];
static volatile bool an_ask_pending;
static volatile bool an_direct_run;  // `agent ask` (a test from the computer): no session/memory is changed
static float an_cur_stt_cost, an_cur_llm_cost, an_cur_tts_cost;
static int an_cur_tokens_in, an_cur_tokens_out;
static volatile uint32_t an_tts_samples;
static volatile bool an_tts_busy, an_last_err;
static volatile bool an_follow;          // follow-up listening: stop by voice activity instead of finger release
static volatile uint8_t an_follow_state; // 0 — none, 1 — speech captured, 2 — no speech timeout (return to face)
static volatile bool an_mute;            // the Agent layer's setting: 1 — text only, no TTS request
static volatile bool an_turn_stored;     // the last answer was saved in the active session (not a voice command / error)
static volatile uint32_t an_hist_gen = 1; // bumped when the active session's messages changed (talk.h re-reads them)
static bool an_vad_speech;
static uint32_t an_vad_quiet_ms;
static NetworkClient an_plain;
static NetworkClientSecure *an_tls;

static inline bool an_abort(uint32_t sess) { return sess != an_sess || !an_want; }

// ---------- the speaker: the answer's voice (sound.h snd_fill, the audio task) ----------
static int an_play(int16_t *buf, int n) {
  if (an_flush) return an_sr = an_sw, 0;
  const uint32_t have = an_sw - an_sr;
  const int k = (int)min<uint32_t>(have, (uint32_t)n);
  for (int i = 0; i < k; i++) buf[i] = an_spk[(an_sr + i) & (AN_SPK - 1)];
  an_sr += k;
  return k;
}

// ---------- text for talk.h ----------
static int an_copy_text(char *dst, int cap, const char *s) {
  if (!s) s = "";
  while (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t') s++;
  int n = (int)strlen(s);
  while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == '\t')) n--;
  if (n > cap) {
    n = cap;
    while (n > 0 && ((const unsigned char *)s)[n] >> 6 == 2) n--;  // do not cut a UTF-8 letter in half
  }
  memcpy(dst, s, n);
  dst[n] = 0;
  return n;
}
static void an_put_q(const char *s) {
  if (!an_tx) return;
  portENTER_CRITICAL(&an_mux);
  an_tx->qn = (uint16_t)an_copy_text(an_tx->q, AN_Q_MAX, s);
  an_tx->qdone = true, an_tx->qseq++;
  portEXIT_CRITICAL(&an_mux);
  if (!an_first_ms) an_first_ms = max<uint32_t>(1, millis() - an_t0);
  LOG("agent: question: %s\n", an_tx->q);
}
static void an_put_a(const char *s, bool done) {
  if (!an_tx) return;
  an_last_err = false;
  portENTER_CRITICAL(&an_mux);
  an_tx->an = (uint16_t)an_copy_text(an_tx->a, AN_A_MAX, s);
  an_tx->adone = done, an_tx->aseq++;
  portEXIT_CRITICAL(&an_mux);
  if (!an_answer_ms) an_answer_ms = max<uint32_t>(1, millis() - an_t0);
  LOG("agent: answer: %s\n", an_tx->a);
}
static void an_set_err(const char *s) {
  if (!an_tx) return;
  an_last_err = true;
  portENTER_CRITICAL(&an_mux);
  an_copy_text(an_tx->err, (int)sizeof an_tx->err - 1, s);
  an_tx->adone = an_tx->qdone = true, an_tx->aseq++, an_tx->qseq++;
  portEXIT_CRITICAL(&an_mux);
  LOG("agent: error: %s\n", an_tx->err);
}

// ---------- configuration helpers ----------
static int an_json_str(char *dst, int cap, const char *s) {
  int o = 0;
  for (const unsigned char *p = (const unsigned char *)s; *p && o < cap - 8; p++) {
    switch (*p) {
      case '"': dst[o++] = '\\', dst[o++] = '"'; break;
      case '\\': dst[o++] = '\\', dst[o++] = '\\'; break;
      case '\n': dst[o++] = '\\', dst[o++] = 'n'; break;
      case '\r': dst[o++] = '\\', dst[o++] = 'r'; break;
      case '\t': dst[o++] = '\\', dst[o++] = 't'; break;
      default:
        if (*p < 0x20) o += snprintf(dst + o, cap - o, "\\u%04x", *p);
        else dst[o++] = (char)*p;
    }
  }
  dst[o] = 0;
  return o;
}

struct AnUrl {
  bool tls;
  char host[80];
  uint16_t port;
  char path[120];
};
static bool an_parse_url(const char *u, AnUrl &o) {
  memset(&o, 0, sizeof o);
  const char *p;
  if (!strncmp(u, "https://", 8)) o.tls = true, o.port = 443, p = u + 8;
  else if (!strncmp(u, "http://", 7)) o.tls = false, o.port = 80, p = u + 7;
  else return false;
  const char *h = p;
  while (*p && *p != '/' && *p != ':') p++;
  const int hl = min((int)(p - h), (int)sizeof o.host - 1);
  memcpy(o.host, h, hl), o.host[hl] = 0;
  if (*p == ':') {
    p++;
    o.port = (uint16_t)atoi(p);
    while (*p && *p != '/') p++;
  }
  if (*p == '/') strlcpy(o.path, p, sizeof o.path);
  int n = (int)strlen(o.path);
  while (n > 1 && o.path[n - 1] == '/') o.path[--n] = 0;
  if (n == 1 && o.path[0] == '/') o.path[0] = 0;
  return o.host[0] != 0 && o.port != 0;
}

// ---------- HTTP / HTTPS ----------
static int an_free_int() { return (int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL); }

// mbedTLS takes its working memory from PSRAM: the internal heap next to Wi-Fi is only ~55 KB free (largest 30 KB)
struct AnMbedAlloc {
  static void *calloc_fn(size_t n, size_t s) {
    void *p = heap_caps_calloc(1, n * s, MALLOC_CAP_SPIRAM);
    if (!p) p = heap_caps_calloc(1, n * s, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return p;
  }
  static void free_fn(void *p) { heap_caps_free(p); }
};

static int an_read_some(NetworkClient *c, uint8_t *buf, int maxn, uint32_t sess, uint32_t timeout) {
  const uint32_t t0 = millis();
  for (;;) {
    if (an_abort(sess)) return -2;
    const int a = c->available();
    if (a > 0) {
      const int want = min(a, maxn);
      const int k = (int)c->read(buf, want);
      if (k > 0) return k;
    }
    if (!c->connected()) {
      if (c->available() > 0) continue;
      return 0;
    }
    if (millis() - t0 > timeout) return -1;
    vTaskDelay(pdMS_TO_TICKS(2));
  }
}

static int an_line(NetworkClient *c, char *out, int cap, uint32_t sess, uint32_t timeout) {
  const uint32_t t0 = millis();
  int n = 0;
  for (;;) {
    const uint32_t spent = millis() - t0;
    if (spent > timeout) return -1;
    uint8_t ch;
    const int k = an_read_some(c, &ch, 1, sess, timeout - spent);
    if (k == -2) return -2;
    if (k <= 0) return k < 0 ? -1 : (n ? n : 0);
    if (ch == '\n') {
      if (n > 0 && out[n - 1] == '\r') n--;
      out[n] = 0;
      return n;
    }
    if (n < cap - 1) out[n++] = (char)ch;
  }
}

static int an_write_all(NetworkClient *c, const uint8_t *b, size_t n, uint32_t sess) {
  while (n) {
    if (an_abort(sess)) return -2;
    const size_t chunk = min<size_t>(n, 2048);
    const int k = (int)c->write(b, chunk);
    if (k > 0) b += k, n -= (size_t)k;
    else if (!c->connected()) return -1;
    else vTaskDelay(pdMS_TO_TICKS(2));
  }
  return 0;
}

static NetworkClient *an_open(const AnUrl &u, uint32_t sess) {
  if (an_abort(sess)) return nullptr;
  struct addrinfo hints = {}, *res = nullptr;
  hints.ai_family = AF_INET, hints.ai_socktype = SOCK_STREAM;
  if (lwip_getaddrinfo(u.host, nullptr, &hints, &res) != 0 || !res) {
    LOG("agent: %s not found\n", u.host);
    return nullptr;
  }
  const IPAddress ip(((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr);
  lwip_freeaddrinfo(res);
  if (an_abort(sess)) return nullptr;
  if (u.tls) {
    const int fi = an_free_int();
    if (fi < AN_TLS_MIN) {
      LOG("agent: https needs memory (%d KB free)\n", fi / 1024);
      return nullptr;
    }
    if (!an_tls) an_tls = new NetworkClientSecure;
    if (!an_tls) return nullptr;
    for (int attempt = 0; attempt < 2; attempt++) {
      if (an_abort(sess)) return nullptr;
      an_tls->stop();
      an_tls->setInsecure();
      an_tls->setHandshakeTimeout(12);
      const uint32_t t0 = millis();
      if (!an_tls->connect(ip, u.port, u.host, nullptr, nullptr, nullptr)) {
        char eb[80] = "";
        const int ec = an_tls->lastError(eb, sizeof eb);
        LOG("agent: https connect %s failed: %d %s (%lu ms, %d KB free, largest %u KB)\n", u.host, ec, eb,
            (unsigned long)(millis() - t0), an_free_int() / 1024,
            (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
        if (attempt == 0) vTaskDelay(pdMS_TO_TICKS(350));
        continue;
      }
      LOG("agent: https connected (%lu ms, %d KB free)\n", (unsigned long)(millis() - t0), an_free_int() / 1024);
      an_tls->setTimeout(15000);
      return an_tls;
    }
    return nullptr;
  }
  an_plain.stop();
  if (!an_plain.connect(ip, u.port, 5000)) {
    LOG("agent: http connect %s failed\n", u.host);
    return nullptr;
  }
  an_plain.setTimeout(15000);
  return &an_plain;
}

static int an_send_head(NetworkClient *c, const AnUrl &u, const char *method, const char *path, size_t body_len,
                        const char *ctype, uint32_t sess) {
  char head[1024];
  const int n = snprintf(head, sizeof head,
                         "%s %s HTTP/1.1\r\nHost: %s\r\nAuthorization: Bearer %s\r\nContent-Type: %s\r\n"
                         "Content-Length: %u\r\nAccept: */*\r\nUser-Agent: PopkaStudio/3.15\r\nConnection: close\r\n\r\n",
                         method, path, u.host, an_key, ctype, (unsigned)body_len);
  if (n <= 0 || n >= (int)sizeof head) return -1;
  return an_write_all(c, (const uint8_t *)head, (size_t)n, sess);
}

struct AnHttp {
  int code;
  long clen;
  bool chunked;
  char ctype[48];
};
static int an_read_resp(AnHttp &h, NetworkClient *c, uint32_t sess) {
  memset(&h, 0, sizeof h);
  h.clen = -1;
  char line[512];
  int k = an_line(c, line, sizeof line, sess, 15000);
  if (k <= 0) return k == -2 ? -2 : -1;
  const char *sp = strchr(line, ' ');
  h.code = sp ? atoi(sp + 1) : 0;
  while ((k = an_line(c, line, sizeof line, sess, 15000)) > 0) {
    if (!strncasecmp(line, "content-length:", 15)) h.clen = atol(line + 15);
    else if (!strncasecmp(line, "transfer-encoding:", 18)) {
      if (strstr(line + 18, "chunked") || strstr(line + 18, "Chunked")) h.chunked = true, h.clen = -1;
    } else if (!strncasecmp(line, "content-type:", 13))
      strlcpy(h.ctype, line + 13 + strspn(line + 13, " "), sizeof h.ctype);
  }
  if (k == -2) return -2;
  if (k < 0) return -1;
  return h.code > 0 ? 0 : -1;
}

struct AnBody {
  NetworkClient *c;
  uint32_t sess;
  bool chunked;
  long rem;
  long chunk_rem;
  bool need_crlf;
  bool eof;
};
static void an_body_init(AnBody &b, const AnHttp &h, NetworkClient *c) {
  b.c = c, b.sess = an_sess, b.chunked = h.chunked, b.rem = h.clen, b.chunk_rem = 0;
  b.need_crlf = false, b.eof = false;
}
static int an_body_read(AnBody &b, uint8_t *out, int maxn) {
  if (maxn <= 0) return 0;
  for (;;) {
    if (b.eof) return 0;
    if (an_abort(b.sess)) return -2;
    if (b.chunked) {
      if (b.chunk_rem == 0) {
        if (b.need_crlf) {
          uint8_t cr[2];
          int g = 0;
          while (g < 2) {
            const int k = an_read_some(b.c, cr + g, 2 - g, b.sess, 10000);
            if (k <= 0) return k;
            g += k;
          }
          b.need_crlf = false;
        }
        char line[64];
        int k = an_line(b.c, line, sizeof line, b.sess, 10000);
        if (k < 0) return k;
        if (k == 0) {
          b.eof = true;
          return 0;
        }
        char *semi = strchr(line, ';');
        if (semi) *semi = 0;
        const long sz = strtol(line, nullptr, 16);
        if (sz <= 0) {
          char t[200];
          while ((k = an_line(b.c, t, sizeof t, b.sess, 5000)) > 0) {
          }
          b.eof = true;
          return 0;
        }
        b.chunk_rem = sz;
      }
      int want = min(maxn, 2048);
      if ((long)want > b.chunk_rem) want = (int)b.chunk_rem;
      const int k = an_read_some(b.c, out, want, b.sess, 15000);
      if (k <= 0) return k;
      b.chunk_rem -= k;
      if (b.chunk_rem == 0) b.need_crlf = true;
      return k;
    }
    if (b.rem >= 0) {
      if (b.rem == 0) {
        b.eof = true;
        return 0;
      }
      int want = maxn;
      if ((long)want > b.rem) want = (int)b.rem;
      const int k = an_read_some(b.c, out, want, b.sess, 15000);
      if (k <= 0) return k;
      b.rem -= k;
      return k;
    }
    const int k = an_read_some(b.c, out, maxn, b.sess, 15000);
    if (k == 0) {
      b.eof = true;
      return 0;
    }
    return k;
  }
}
static int an_body_need(AnBody &b, uint8_t *out, int n) {
  int got = 0;
  while (got < n) {
    const int k = an_body_read(b, out + got, n - got);
    if (k < 0) return k;
    if (k == 0) break;
    got += k;
  }
  return got;
}
static int an_body_collect(AnBody &b, uint8_t *out, int cap, int &len) {
  len = 0;
  for (;;) {
    if (len >= cap - 1) {
      out[len] = 0;
      return 0;
    }
    const int k = an_body_read(b, out + len, cap - 1 - len);
    if (k < 0) return k;
    if (k == 0) {
      out[len] = 0;
      return 0;
    }
    len += k;
  }
}
static int an_skip_bytes(AnBody &b, long n) {
  uint8_t tmp[256];
  while (n > 0) {
    const int want = (int)min<long>(n, sizeof tmp);
    const int k = an_body_read(b, tmp, want);
    if (k < 0) return k;
    if (k == 0) return -1;
    n -= k;
  }
  return 0;
}

static void an_http_error(int code, const char *what, const uint8_t *body, int len) {
  const char *detail = "";
  char detail_buf[180] = "";
  if (body && len > 0) {
    JsonDocument filter;
    filter["error"]["message"] = true;
    filter["detail"] = true;
    filter["message"] = true;
    JsonDocument doc(AnPsram::instance());
    if (!deserializeJson(doc, (const char *)body, len, DeserializationOption::Filter(filter))) {
      detail = doc["error"]["message"] | "";
      if (!detail[0]) detail = doc["detail"] | "";
      if (!detail[0]) {
        const JsonVariantConst m = doc["message"];
        if (m.is<const char *>()) detail = m.as<const char *>();
      }
      strlcpy(detail_buf, detail ? detail : "", sizeof detail_buf);
    }
  }
  char msg[260];
  if (code == 401 || code == 403)
    strlcpy(msg, TR(FL_TALK, "API key rejected. Check: agent key <key>", "API-ключ не подходит. Проверьте: agent key <ключ>"), sizeof msg);
  else if (code == 429)
    strlcpy(msg, TR(FL_TALK, "Too many requests (429). Try again shortly.", "Слишком много запросов (429). Повторите чуть позже."), sizeof msg);
  else if (code == 402)
    strlcpy(msg, TR(FL_TALK, "API balance is empty (402).", "Закончился баланс API (402)."), sizeof msg);
  else if (detail_buf[0])
    snprintf(msg, sizeof msg, TR(FL_TALK, "API error (%d, %s): %.150s", "Ошибка API (%d, %s): %.150s"), code, what, detail_buf);
  else
    snprintf(msg, sizeof msg, TR(FL_TALK, "Server error (%d, %s).", "Ошибка сервера (%d, %s)."), code, what);
  an_set_err(msg);
}

// ---------- resampling 24 kHz (or the WAV's rate) to the audio bus rate, into the speaker ring ----------
static bool an_spk_push(int16_t s, uint32_t sess) {
  while ((uint32_t)(an_sw - an_sr) >= AN_SPK - 512) {
    if (an_abort(sess)) return false;
    vTaskDelay(pdMS_TO_TICKS(4));
  }
  an_spk[an_sw & (AN_SPK - 1)] = s;
  an_sw++;
  an_tts_samples++;
  return true;
}
struct AnResamp {
  int src_rate, dst_rate, chan;
  bool first;
  int16_t prev;
  float idx, next_t;
  uint32_t sess;
};
static bool an_resamp_mono(AnResamp &r, int16_t m) {
  if (r.first) {
    r.prev = m, r.first = false, r.idx = 0, r.next_t = 0;
    return true;
  }
  r.idx += 1.0f;
  const float step = (float)r.src_rate / (float)r.dst_rate;
  if (step <= 0) return false;
  while (r.next_t <= r.idx) {
    const float f = r.next_t - (r.idx - 1.0f);
    const float v = (float)r.prev + ((float)m - (float)r.prev) * f;
    if (!an_spk_push((int16_t)lrintf(v), r.sess)) return false;
    r.next_t += step;
  }
  r.prev = m;
  return true;
}
static bool an_resamp_frames(AnResamp &r, const uint8_t *p, int frames) {
  const int bpf = r.chan == 2 ? 4 : 2;
  for (int i = 0; i < frames; i++) {
    const uint8_t *q = p + i * bpf;
    const int16_t l = (int16_t)((uint16_t)q[0] | ((uint16_t)q[1] << 8));
    int16_t m = l;
    if (r.chan == 2) {
      const int16_t rr = (int16_t)((uint16_t)q[2] | ((uint16_t)q[3] << 8));
      m = (int16_t)(((int32_t)l + (int32_t)rr) / 2);
    }
    if (!an_resamp_mono(r, m)) return false;
  }
  return true;
}
static int an_pipe_pcm(AnBody &body, long nbytes, AnResamp &r, bool &got_voice) {
  uint8_t buf[1024 + 4];
  int have = 0;
  const int bpf = r.chan == 2 ? 4 : 2;
  long remaining = nbytes;
  for (;;) {
    const int frames = have / bpf;
    if (frames > 0) {
      if (!an_resamp_frames(r, buf, frames)) return -2;
      if (!got_voice) {
        got_voice = true;
        an_voice_ms = max<uint32_t>(1, millis() - an_t0);
        LOG("agent: voice — %lu ms after the press\n", (unsigned long)an_voice_ms);
      }
      const int used = frames * bpf;
      if (have > used) memmove(buf, buf + used, have - used);
      have -= used;
    }
    if (remaining == 0 && have < bpf) break;
    int want = (int)sizeof buf - have;
    if (remaining >= 0 && remaining < want) want = (int)remaining;
    if (want <= 0) break;
    const int k = an_body_read(body, buf + have, want);
    if (k == -2) return -2;
    if (k < 0) return -1;
    if (k == 0) {
      if (remaining > 0) return -1;
      break;
    }
    have += k;
    if (remaining >= 0) remaining -= k;
  }
  return 0;
}

// ---------- the three cloud calls ----------
static int an_wait_net(uint32_t sess, uint32_t ms) {
  const uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED) {
    if (an_abort(sess)) return -2;
    if (millis() - t0 > ms) return 0;
    if (!an_join_at || millis() - an_join_at > 12000) {
      an_join_at = millis();
      hclk_room();
      WiFi.mode(WIFI_STA), WiFi.setSleep(false);
      halo_clock_join(true);
      LOG("agent: joining Wi-Fi\n");
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  return 1;
}

static void an_wav_header(uint8_t *h, uint32_t data_len, uint32_t rate) {
  memcpy(h, "RIFF", 4);
  const uint32_t rs = data_len + 36;
  h[4] = rs, h[5] = rs >> 8, h[6] = rs >> 16, h[7] = rs >> 24;
  memcpy(h + 8, "WAVEfmt ", 8);
  h[16] = 16, h[17] = 0, h[18] = 0, h[19] = 0;
  h[20] = 1, h[21] = 0;  // PCM
  h[22] = 1, h[23] = 0;  // mono
  h[24] = rate, h[25] = rate >> 8, h[26] = rate >> 16, h[27] = rate >> 24;
  const uint32_t br = rate * 2;
  h[28] = br, h[29] = br >> 8, h[30] = br >> 16, h[31] = br >> 24;
  h[32] = 2, h[33] = 0;  // block align
  h[34] = 16, h[35] = 0;
  memcpy(h + 36, "data", 4);
  h[40] = data_len, h[41] = data_len >> 8, h[42] = data_len >> 16, h[43] = data_len >> 24;
}

static int an_do_stt(uint32_t sess) {
  const uint32_t t0 = millis();
  const uint32_t ns = an_w - an_r;
  if (ns < 800) {
    an_set_err(TR(FL_TALK, "Too short. Hold your finger and speak.", "Слишком коротко. Удерживайте палец и говорите."));
    return 0;
  }
  if (!an_key[0]) {
    an_set_err(TR(FL_TALK, "No API key. Serial command: agent key <key>", "Нужен API-ключ. Команда в терминал: agent key <ключ>"));
    return 0;
  }
  AnUrl u;
  if (!an_parse_url(an_url, u)) {
    an_set_err(TR(FL_TALK, "Bad API URL in settings.", "Неверный URL API в настройках."));
    return 0;
  }
  const int nr = an_wait_net(sess, 12000);
  if (nr == -2) return 0;
  if (nr == 0) {
    an_set_err(TR(FL_TALK, "No Wi-Fi. Check the network.", "Нет Wi-Fi. Проверьте сеть."));
    return 0;
  }
  NetworkClient *c = an_open(u, sess);
  if (!c) {
    if (an_abort(sess)) return 0;
    an_set_err(TR(FL_TALK, "Cannot reach the server. Check the internet.", "Нет связи с сервером. Проверьте интернет."));
    return 0;
  }
  const int rate = an_rate;
  const char *B = "----PopkaAgentBoundary7MA4YWxkTrZu0gW";
  char pre[420], suf[80], path[200];
  const int prelen = snprintf(pre, sizeof pre,
                              "--%s\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\n%s\r\n"
                              "--%s\r\nContent-Disposition: form-data; name=\"response_format\"\r\n\r\njson\r\n"
                              "--%s\r\nContent-Disposition: form-data; name=\"file\"; filename=\"voice.wav\"\r\n"
                              "Content-Type: audio/wav\r\n\r\n",
                              B, an_stt, B, B);
  const int suflen = snprintf(suf, sizeof suf, "\r\n--%s--\r\n", B);
  const size_t data_len = (size_t)ns * 2;
  const size_t body_len = (size_t)prelen + 44 + data_len + (size_t)suflen;
  snprintf(path, sizeof path, "%s/audio/transcriptions", u.path);
  int r = an_send_head(c, u, "POST", path, body_len, "multipart/form-data; boundary=----PopkaAgentBoundary7MA4YWxkTrZu0gW", sess);
  if (r == 0) r = an_write_all(c, (const uint8_t *)pre, (size_t)prelen, sess);
  if (r == 0) {
    uint8_t wav[44];
    an_wav_header(wav, ns * 2, (uint32_t)rate);
    r = an_write_all(c, wav, 44, sess);
  }
  if (r == 0) {
    int16_t tmp[512];
    uint32_t done = 0;
    while (done < ns && r == 0) {
      const int k = (int)min<uint32_t>(512, ns - done);
      for (int i = 0; i < k; i++) tmp[i] = an_ring[(an_r + done + i) & (AN_RING - 1)];
      r = an_write_all(c, (const uint8_t *)tmp, (size_t)k * 2, sess);
      done += k;
    }
    if (r == 0) r = an_write_all(c, (const uint8_t *)suf, (size_t)suflen, sess);
  }
  if (r < 0) {
    c->stop();
    if (an_abort(sess)) return 0;
    an_set_err(TR(FL_TALK, "Connection lost while sending the voice.", "Связь оборвалась во время отправки голоса."));
    return 0;
  }
  AnHttp h;
  if (an_read_resp(h, c, sess) < 0) {
    c->stop();
    if (an_abort(sess)) return 0;
    an_set_err(TR(FL_TALK, "The server did not answer the speech recognition.", "Сервер не ответил на распознавание."));
    return 0;
  }
  if (!an_link_ms) an_link_ms = max<uint32_t>(1, millis() - an_t0);
  AnBody body;
  an_body_init(body, h, c);
  int len = 0;
  const int br = an_body_collect(body, an_msg, AN_MSG_CAP, len);
  c->stop();
  if (br == -2 || an_abort(sess)) return 0;
  if (br < 0) {
    an_set_err(TR(FL_TALK, "The server did not finish the recognition.", "Сервер не закончил распознавание."));
    return 0;
  }
  if (h.code < 200 || h.code >= 300) {
    an_http_error(h.code, TR(FL_TALK, "speech recognition", "распознавание"), an_msg, len);
    return 0;
  }
  JsonDocument filter;
  filter["text"] = true;
  filter["usage"]["cost"] = true;
  filter["usage"]["seconds"] = true;
  JsonDocument doc(AnPsram::instance());
  if (deserializeJson(doc, (const char *)an_msg, len, DeserializationOption::Filter(filter))) {
    an_set_err(TR(FL_TALK, "Could not read the recognition answer.", "Не удалось разобрать ответ распознавания."));
    return 0;
  }
  an_cur_stt_cost = doc["usage"]["cost"] | 0.0f;
  const char *text = doc["text"] | "";
  if (!text[0]) {
    an_set_err(TR(FL_TALK, "Didn't hear you. Try again.", "Не расслышал. Повторите ещё раз."));
    return 0;
  }
  an_put_q(text);
  LOG("agent: STT %lu ms, %lu samples (%.1f s), cost $%.6f\n", (unsigned long)(millis() - t0), (unsigned long)ns, ns / (float)rate, an_cur_stt_cost);
  return 1;
}

// Append a JSON-escaped string into dst at o (cap is the buffer size); false — no room
static bool an_jesc(char *dst, int cap, int &o, const char *s) {
  if (!s) s = "";
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    if (o + 8 >= cap) return false;
    switch (*p) {
      case '"': dst[o++] = '\\', dst[o++] = '"'; break;
      case '\\': dst[o++] = '\\', dst[o++] = '\\'; break;
      case '\n': dst[o++] = '\\', dst[o++] = 'n'; break;
      case '\r': dst[o++] = '\\', dst[o++] = 'r'; break;
      case '\t': dst[o++] = '\\', dst[o++] = 't'; break;
      default:
        if (*p < 0x20) o += snprintf(dst + o, cap - o, "\\u%04x", *p);
        else dst[o++] = (char)*p;
    }
  }
  return o < cap;
}
static int an_jmsg(char *dst, int cap, int o, const char *role, const char *content) {
  const int k = snprintf(dst + o, cap - o, "{\"role\":\"%s\",\"content\":\"", role);
  if (k <= 0 || o + k >= cap) return -1;
  o += k;
  if (!an_jesc(dst, cap, o, content)) return -1;
  const int e = snprintf(dst + o, cap - o, "\"}");
  if (e <= 0 || o + e >= cap) return -1;
  return o + e;
}

static float an_tts_rate() {  // USD per second of spoken audio, approximate (for the cost line)
  if (strstr(an_tts, "tts-1-hd")) return 0.0005f;
  if (strstr(an_tts, "gemini") && strstr(an_tts, "tts")) return 0.00025f;  // Gemini 2.5 Flash TTS ~ $0.015/min
  if (strstr(an_tts, "tts")) return 0.00025f;
  return 0.0f;
}
static void an_fmt_usd(float v, char *out, int cap) {
  if (v <= 0) snprintf(out, cap, "$0");
  else if (v < 0.00001f) snprintf(out, cap, "<$0.00001");
  else if (v < 0.001f) snprintf(out, cap, "$%.5f", v);
  else snprintf(out, cap, "$%.4f", v);
}
static bool an_cmd_prefix(const char *s, const char *w) {
  const size_t l = strlen(w);
  if (strncmp(s, w, l)) return false;
  return s[l] == ' ' || s[l] == ',' || s[l] == ':' || s[l] == 0;
}
static int an_voice_cmd(const char *q) {  // 1 — new chat, 2 — remember <text>, 3 — show memory, 0 — ordinary question
  char b[AN_Q_MAX + 1];
  strlcpy(b, q ? q : "", sizeof b);
  const int n = (int)strlen(b);
  int e = n;
  while (e > 0 && (b[e - 1] == ' ' || b[e - 1] == '.' || b[e - 1] == '!' || b[e - 1] == '?' || b[e - 1] == ',')) b[--e] = 0;
  for (int i = 0; i < e; i++) if (b[i] >= 'A' && b[i] <= 'Z') b[i] += 32;
  if (!strcmp(b, "новый чат") || !strcmp(b, "новый диалог") || !strcmp(b, "начни новый чат") ||
      !strcmp(b, "начни новый диалог") || !strcmp(b, "new chat") || !strcmp(b, "new session") ||
      !strcmp(b, "new conversation") || !strcmp(b, "start new chat")) return 1;
  if (!strcmp(b, "что ты помнишь") || !strcmp(b, "что в памяти") || !strcmp(b, "покажи память") ||
      !strcmp(b, "what do you remember") || !strcmp(b, "show memory") || !strcmp(b, "show my memory")) return 3;
  if (an_cmd_prefix(b, "запомни") || an_cmd_prefix(b, "remember")) return 2;
  return 0;
}
static const char *an_voice_payload(const char *q, bool *ru) {
  static char b[AN_Q_MAX + 1];
  strlcpy(b, q ? q : "", sizeof b);
  for (int i = 0; b[i]; i++) if (b[i] >= 'A' && b[i] <= 'Z') b[i] += 32;
  char *p = b;
  while (*p == ' ') p++;
  const size_t zl = strlen("запомни"), rl = strlen("remember");
  if (!strncmp(p, "запомни", zl)) {
    p += zl;
    while (*p == ' ' || *p == ',' || *p == ':') p++;
    *ru = true;
  } else if (!strncmp(p, "remember", rl)) {
    p += rl;
    while (*p == ' ' || *p == ',' || *p == ':') p++;
    *ru = false;
  } else *ru = false;
  return p;
}

static const char AN_SYS[] =
    "You are a concise voice assistant on a smartwatch. Reply in the language of the user's question. "
    "Keep it very short: at most 2 sentences, plain text, no markdown, no lists, no emoji.";

static int an_do_llm(uint32_t sess) {
  const uint32_t t0 = millis();
  if (!an_tx) return 0;
  char q[AN_Q_MAX + 1];
  an_cur_llm_cost = 0;
  an_cur_tokens_in = an_cur_tokens_out = 0;
  portENTER_CRITICAL(&an_mux);
  strlcpy(q, an_tx->q, sizeof q);
  portEXIT_CRITICAL(&an_mux);
  if (!q[0]) {
    an_set_err(TR(FL_TALK, "No question was heard.", "Вопрос не распознан."));
    return 0;
  }
  // Request JSON: system prompt + long-term memory + last messages of the active session + this question.
  char sys[AN_MEM_MAX + 512];
  strlcpy(sys, AN_SYS, sizeof sys);
  int o = 0;
  if (an_store_mx) xSemaphoreTake(an_store_mx, portMAX_DELAY);
  if (an_mem_txt && an_mem_txt[0]) {
    const int l = (int)strlen(sys);
    snprintf(sys + l, sizeof sys - l, "\n\nLong-term memory about the user (use it when relevant):\n%s", an_mem_txt);
  }
  o = snprintf((char *)an_msg, AN_MSG_CAP, "{\"model\":\"%s\",\"messages\":[", an_llm);
  if (o > 0) o = an_jmsg((char *)an_msg, AN_MSG_CAP, o, "system", sys);
  if (o > 0 && !an_direct_run && an_active >= 0 && an_active < an_nsess) {
    const AnStoredSess &ss = an_sessions[an_active];
    int budget = 3500, k = ss.n - 1, used = 0;
    while (k >= 0) {
      const int l = (int)strlen(ss.msg[k].text) + 48;
      if (used + l > budget) break;
      used += l, k--;
    }
    for (int i = k + 1; i < ss.n && o > 0; i++)
      o = an_jmsg((char *)an_msg, AN_MSG_CAP, o, ss.msg[i].role ? "assistant" : "user", ss.msg[i].text);
  }
  if (an_store_mx) xSemaphoreGive(an_store_mx);
  if (o > 0) o = an_jmsg((char *)an_msg, AN_MSG_CAP, o, "user", q);
  if (o > 0) {
    const char *tail = strstr(an_url, "openrouter.ai") ? "],\"max_tokens\":320,\"temperature\":0.5,\"usage\":{\"include\":true}}"
                                                        : "],\"max_tokens\":320,\"temperature\":0.5}";
    const int e = snprintf((char *)an_msg + o, AN_MSG_CAP - o, "%s", tail);
    if (e <= 0 || o + e >= AN_MSG_CAP) o = -1;
    else o += e;
  }
  if (o <= 0) {
    an_set_err(TR(FL_TALK, "The request is too long.", "Слишком длинный запрос."));
    return 0;
  }
  const int n = o;
  const int nr = an_wait_net(sess, 12000);
  if (nr == -2) return 0;
  if (nr == 0) {
    an_set_err(TR(FL_TALK, "No Wi-Fi. Check the network.", "Нет Wi-Fi. Проверьте сеть."));
    return 0;
  }
  AnUrl u;
  if (!an_parse_url(an_url, u)) return 0;
  NetworkClient *c = an_open(u, sess);
  if (!c) {
    if (an_abort(sess)) return 0;
    an_set_err(TR(FL_TALK, "Cannot reach the server. Check the internet.", "Нет связи с сервером. Проверьте интернет."));
    return 0;
  }
  char path[200];
  snprintf(path, sizeof path, "%s/chat/completions", u.path);
  int r = an_send_head(c, u, "POST", path, (size_t)n, "application/json", sess);
  if (r == 0) r = an_write_all(c, an_msg, (size_t)n, sess);
  if (r < 0) {
    c->stop();
    if (an_abort(sess)) return 0;
    an_set_err(TR(FL_TALK, "Connection lost while asking.", "Связь оборвалась во время запроса."));
    return 0;
  }
  AnHttp h;
  if (an_read_resp(h, c, sess) < 0) {
    c->stop();
    if (an_abort(sess)) return 0;
    an_set_err(TR(FL_TALK, "The server did not answer the question.", "Сервер не ответил на вопрос."));
    return 0;
  }
  AnBody body;
  an_body_init(body, h, c);
  int len = 0;
  const int br = an_body_collect(body, an_msg, AN_MSG_CAP, len);
  c->stop();
  if (br == -2 || an_abort(sess)) return 0;
  if (br < 0) {
    an_set_err(TR(FL_TALK, "The server did not finish the answer.", "Сервер не закончил ответ."));
    return 0;
  }
  if (h.code < 200 || h.code >= 300) {
    an_http_error(h.code, TR(FL_TALK, "answer", "ответ"), an_msg, len);
    return 0;
  }
  JsonDocument filter;
  filter["choices"][0]["message"]["content"] = true;
  filter["usage"]["cost"] = true;
  filter["usage"]["prompt_tokens"] = true;
  filter["usage"]["completion_tokens"] = true;
  JsonDocument doc(AnPsram::instance());
  if (deserializeJson(doc, (const char *)an_msg, len, DeserializationOption::Filter(filter))) {
    an_set_err(TR(FL_TALK, "Could not read the answer.", "Не удалось разобрать ответ."));
    return 0;
  }
  const char *ans = doc["choices"][0]["message"]["content"] | "";
  if (!ans[0]) {
    an_set_err(TR(FL_TALK, "The model returned an empty answer.", "Модель вернула пустой ответ."));
    return 0;
  }
  an_cur_llm_cost = doc["usage"]["cost"] | 0.0f;
  an_cur_tokens_in = doc["usage"]["prompt_tokens"] | 0;
  an_cur_tokens_out = doc["usage"]["completion_tokens"] | 0;
  an_put_a(ans, false);
  LOG("agent: LLM %lu ms, tokens %d+%d, cost $%.6f\n", (unsigned long)(millis() - t0), an_cur_tokens_in, an_cur_tokens_out, an_cur_llm_cost);
  return 1;
}

static int an_tts_stream(NetworkClient *c, const AnHttp &h, uint32_t sess) {
  AnBody body;
  an_body_init(body, h, c);
  uint8_t hdr[12];
  const int got = an_body_need(body, hdr, 12);
  if (got == -2) return -2;
  if (got < 12) return -1;
  const bool wav = !memcmp(hdr, "RIFF", 4) && !memcmp(hdr + 8, "WAVE", 4);
  AnResamp r{};
  r.src_rate = AN_TTS_HZ, r.dst_rate = an_rate, r.chan = 1, r.first = true, r.sess = sess;
  // the speaker (the audio task) starts taking samples from the ring
  an_flush = true, an_sw = 0, an_sr = 0, an_flush = false;
  snd_agent = an_play;
  snd_begin(an_rate);
  bool got_voice = false;
  int res = 0;
  if (wav) {
    for (;;) {
      uint8_t ch[8];
      const int g = an_body_need(body, ch, 8);
      if (g == -2) return -2;
      if (g < 8) return -1;
      const uint32_t sz = (uint32_t)ch[4] | ((uint32_t)ch[5] << 8) | ((uint32_t)ch[6] << 16) | ((uint32_t)ch[7] << 24);
      if (!memcmp(ch, "fmt ", 4)) {
        uint8_t fmt[40];
        const int take = (int)min<uint32_t>(sz, sizeof fmt);
        const int gf = an_body_need(body, fmt, take);
        if (gf == -2) return -2;
        if (gf < take) return -1;
        if (take >= 16) {
          r.chan = fmt[2] | (fmt[3] << 8);
          r.src_rate = (int)((uint32_t)fmt[4] | ((uint32_t)fmt[5] << 8) | ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24));
          const int bits = fmt[14] | (fmt[15] << 8);
          LOG("agent: tts wav %d Hz %d ch %d bit\n", r.src_rate, r.chan, bits);
          if (bits != 16 || (r.chan != 1 && r.chan != 2) || r.src_rate < 8000 || r.src_rate > 48000) return -1;
        }
        const long skip = (long)sz - take + (long)(sz & 1);
        if (skip > 0) {
          const int sk = an_skip_bytes(body, skip);
          if (sk < 0) return sk;
        }
      } else if (!memcmp(ch, "data", 4)) {
        const long nbytes = sz == 0xFFFFFFFFu ? -1 : (long)sz;
        res = an_pipe_pcm(body, nbytes, r, got_voice);
        if (res < 0) return res;
        if (sz & 1) an_skip_bytes(body, 1);
        break;
      } else {
        const long skip = (long)sz + (long)(sz & 1);
        const int sk = an_skip_bytes(body, skip);
        if (sk < 0) return sk;
      }
    }
  } else {
    if (!an_resamp_frames(r, hdr, 12 / 2)) return -2;
    res = an_pipe_pcm(body, -1, r, got_voice);
    if (res < 0) return res;
  }
  return got_voice ? 0 : -1;
}

static int an_do_tts_body(uint32_t sess) {
  const uint32_t t0 = millis();
  if (!an_tx) return 0;
  char ans[AN_A_MAX + 1];
  portENTER_CRITICAL(&an_mux);
  strlcpy(ans, an_tx->a, sizeof ans);
  portEXIT_CRITICAL(&an_mux);
  if (!ans[0]) return 0;
  const int nr = an_wait_net(sess, 12000);
  if (nr != 1) return 0;
  AnUrl u;
  if (!an_parse_url(an_url, u)) return 0;
  NetworkClient *c = an_open(u, sess);
  if (!c) return 0;
  an_json_str((char *)an_esc, AN_ESC_CAP, ans);
  const int n = snprintf((char *)an_msg, AN_MSG_CAP,
                         "{\"model\":\"%s\",\"voice\":\"%s\",\"input\":\"%s\",\"response_format\":\"%s\"}",
                         an_tts, an_voice, an_esc, an_fmt);
  if (n <= 0 || n >= AN_MSG_CAP) {
    c->stop();
    LOG("agent: tts request too long\n");
    return 0;
  }
  char path[200];
  snprintf(path, sizeof path, "%s/audio/speech", u.path);
  int r = an_send_head(c, u, "POST", path, (size_t)n, "application/json", sess);
  if (r == 0) r = an_write_all(c, an_msg, (size_t)n, sess);
  if (r < 0) {
    c->stop();
    if (!an_abort(sess)) LOG("agent: tts send failed\n");
    return 0;
  }
  AnHttp h;
  if (an_read_resp(h, c, sess) < 0) {
    c->stop();
    if (!an_abort(sess)) LOG("agent: tts no response\n");
    return 0;
  }
  if (h.code < 200 || h.code >= 300) {
    AnBody b;
    an_body_init(b, h, c);
    int len = 0;
    const int br = an_body_collect(b, an_msg, AN_MSG_CAP, len);
    c->stop();
    if (br == -2 || an_abort(sess)) return 0;
    LOG("agent: tts http %d %.120s\n", h.code, len ? (const char *)an_msg : "");
    return 0;
  }
  if (strstr(h.ctype, "json")) {
    c->stop();
    LOG("agent: tts got json instead of audio\n");
    return 0;
  }
  an_tts_samples = 0;
  const int pr = an_tts_stream(c, h, sess);
  c->stop();
  if (pr == -2 || an_abort(sess)) return 0;
  an_cur_tts_cost = an_tts_samples / (float)an_rate * an_tts_rate();
  if (pr < 0) {
    LOG("agent: tts stream failed (%d)\n", pr);
    return 0;
  }
  LOG("agent: tts %lu ms, %.1f s, cost $%.6f\n", (unsigned long)(millis() - t0), an_tts_samples / (float)an_rate, an_cur_tts_cost);
  return 1;
}

static int an_do_tts(uint32_t sess) {
  an_tts_busy = true;
  const int r = an_do_tts_body(sess);
  an_tts_busy = false;
  return r;
}

static void an_finish_sess() {
  if (an_tx) {
    portENTER_CRITICAL(&an_mux);
    an_tx->adone = true, an_tx->aseq++;
    portEXIT_CRITICAL(&an_mux);
  }
  an_answered = true;
  an_want = false;
  LOG("agent: done — link %lu ms, first words %lu, final %lu, answer %lu, voice %lu\n", (unsigned long)an_link_ms,
      (unsigned long)an_first_ms, (unsigned long)an_final_ms, (unsigned long)an_answer_ms, (unsigned long)an_voice_ms);
}

// ---------- the task: Wi-Fi, the microphones, the three calls ----------
static void an_run() {
  an_task_on = true;
  bool held = false, mic = false;
  uint32_t idle_since = 0;
  int16_t chunk[320];
  for (;;) {
    const uint32_t now = millis();
    const bool want = an_want;
    if (!want) {
      if (!idle_since) idle_since = now;
      if (now - idle_since > AN_IDLE_MS) break;
    } else idle_since = 0;
    if (want && !held) held = true, hclk_holds |= HCLK_HOLD_AGENT, halo_stay_awake(true);
    if (want && WiFi.status() != WL_CONNECTED && (!an_join_at || now - an_join_at > 12000)) {
      an_join_at = now;
      hclk_room();
      WiFi.mode(WIFI_STA), WiFi.setSleep(false);
      halo_clock_join(true);
      LOG("agent: joining Wi-Fi\n");
    }
    if (WiFi.status() == WL_CONNECTED) an_join_at = 0;
    if (!an_want) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
    const uint32_t sess = an_sess;
    an_cur_stt_cost = an_cur_llm_cost = an_cur_tts_cost = 0;
    // ---- a typed test question, or listening to the microphones ----
    if (an_ask_pending) {
      an_ask_pending = false;
      an_put_q(an_ask);
    } else {
      an_direct_run = false;
      if (an_mic) {
        if (!mic) {
          const int r = halo_mic_begin(16000);
          if (r > 0) {
            mic = true, an_rate = r;
            snd_begin(r);
            LOG("agent: microphones on at %d Hz\n", r);
          } else {
            an_fail = 4, an_mic = false, an_want = false;
            LOG("agent: no microphones\n");
            continue;
          }
        }
        while (an_mic && an_want && an_sess == sess) {
          int k;
          while ((k = halo_mic_read(chunk, 320)) > 0) {
            for (int i = 0; i < k; i++) an_ring[an_w++ & (AN_RING - 1)] = chunk[i];
            if (an_w - an_r > AN_RING) an_r = an_w - AN_RING;
            if (an_follow) {
              float sq = 0;
              for (int i = 0; i < k; i++) sq += (float)chunk[i] * (float)chunk[i];
              const float rms = k > 0 ? sqrtf(sq / (float)k) : 0;
              if (rms > 450.0f) {
                an_vad_speech = true, an_vad_quiet_ms = 0;
              } else if (an_vad_speech) {
                an_vad_quiet_ms += (uint32_t)((uint32_t)k * 1000 / (uint32_t)an_rate);
              }
            }
          }
          if (an_follow) {
            const uint32_t held_ms = millis() - an_t0;
            if (an_vad_speech && (an_vad_quiet_ms > 750 || held_ms > 15000)) {
              an_follow = false, an_mic = false, an_follow_state = 1;
              LOG("agent: follow-up captured (%.1f s)\n", (an_w - an_r) / (float)an_rate);
            } else if (!an_vad_speech && held_ms > 20000) {
              an_follow = false, an_mic = false, an_want = false, an_follow_state = 2;
              LOG("agent: follow-up — no speech, leaving\n");
            }
          }
          vTaskDelay(pdMS_TO_TICKS(5));
        }
        if (mic && (an_sess != sess || !an_want)) {  // dropped before the hold / left
          int k;
          while ((k = halo_mic_read(chunk, 320)) > 0) {
          }
          halo_mic_end(), mic = false;
          continue;
        }
        {
          int k;
          while ((k = halo_mic_read(chunk, 320)) > 0) {
            for (int i = 0; i < k; i++) an_ring[an_w++ & (AN_RING - 1)] = chunk[i];
            if (an_w - an_r > AN_RING) an_r = an_w - AN_RING;
          }
        }
        halo_mic_end(), mic = false;
        an_up_ms = millis();
        if (!an_commit) {
          if (an_sess == sess) an_want = false;
          LOG("agent: dropped before the hold\n");
          continue;
        }
        LOG("agent: let go — %.1f s of voice\n", (an_w - an_r) / (float)an_rate);
      }
      if (an_sess != sess || !an_want) continue;
      const int sr = an_do_stt(sess);
      if (sr <= 0) {
        if (an_sess == sess && an_want) an_want = false, an_answered = true;
        continue;
      }
    }
    if (an_sess != sess || !an_want) continue;
    char qbuf[AN_Q_MAX + 1];
    portENTER_CRITICAL(&an_mux);
    strlcpy(qbuf, an_tx->q, sizeof qbuf);
    portEXIT_CRITICAL(&an_mux);

    // ---- voice commands: new chat / remember / show memory (no LLM call) ----
    if (!an_direct_run) {
      const int cmd = an_voice_cmd(qbuf);
      if (cmd) {
        char reply[AN_A_MAX + 1];
        const bool ruCmd = (bool)strstr(qbuf, "\xD0") || (bool)strstr(qbuf, "\xD1");
        bool filled = true;
        if (cmd == 1) {
          if (an_store_mx) {
            xSemaphoreTake(an_store_mx, portMAX_DELAY);
            an_sess_new();
            xSemaphoreGive(an_store_mx);
            an_hist_gen++;
            an_store_save_async();
          }
          strlcpy(reply, ruCmd ? "Начинаю новый диалог." : "Starting a new chat.", sizeof reply);
          LOG("agent: new chat %u\n", an_nsess ? (unsigned)an_sessions[an_active].id : 0);
        } else if (cmd == 2) {
          bool ruPay = true;
          const char *pay = an_voice_payload(qbuf, &ruPay);
          if (an_store_mx) {
            xSemaphoreTake(an_store_mx, portMAX_DELAY);
            filled = an_mem_append(pay);
            xSemaphoreGive(an_store_mx);
            if (filled) an_store_save_async();
          }
          strlcpy(reply, filled ? (ruPay ? "Записал в память." : "Saved to memory.") : (ruPay ? "Память заполнена." : "Memory is full."), sizeof reply);
          LOG("agent: memory append %s\n", filled ? "ok" : "full");
        } else {
          if (an_store_mx) xSemaphoreTake(an_store_mx, portMAX_DELAY);
          const bool empty = !an_mem_txt || !an_mem_txt[0];
          if (empty) strlcpy(reply, ruCmd ? "Память пуста." : "Memory is empty.", sizeof reply);
          else an_copy_text(reply, AN_A_MAX, an_mem_txt);
          if (an_store_mx) xSemaphoreGive(an_store_mx);
        }
        an_put_a(reply, false);
        if (an_sess != sess || !an_want) continue;
        if (!an_mute) an_do_tts(sess);  // (the Answer → Text only setting of the Agent layer)
        if (an_sess != sess || !an_want) continue;
        char cs[24], disp[AN_A_MAX + 64];
        const float vtotal = an_cur_stt_cost + an_cur_tts_cost;
        an_fmt_usd(vtotal, cs, sizeof cs);
        if (vtotal > 0) {
          int blen = (int)strlen(reply);
          const int maxbase = AN_A_MAX - (int)strlen(cs) - 8;
          if (blen > maxbase) {
            blen = maxbase;
            while (blen > 0 && ((const unsigned char *)reply)[blen] >> 6 == 2) blen--;
          }
          snprintf(disp, sizeof disp, "%.*s ≈ %s", blen, reply, cs);
        } else strlcpy(disp, reply, sizeof disp);
        an_put_a(disp, false);
        an_finish_sess();
        vTaskDelay(pdMS_TO_TICKS(10));
        continue;
      }
    }

    const int lr = an_do_llm(sess);
    if (lr <= 0) {
      if (an_sess == sess && an_want) an_want = false, an_answered = true;
      continue;
    }
    if (an_sess != sess || !an_want) continue;
    char ans_raw[AN_A_MAX + 1];
    portENTER_CRITICAL(&an_mux);
    strlcpy(ans_raw, an_tx->a, sizeof ans_raw);
    portEXIT_CRITICAL(&an_mux);
    if (!an_mute) an_do_tts(sess);  // the answer is already on the screen; a voice failure is only logged
    if (an_sess != sess || !an_want) continue;
    const float total = an_cur_stt_cost + an_cur_llm_cost + an_cur_tts_cost;
    if (!an_direct_run && an_store_mx) {
      xSemaphoreTake(an_store_mx, portMAX_DELAY);
      if (an_active < 0 || an_active >= an_nsess) an_sess_new();
      an_sess_add_msg(an_active, false, qbuf, an_cur_stt_cost);
      an_sess_add_msg(an_active, true, ans_raw, an_cur_llm_cost + an_cur_tts_cost);
      xSemaphoreGive(an_store_mx);
      an_turn_stored = true;
      an_hist_gen++;
      an_store_save_async();
    }
    LOG("agent: cost: stt $%.6f + llm $%.6f + tts $%.6f = $%.6f, tokens %d+%d\n",
        an_cur_stt_cost, an_cur_llm_cost, an_cur_tts_cost, total, an_cur_tokens_in, an_cur_tokens_out);
    {
      char cs[24], disp[AN_A_MAX + 64];
      an_fmt_usd(total, cs, sizeof cs);
      int blen = (int)strlen(ans_raw);
      const int maxbase = AN_A_MAX - (int)strlen(cs) - 8;
      if (blen > maxbase) {
        blen = maxbase;
        while (blen > 0 && ((const unsigned char *)ans_raw)[blen] >> 6 == 2) blen--;
      }
      snprintf(disp, sizeof disp, "%.*s ≈ %s", blen, ans_raw, cs);
      an_put_a(disp, false);
    }
    if (an_sess == sess && an_want) an_finish_sess();
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  if (mic) halo_mic_end();
  if (held) {
    hclk_holds &= ~HCLK_HOLD_AGENT;
    WiFi.setSleep(true);  // (the Agent turned it off for the stream: back for the clock's joins)
    if (!hclk_busy && !hclk_holds) WiFi.disconnect(true), WiFi.mode(WIFI_OFF);
    halo_stay_awake(false);
  }
  an_join_at = 0;
  LOG("agent: Wi-Fi off — the Agent left\n");
  an_task_on = false;
}

// Parked between calls, woken by a notify: a task deleting itself with caps can hang IDF
static TaskHandle_t an_th;
static void an_task(void *) {
  for (;;) {
    an_run();
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
  }
}
static bool an_task_up() {
  if (an_task_on) return true;
  if (!an_ring) an_ring = (int16_t *)heap_caps_malloc(AN_RING * 2, MALLOC_CAP_SPIRAM);
  if (!an_spk) an_spk = (int16_t *)heap_caps_malloc(AN_SPK * 2, MALLOC_CAP_SPIRAM);
  if (!an_tx) an_tx = (AnText *)heap_caps_calloc(1, sizeof(AnText), MALLOC_CAP_SPIRAM);
  if (!an_msg) an_msg = (uint8_t *)heap_caps_malloc(AN_MSG_CAP, MALLOC_CAP_SPIRAM);
  if (!an_esc) an_esc = (uint8_t *)heap_caps_malloc(AN_ESC_CAP, MALLOC_CAP_SPIRAM);
  if (!an_ring || !an_spk || !an_tx || !an_msg || !an_esc) return LOG("agent: no PSRAM\n"), false;
  an_task_on = true;  // (before it runs: no second one)
  if (an_th) xTaskNotifyGive(an_th);
  else if (xTaskCreatePinnedToCoreWithCaps(an_task, "agent", 16384, nullptr, 3, &an_th, 0, MALLOC_CAP_SPIRAM) != pdPASS)
    return an_th = nullptr, an_task_on = false, LOG("agent: no task\n"), false;
  return true;
}

// ---------- talk.h's side (the same names as the watch's voice.h) ----------
static void wxv_agent() {  // every frame the Agent is on the screen (no standing Wi-Fi: only a question wakes the task)
  an_agent_ms = millis();
}
static bool wxv_arm_common(bool follow) {
  if (!an_task_up()) return false;
  an_flush = true;
  portENTER_CRITICAL(&an_mux);
  const uint16_t qs = an_tx->qseq + 1, as = an_tx->aseq + 1;
  memset(an_tx, 0, sizeof *an_tx);
  an_tx->qseq = qs, an_tx->aseq = as;
  portEXIT_CRITICAL(&an_mux);
  an_w = an_r = 0, an_fail = 0, an_up_ms = 0, an_answered = false, an_commit = false;
  an_commit_ms = an_link_ms = an_first_ms = an_final_ms = an_answer_ms = an_voice_ms = 0;
  an_t0 = millis();
  an_mic = true, an_want = true, an_ask_pending = false, an_direct_run = false;
  an_follow = follow, an_follow_state = 0, an_vad_speech = false, an_vad_quiet_ms = 0, an_last_err = false;
  an_sess++;
  LOG("agent: armed%s\n", follow ? " (follow-up)" : "");
  return true;
}
static bool wxv_arm() { return wxv_arm_common(false); }
static bool wxv_arm_follow() { return wxv_arm_common(true); }
static uint8_t wxv_follow_state() { return an_follow_state; }
static bool wxv_speaking() { return an_tts_busy || (an_sw != an_sr); }
static bool wxv_can_follow() { return !an_last_err && !an_direct_run; }
static bool wxv_start() {
  an_turn_stored = false;  // (a new question: its answer is not in the session until it is answered)
  if (!(an_want && an_mic && !an_commit) && !wxv_arm()) return false;
  an_commit_ms = max<uint32_t>(1, millis() - an_t0), an_commit = true;
  LOG("agent: listening — held %lu ms after the press\n", (unsigned long)an_commit_ms);
  return true;
}
static void wxv_disarm() {
  if (!an_commit && (an_mic || an_want)) {
    an_mic = false, an_want = false, an_flush = true, an_follow = false, an_follow_state = 0;
    an_sess++;
  }
}
static void wxv_letgo() {
  if (an_mic) an_mic = false;
}
static void wxv_stop() {  // the Agent left (a tap, another screen): no more of it, its voice too
  an_mic = false, an_want = false, an_flush = true, an_follow = false, an_follow_state = 0;
  an_sess++;
}
static int wxv_failed() { return an_fail; }
static bool wxv_linked() { return an_link_ms != 0; }
static bool wxv_read(uint16_t &qseq, char *q, int &qn, bool &qdone, uint16_t &aseq, char *a, int &an, bool &adone) {
  if (!an_tx) return false;
  bool changed = false;
  portENTER_CRITICAL(&an_mux);
  const AnText &T = *an_tx;
  if (T.qseq != qseq) qseq = T.qseq, memcpy(q, T.q, T.qn + 1), qn = T.qn, qdone = T.qdone, changed = true;
  if (T.aseq != aseq) {
    aseq = T.aseq, adone = T.adone, changed = true;
    if (T.err[0]) {
      const int k = (int)strlen(T.err);
      memcpy(a, T.err, k + 1), an = k;
    } else memcpy(a, T.a, T.an + 1), an = T.an;
  }
  portEXIT_CRITICAL(&an_mux);
  return changed;
}
static void wxv_set_mute(bool m) { an_mute = m; }
static bool wxv_turn_stored() { return an_turn_stored; }
// Copy the active session's messages into talk.h's dialog buffer (called from the frame task; tries the store mutex
// without waiting — 1 copied, 0 unchanged, -1 busy: try again next frame)
static int wxv_hist_read(TkChat &H) {
  if (!an_store_mx || !an_sessions) { H.stored_n = 0, H.sig = 0; return 0; }
  if (xSemaphoreTake(an_store_mx, 0) != pdTRUE) return -1;
  const uint32_t gen = an_hist_gen;
  if (gen == H.sig) { xSemaphoreGive(an_store_mx); return 0; }
  int n = 0;
  if (an_active >= 0 && an_active < an_nsess) {
    const AnStoredSess &ss = an_sessions[an_active];
    for (int i = 0; i < ss.n && n < TK_CH_MSGS - 2; i++) {
      const AnStoredMsg &m = ss.msg[i];
      H.len[n] = (uint16_t)an_copy_text(H.text[n], TK_CH_BYTES - 1, m.text ? m.text : "");
      H.role[n] = m.role ? 1 : 0;
      n++;
    }
  }
  H.stored_n = n, H.sig = gen;
  xSemaphoreGive(an_store_mx);
  return 1;
}

// ---------- settings on the serial port ----------
static void an_pref_str(Preferences &p, const char *k, char *dst, size_t cap, const char *def) {
  char tmp[220];
  const size_t n = p.getString(k, tmp, min(cap, sizeof tmp));
  if (n) strlcpy(dst, tmp, cap);
  else if (def) strlcpy(dst, def, cap);
}

static void an_meminfo_cmd(const char *) {
  size_t msgs = 0, sbytes = 0;
  if (an_store_mx) {
    xSemaphoreTake(an_store_mx, portMAX_DELAY);
    for (int i = 0; i < an_nsess; i++) {
      msgs += an_sessions[i].n;
      for (int k = 0; k < an_sessions[i].n; k++) sbytes += an_sessions[i].msg[k].text ? strlen(an_sessions[i].msg[k].text) : 0;
    }
    xSemaphoreGive(an_store_mx);
  }
  const esp_partition_t *nvs = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, nullptr);
  const esp_partition_t *app = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, nullptr);
  Serial.printf("meminfo: internal total %u free %u largest %u lowest %u dma %u\n",
                (unsigned)(heap_caps_get_total_size(MALLOC_CAP_INTERNAL) / 1024),
                (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
                (unsigned)(heap_caps_get_free_size(MALLOC_CAP_DMA) / 1024));
  Serial.printf("meminfo: psram total %u free %u largest %u\n",
                (unsigned)(heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024),
                (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
  Serial.printf("meminfo: flash app %u ffat %u nvs %u store %u\n",
                (unsigned)(app ? app->size : 0), (unsigned)(an_store_part ? an_store_part->size : 0),
                (unsigned)(nvs ? nvs->size : 0), (unsigned)AN_STORE_SIZE);
  Serial.printf("meminfo: agent sessions %d msgs %u text %u mem %u ring %u spk %u msg %u esc %u store_data %u\n",
                an_nsess, (unsigned)msgs, (unsigned)sbytes, (unsigned)(an_mem_txt ? strlen(an_mem_txt) : 0),
                (unsigned)(an_ring ? AN_RING * 2 : 0), (unsigned)(an_spk ? AN_SPK * 2 : 0), (unsigned)(an_msg ? AN_MSG_CAP : 0), (unsigned)(an_esc ? AN_ESC_CAP : 0),
                (unsigned)(sbytes + (an_mem_txt ? strlen(an_mem_txt) : 0)));
  Serial.print("meminfo: SEND\n");
}

static void agentcloud_build() {
  mbedtls_platform_set_calloc_free(AnMbedAlloc::calloc_fn, AnMbedAlloc::free_fn);
  an_store_init();
  halo_command("meminfo", an_meminfo_cmd);
  Preferences p;
  if (p.begin("agentc", true)) {
    an_pref_str(p, "key", an_key, sizeof an_key, "");
    an_pref_str(p, "url", an_url, sizeof an_url, "https://api.openai.com/v1");
    an_pref_str(p, "stt", an_stt, sizeof an_stt, "gpt-4o-mini-transcribe");
    an_pref_str(p, "llm", an_llm, sizeof an_llm, "gpt-4o-mini");
    an_pref_str(p, "tts", an_tts, sizeof an_tts, "gpt-4o-mini-tts");
    an_pref_str(p, "voice", an_voice, sizeof an_voice, "nova");
    an_pref_str(p, "fmt", an_fmt, sizeof an_fmt, "pcm");
    p.end();
  }
  halo_command("agent", [](const char *a) {
    while (*a == ' ') a++;
    if (!strncmp(a, "key", 3) && (a[3] == 0 || a[3] == ' ')) {
      const char *v = a + 3;
      while (*v == ' ') v++;
      strlcpy(an_key, v, sizeof an_key);
      Preferences p;
      if (p.begin("agentc", false)) p.putString("key", an_key), p.end();
      return (void)LOG("agent: key %s (%u chars)\n", an_key[0] ? "set" : "cleared", (unsigned)strlen(an_key));
    }
    if (!strncmp(a, "url", 3) && (a[3] == 0 || a[3] == ' ')) {
      const char *v = a + 3;
      while (*v == ' ') v++;
      strlcpy(an_url, v, sizeof an_url);
      Preferences p;
      if (p.begin("agentc", false)) p.putString("url", an_url), p.end();
      return (void)LOG("agent: url %s\n", an_url);
    }
    static const char *const names[] = {"stt", "llm", "tts", "voice", "fmt"};
    char *const dsts[] = {an_stt, an_llm, an_tts, an_voice, an_fmt};
    const size_t caps[] = {sizeof an_stt, sizeof an_llm, sizeof an_tts, sizeof an_voice, sizeof an_fmt};
    for (int i = 0; i < 5; i++) {
      const size_t l = strlen(names[i]);
      if (!strncmp(a, names[i], l) && (a[l] == 0 || a[l] == ' ')) {
        const char *v = a + l;
        while (*v == ' ') v++;
        strlcpy(dsts[i], v, caps[i]);
        Preferences p;
        if (p.begin("agentc", false)) p.putString(names[i], dsts[i]), p.end();
        return (void)LOG("agent: %s %s\n", names[i], dsts[i]);
      }
    }
    if (!strncmp(a, "mem", 3) && (a[3] == ' ' || a[3] == 0)) {
      const char *v = a + 3;
      while (*v == ' ') v++;
      if (!an_store_mx) return (void)Serial.print("agent: SEND\n");
      if (!strncmp(v, "show", 4)) {
        xSemaphoreTake(an_store_mx, portMAX_DELAY);
        Serial.printf("agent: MEM %u\n", (unsigned)strlen(an_mem_txt ? an_mem_txt : ""));
        Serial.printf("agent: MEMB ");
        an_b64_enc((const uint8_t *)(an_mem_txt ? an_mem_txt : ""), (int)strlen(an_mem_txt ? an_mem_txt : ""), an_b64out);
        Serial.print(an_b64out);
        Serial.print("\n");
        xSemaphoreGive(an_store_mx);
        return (void)Serial.print("agent: SEND\n");
      }
      if (!strncmp(v, "clear", 5)) {
        xSemaphoreTake(an_store_mx, portMAX_DELAY);
        if (an_mem_txt) an_mem_txt[0] = 0;
        xSemaphoreGive(an_store_mx);
        return (void)Serial.print("agent: SEND\n");
      }
      if (!strncmp(v, "add ", 4)) {
        uint8_t tmp[160];
        char str[161];
        const int n = an_b64_dec(v + 4, tmp, sizeof tmp - 1);
        memcpy(str, tmp, n), str[n] = 0;
        xSemaphoreTake(an_store_mx, portMAX_DELAY);
        an_mem_append_raw(str);
        xSemaphoreGive(an_store_mx);
        return (void)Serial.print("agent: SEND\n");
      }
      if (!strncmp(v, "save", 4)) {
        xSemaphoreTake(an_store_mx, portMAX_DELAY);
        an_store_save();
        xSemaphoreGive(an_store_mx);
        return (void)Serial.print("agent: SEND\n");
      }
      return (void)Serial.print("agent: SEND\n");
    }
    if (!strncmp(a, "sess", 4) && (a[4] == ' ' || a[4] == 0)) {
      const char *v = a + 4;
      while (*v == ' ') v++;
      if (!an_store_mx) return (void)Serial.print("agent: SEND\n");
      if (!strncmp(v, "list", 4)) {
        xSemaphoreTake(an_store_mx, portMAX_DELAY);
        Serial.printf("agent: SLIST %d\n", an_nsess);
        for (int i = 0; i < an_nsess; i++) {
          const AnStoredSess &ss = an_sessions[i];
          an_b64_enc((const uint8_t *)ss.title, (int)strlen(ss.title), an_b64out);
          Serial.printf("agent: SESS %u %d %u %.6f %u %s\n", (unsigned)ss.id, i == an_active ? 1 : 0,
                        (unsigned)ss.updated, ss.cost, (unsigned)ss.n, an_b64out);
        }
        xSemaphoreGive(an_store_mx);
        return (void)Serial.print("agent: SEND\n");
      }
      if (!strncmp(v, "show ", 5)) {
        const int id = atoi(v + 5);
        xSemaphoreTake(an_store_mx, portMAX_DELAY);
        const int i = an_sess_index((uint16_t)id);
        if (i >= 0) {
          const AnStoredSess &ss = an_sessions[i];
          an_b64_enc((const uint8_t *)ss.title, (int)strlen(ss.title), an_b64out);
          Serial.printf("agent: SMETA %u %d %u %.6f %u %s\n", (unsigned)ss.id, i == an_active ? 1 : 0,
                        (unsigned)ss.updated, ss.cost, (unsigned)ss.n, an_b64out);
          for (int k = 0; k < ss.n; k++) {
            const AnStoredMsg &m = ss.msg[k];
            an_b64_enc((const uint8_t *)(m.text ? m.text : ""), (int)strlen(m.text ? m.text : ""), an_b64out);
            Serial.printf("agent: SMSG %c %u %.6f %s\n", m.role ? 'A' : 'U', (unsigned)m.ts, m.cost, an_b64out);
          }
        }
        xSemaphoreGive(an_store_mx);
        return (void)Serial.print("agent: SEND\n");
      }
      if (!strncmp(v, "new", 3)) {
        xSemaphoreTake(an_store_mx, portMAX_DELAY);
        const int i = an_sess_new();
        an_store_save();
        const unsigned id = i >= 0 ? an_sessions[i].id : 0;
        xSemaphoreGive(an_store_mx);
        an_hist_gen++;
        LOG("agent: new session %u\n", id);
        return (void)Serial.print("agent: SEND\n");
      }
      if (!strncmp(v, "use ", 4)) {
        const int id = atoi(v + 4);
        xSemaphoreTake(an_store_mx, portMAX_DELAY);
        const int i = an_sess_index((uint16_t)id);
        if (i >= 0) an_active = i, an_store_save();
        xSemaphoreGive(an_store_mx);
        an_hist_gen++;
        return (void)Serial.print("agent: SEND\n");
      }
      if (!strncmp(v, "del ", 4)) {
        const int id = atoi(v + 4);
        xSemaphoreTake(an_store_mx, portMAX_DELAY);
        const int i = an_sess_index((uint16_t)id);
        if (i >= 0) an_sess_del_at(i), an_store_save();
        xSemaphoreGive(an_store_mx);
        an_hist_gen++;
        return (void)Serial.print("agent: SEND\n");
      }
      return (void)Serial.print("agent: SEND\n");
    }
    if ((!strncmp(a, "ask", 3) && (a[3] == ' ' || a[3] == 0)) ||
        (!strncmp(a, "chat", 4) && (a[4] == ' ' || a[4] == 0))) {
      const bool direct = a[0] == 'a';
      const char *v = a + (direct ? 3 : 4);
      while (*v == ' ') v++;
      if (!*v) return (void)LOG("agent: %s needs text\n", direct ? "ask" : "chat");
      if (!an_task_up()) return;
      an_flush = true;
      portENTER_CRITICAL(&an_mux);
      const uint16_t qs = an_tx->qseq + 1, as = an_tx->aseq + 1;
      memset(an_tx, 0, sizeof *an_tx);
      an_tx->qseq = qs, an_tx->aseq = as;
      portEXIT_CRITICAL(&an_mux);
      strlcpy(an_ask, v, sizeof an_ask);
      an_w = an_r = 0, an_fail = 0, an_up_ms = 0, an_answered = false, an_commit = true;
      an_commit_ms = an_link_ms = an_first_ms = an_final_ms = an_answer_ms = an_voice_ms = 0;
      an_t0 = millis(), an_mic = false, an_want = true, an_ask_pending = true, an_direct_run = direct;
      an_turn_stored = false;
      an_sess++;
      return (void)LOG("agent: %s: %s\n", direct ? "ask" : "chat", an_ask);
    }
    LOG("agent: %s; url %s; stt %s; llm %s; tts %s; voice %s; fmt %s; key %s; mem %u B; sessions %d; Wi-Fi %s; internal %u KB free (largest %u)\n",
        an_want ? "on" : an_task_on ? "ready" : "idle", an_url, an_stt, an_llm, an_tts, an_voice, an_fmt,
        an_key[0] ? "set" : "none", (unsigned)(an_mem_txt ? strlen(an_mem_txt) : 0), an_nsess, WiFi.status() == WL_CONNECTED ? "on" : "off",
        (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
        (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
  });
}
