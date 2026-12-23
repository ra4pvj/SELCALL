/* The app (selcall.c, unchanged) on stand-ins of the system's functions, for tests/sim.py. The drawing is the firmware's code. */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include "app/userapp.h"
#include "driver/bk4819.h"
#include "driver/bk4819-regs.h"
#include "platform/jl_sdk/fmrx.h"
static uint16_t fb[LCD_HEIGHT][LCD_WIDTH];
static unsigned wx, wy, ww, wh, wpos; int bad;
void ST7735S_SetWindow(uint8_t x, uint8_t y, uint8_t w, uint8_t h) { if (!w || !h || x + w > LCD_WIDTH || y + h > LCD_HEIGHT) bad++; wx = x; wy = y; ww = w; wh = h; wpos = 0; }
void ST7735S_PushPixel(uint16_t c) { unsigned x = wx + wpos % ww, y = wy + wpos / ww; if (x < LCD_WIDTH && y < LCD_HEIGHT) fb[y][x] = c; wpos++; }
void ST7735S_End(void) {}
void ST7735S_FillRect(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint16_t c) { ST7735S_SetWindow(x, y, w, h); for (unsigned n = (unsigned)w * h; n; n--) ST7735S_PushPixel(c); }
uint16_t gAppTickMs = 10; uint32_t gAppsUptimeMs = 100000u; Vfo_t gVfo;
static double now_s; static RadioState_t state; static uint16_t bk[256] = { [0x47] = 0x6042, [0x48] = 0xB3AF };
int beeps, news, saves, txs, monitor_used, refuse; static int carrier, open_n, close_n;
const Vfo_t *APP_Vfo(void) { gVfo.freq = 43350000u; return &gVfo; }
void APP_OwnSide(void) {} void APP_Notify(void) { news++; } void RADIO_Apply(void) { state = RADIO_RX; bk[0x3F] = 0x0800; bk[0x48] = 0xB3AF; bk[0x47] &= 0xF0FF; }
void RADIO_Beep(uint16_t h, uint16_t m) { (void)h; (void)m; beeps++; }
RadioState_t RADIO_State(void) { return state; } bool RADIO_Carrier(void) { return carrier; }
/* the transmitted tone: its changes, with the time */
#define LOGN 20000
double tx_t[LOGN]; int tx_hz[LOGN]; int tx_n;
static void lg(int hz) { if (tx_n < LOGN && (!tx_n || tx_hz[tx_n - 1] != hz)) { tx_t[tx_n] = now_s; tx_hz[tx_n++] = hz; } }
static bool tones;
static void tone(void) { lg(state == RADIO_TX && tones ? (int)(bk[0x71] / 10.32444 + 0.5) : 0); }
bool RADIO_StartTx(void) { if (refuse || state == RADIO_TX) return false; state = RADIO_TX; txs++; tones = false; tone(); return true; }
void RADIO_EndTx(void) { state = RADIO_RX; bk[0x3F] = 0x0800; bk[0x58] = 0; tone(); }
const char *RADIO_TxRefusal(void) { return refuse ? "TX LOCKED HERE" : 0; }
bool RADIO_TxTone(uint8_t c, bool m) { if (state != RADIO_TX || c != 17) return false; monitor_used |= m; tones = true; bk[0x71] = 10324; tone(); return true; }
void RADIO_TxToneOff(void) { tones = false; tone(); }
uint32_t SYSTEM_Raw(void) { now_s += 20e-6; return (uint32_t)(uint64_t)(now_s * 375000.0); }
uint32_t SYSTEM_Ms(void) { return (uint32_t)(now_s * 1000.0); } uint32_t SYSTEM_TicksPerSec(void) { return 375000u; } void SYSTEM_WatchdogClear(void) {}
char *APPS_FormatMhz(char *b, uint32_t f) { return b + sprintf(b, "%u.%03u", (unsigned)(f / 100000u), (unsigned)(f % 100000u / 100u)); }
char *APPS_PutInt(char *b, int v) { return b + sprintf(b, "%d", v); }
unsigned THEME_FontGet(void) { return 0; } unsigned THEME_SysFontGet(void) { return 0; }
void EXTFLASH_Read(uint32_t a, uint8_t *b, uint32_t n) { (void)a; memset(b, 0xFF, n); }
static uint8_t kept[256]; static uint32_t kept_n;
static uint32_t ld(uint32_t k, void *b, uint32_t n) { (void)k; if (!kept_n) return 0; memcpy(b, kept, n < kept_n ? n : kept_n); return kept_n; }
static uint32_t sv(uint32_t k, const void *b, uint32_t n) { (void)k; memcpy(kept, b, n); saves++; return kept_n = n; }
static const StorageFeature_t ST = { sizeof ST, 1, ld, sv, 0 };
const void *SYS_Feature(uint16_t id, uint16_t rev) { (void)rev; return id == SYS_FEATURE_STORE ? &ST : 0; }
static uint8_t scratch[0x4000] __attribute__((aligned(8))); uint8_t *SCRATCH_Get(uint32_t *n) { *n = sizeof scratch; return scratch; }
/* the speaker: 8000 a second, 512 queued */
int16_t pcm[400000]; int pcm_n; static double q; static bool pcm_on;
bool FMRX_PcmStart(void) { pcm_on = true; q = 0; return true; } void FMRX_PcmStop(void) { pcm_on = false; }
uint32_t FMRX_PcmPut(const int16_t *x, uint32_t n) { uint32_t k = 0; while (k < n && q < 512) { if (pcm_n < 400000) pcm[pcm_n++] = x[k]; k++; q++; } return k; }
uint32_t FMRX_PcmQueued(void) { return (uint32_t)q; }
/* the wire */
static WireTap_t wtap; bool WIRE_Start(WireTap_t t) { if (wtap) return false; wtap = t; return true; } void WIRE_Stop(void) { wtap = 0; }
/* a MODEL of the chip's modem: it compares the energy of its two tones over a bit of 1200, 2400 times a second; the first 16 decisions like
 * the sync word (either way up) start a window of 2044 bytes; words of 16, the low byte first, high bit first. Not measured on a radio. */
static double hist[20]; static int hn; static uint16_t sh, flags, fifo[8]; static int fn, run, nbits, inwin; static uint16_t cur; int lost, model_inv;
static void modem(double v)          /* 24000 a second */
{
	hist[hn % 20] = v; hn++;
	if (hn % 10 || !(bk[0x58] & 1) || !(bk[0x59] & 0x1000)) return;
	double f[2] = { 1200, (bk[0x58] >> 10 & 7) == 4 ? 2400 : 1800 }, e[2];
	for (int k = 0; k < 2; k++) { double a = 0, b = 0; for (int i = 0; i < 20; i++) { double p = 2 * M_PI * f[k] * i / 24000; a += hist[(hn + i) % 20] * cos(p); b += hist[(hn + i) % 20] * sin(p); } e[k] = a * a + b * b; }
	int one = (e[1] > e[0]) ^ model_inv;
	sh = (uint16_t)(sh << 1 | one);
	if (!run) { if (sh == bk[0x5A] || sh == (uint16_t)~bk[0x5A]) { run = 1; nbits = inwin = 0; fn = 0; if (bk[0x3F] & 2) flags |= 2; } return; }
	cur |= (uint16_t)(one << (nbits ^ 7)); if (++nbits < 16) return;
	nbits = 0; if (fn < 8) fifo[fn++] = cur; else lost++; cur = 0; if (fn >= 4 && (fn & 3) == 0) flags |= 1u << 12;
	if ((inwin += 2) >= 2044) { run = 0; flags |= 1u << 13; }
}
uint16_t BK4819_TakeFlags(uint16_t m) { uint16_t f = flags & m; flags &= (uint16_t)~m; return f; }
uint16_t BK4819_ReadRegister(uint8_t r) { if (r == 0x5F) { uint16_t v = fifo[0]; if (fn) { memmove(fifo, fifo + 1, 14); fn--; } return v; } return bk[r]; }
void BK4819_WriteRegister(uint8_t r, uint16_t v) { bk[r] = v; if (r == 0x59) { if (v & 0x4000) { fn = 0; run = 0; nbits = 0; cur = 0; flags = 0; } } if (r == 0x71) tone(); }
#include APPFILE
static int full; int is_open;
void app_open(void) { bk[0x3F] = 0x0800; APP_USER.enter(); is_open = full = 1; } void app_close(void) { APP_USER.leave(); is_open = 0; }
int app_key(int k) { int r = APP_USER.key((KEY_Code_t)k); if (r == APPS_EXIT) app_close(); return r; }
/* one pass of the main loop (about ms long): x: that much sound at 24000 a second (0: none), there: a carrier */
double step(const double *x, int n, int there)
{
	double t0 = now_s; static double left; static int16_t blk[32]; static int bn;
	carrier = there;
	if (state != RADIO_TX) {
		if (state == RADIO_RX) { close_n = 0; if (there && ++open_n >= 3) { state = RADIO_RX_OPEN; bk[0x47] |= 0x100; } else if (!there) open_n = 0; }
		else if (there) close_n = 0; else if (++close_n >= 15) { state = RADIO_RX; open_n = 0; bk[0x47] &= 0xF0FF; }
	}
	for (int i = 0; i < n; i++) { modem(x[i]); if (wtap) { double v = 470 + ((bk[0x47] >> 8 & 15) ? x[i] * pow(10, -((15 - (bk[0x48] & 15)) * 2) / 20.0) : 0) + (rand() % 100 - 50) * 0.014; blk[bn++] = (int16_t)(((int)(v < 0 ? 0 : v > 1023 ? 1023 : v) - 512) * 16); if (bn == 32) { bn = 0; wtap(blk, 32); } } }
	if (is_open) { (void)APP_USER.tick(full); full = 0; }
	now_s = t0 + (n ? n / 24000.0 : now_s - t0 > 0.004 ? now_s - t0 + 0.003 : 0.010);
	left += (now_s - t0) * 1000; gAppTickMs = (uint16_t)left; left -= gAppTickMs; gAppsUptimeMs += gAppTickMs;
	if (pcm_on) { q -= (now_s - t0) * 8000; if (q < 0) q = 0; }
	return now_s - t0;
}
int tx_on(void) { return state == RADIO_TX; } int busy_tx(void) { return s_tx; }
int speaker_on(void) { return state == RADIO_RX_OPEN && (bk[0x47] >> 8 & 15) == 1 && (bk[0x48] & 15) > 0; }
const char *said(void) { return s_say; } int have(void) { return s_have ? s_other ? 2 : 1 : 0; } unsigned from(void) { return s_heard.from; } unsigned to(void) { return s_heard.to; }
const char *text(void) { return s_heard.text; } int ringing(void) { return s_ring_end != 0; } int seen(void) { return s_seen; }
unsigned me(void) { return K.me; } unsigned dest(void) { return K.to; }
void cfg(unsigned id, unsigned t, int rx, int out, int pre, int six, int always) { K.me = id; K.to = t; K.out = (uint8_t)out; K.pre = (uint8_t)pre; K.six = (uint8_t)six; K.always = (uint8_t)always; rx_stop(); K.rx = (uint8_t)rx; rx_start(); s_have = false; s_ring_end = s_answer_at = 0; s_row = 2; s_redraw = true; }
void set(int w, int v) { if (w == 0) refuse = v; else if (w == 1) model_inv = v; else if (w == 2) { pcm_n = tx_n = 0; } }
int dbg(int w) { int v[] = { (int)s_syncs, (int)s_words, s_level, s_lock, s_run, s_sync }; return v[w]; }
int get(int w) { int v[] = { beeps, news, saves, txs, monitor_used, bad, lost, is_open, pcm_n, tx_n }; return v[w]; }
void take_pcm(int16_t *o) { memcpy(o, pcm, (size_t)pcm_n * 2); } void take_tx(double *t, int *h) { memcpy(t, tx_t, (size_t)tx_n * 8); memcpy(h, tx_hz, (size_t)tx_n * 4); }
void shot(uint8_t *o) { for (int i = 0; i < 128 * 128; i++) { uint16_t c = fb[i / 128][i % 128]; *o++ = c >> 11 << 3; *o++ = (c >> 5 & 63) << 2; *o++ = (c & 31) << 3; } }
