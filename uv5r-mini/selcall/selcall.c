// SELCALL: CODAN selective calling (CCIR 493-4) for the Baofeng UV-5R Mini with the Open UV-5R Mini firmware. (c) 2026 RA4PVJ
// The frame is the one of github.com/ra4pvj/SELCALL, taken from a recording of a CODAN call: 100 baud, 1700 Hz = 0, 1870 Hz = 1.
//   DX: 125 x 6                  120 A.. 100 S.. 117 117 117      a symbol: 7 bits, the low one first, then how many of them
//   RX: 109 108 107 106 105 104  120 120 120 A.. 100 S.. 117      are 0, the high bit first (3 bits). RX comes 5 symbols later
// Sent on the air (FM), or out of the speaker for the microphone of an HF transceiver.
// Received through the radio chip's own data modem, used as a plain 2400-a-second slicer (experimental), or through the
// receive-audio wire (docs/RX-WIRE.md). The built-in microphone can't be a source: the processor gets only its loudness.
#include "app/userapp.h"
#include "app/scratch.h"
#include "driver/bk4819.h"
#include "driver/bk4819-regs.h"
#include "platform/jl_sdk/fmrx.h"

#define APP_VERSION "2.1"
#define APP_AUTHOR "@ra4pvj"
#define APP_WARN "Not yet tried on a radio. It transmits: when you call, and by itself to answer a call to your ID (ANSWER in SETUP). First tries into a dummy load."

#define F0 1700u
#define F1 1870u
#define NONE 0xFFu
#define EOS_RQ 117u
#define IS_EOS(v) ((v) == 117u || (v) == 122u || (v) == 127u)

/* ------------------------------------------------------------------------------------------------ settings */
#define KEEP_KEY 0x53434C32u             /* "SCL2" */
enum { RX_CHIP_A, RX_CHIP_B, RX_WIRE };
enum { ON_AIR, ON_SPEAKER };
typedef struct { uint32_t me, to; uint8_t six, pre, out, answer, always, rx, rev, pad; } Keep_t;   /* rev 0: kept by 2.0 */
static Keep_t K;
static const StorageFeature_t *s_store;
static bool     s_dirty;
static uint32_t s_saved;

static const uint8_t PRE[4] = { 2, 4, 6, 10 };       /* seconds of dots */

/* ------------------------------------------------------------------------------------------------ the frame */
static unsigned word_of(unsigned v)      /* a symbol's 10 bits, the first one sent lowest */
{
	unsigned z = 7;

	for (unsigned i = 0; i < 7u; i++)
		z -= v >> i & 1u;
	return v | (z >> 2 & 1u) << 7 | (z >> 1 & 1u) << 8 | (z & 1u) << 9;
}
static unsigned sym_of(unsigned w) { return word_of(w & 127u) == w ? w & 127u : NONE; }

static uint8_t s_frame[44], s_nsym;
static uint32_t s_dots;

static void build(uint32_t to, uint32_t from, unsigned pairs, unsigned pre_s)
{
	uint8_t L[24];
	unsigned n = 0;
	static const uint32_t P[3] = { 1, 100, 10000 };

	L[n++] = 120;
	for (unsigned i = pairs; i--; )
		L[n++] = (uint8_t)(to / P[i] % 100u);
	L[n++] = 100;
	for (unsigned i = pairs; i--; )
		L[n++] = (uint8_t)(from / P[i] % 100u);
	L[n++] = EOS_RQ;
	s_nsym = 0;
	for (unsigned i = 0; i < n + 8u; i++) {
		s_frame[s_nsym++] = i < 6u ? 125u : i - 6u < n ? L[i - 6u] : EOS_RQ;                      /* DX */
		s_frame[s_nsym++] = i < 6u ? (uint8_t)(109u - i) : i < 8u ? 120u : L[i - 8u];             /* RX */
	}
	s_dots = pre_s * 100u;
}
static uint32_t bits_all(void) { return s_dots + s_nsym * 10u; }
static bool bit_at(uint32_t i)
{
	if (i < s_dots)
		return !(i & 1u);
	i -= s_dots;
	return word_of(s_frame[i / 10u]) >> (i % 10u) & 1u;
}

/* ------------------------------------------------------------------------------------------------ the decoder */
/* It gets one decision (the tone over a bit's length) every 1/8 bit: eight bit clocks side by side, both polarities. */
#define PHASES 8u
#define LONG   2048u                     /* bits kept for each clock */
#define ITEMS  92u
typedef struct {
	uint8_t bits[PHASES][LONG / 8u];
	uint8_t sym[2][PHASES][256];         /* the symbol starting at each bit; [1]: the tones the other way round */
	int16_t wire[1024];                  /* 8000 a second */
	uint8_t val[ITEMS], bad[ITEMS];
} Room_t;
static Room_t *R;
static uint32_t s_nb;                    /* decisions so far */
static bool     s_lock;
static uint8_t  s_best, s_pol, s_seen;   /* the phasing found: how many symbols of it; the best of the last seconds */
static uint32_t s_first, s_last, s_anchor, s_next_try, s_seen_at;

typedef struct { uint32_t to, from; uint8_t eos, pairs; char text[43]; } Call_t;
static Call_t C;                         /* the call just read */

static bool raw_bit(unsigned p, uint32_t j) { return R->bits[p][(j & (LONG - 1u)) >> 3] >> (j & 7u) & 1u; }

/* the symbol `off` bits after the anchor (0xFF: no symbol) */
static unsigned at(int off)
{
	unsigned p = s_anchor & 7u, w = 0;
	uint32_t j = (s_anchor >> 3) + (uint32_t)off;

	for (unsigned i = 0; i < 10u; i++)
		w |= (unsigned)raw_bit(p, j + i) << i;
	return sym_of(s_pol ? w ^ 1023u : w);
}

/* the symbols heard so far as a call; 1: a whole one, 0: not yet, -1: none */
static int parse(unsigned n, bool over)
{
	const uint8_t *v = R->val;
	unsigned i = 0, a0, a, s0, t0, j, k, x;
	bool clean = true;

	while (i < n && i < 3u && v[i] == NONE)
		i++;
	if (i >= n)
		return over ? -1 : 0;
	if (v[i] == NONE || v[i] < 100u || IS_EOS(v[i]))
		return -1;
	x = v[i];
	k = i;                               /* the format */
	while (i < n && v[i] == v[k])
		i++;
	a0 = i;
	while (i < n && v[i] < 100u && i - a0 < 5u)
		i++;
	a = i - a0;
	if (i >= n)
		return over ? -1 : 0;
	if (!a || a > 4u || v[i] < 100u || v[i] == NONE)
		return -1;
	s0 = i + 1u;
	t0 = s0 + a;
	if (t0 >= n)
		return over ? -1 : 0;
	for (j = s0; j < t0; j++)
		if (v[j] >= 100u)
			return -1;
	for (j = a0; j < t0; j++)
		x ^= v[j];
	for (j = t0; j < n && j < t0 + 65u; j++) {
		unsigned nxt = j + 1u < n ? v[j + 1u] : NONE;

		if (IS_EOS(v[j]) && (j + 1u < n || over)) {
			for (k = 0; k <= j; k++)
				if (R->bad[k])
					clean = false;
			if (nxt == (x ^ v[j]) || (clean && (nxt == NONE || nxt == v[j]))) {
				C.to = C.from = 0;
				for (k = 0; k < a; k++) {
					C.to = C.to * 100u + v[a0 + k];
					C.from = C.from * 100u + v[s0 + k];
				}
				C.pairs = (uint8_t)a;
				C.eos = v[j];
				for (k = 0; k < sizeof C.text - 1u && t0 + k < j; k++) {
					char c = (char)v[t0 + k];
					C.text[k] = c >= 'a' && c <= 'z' ? (char)(c - 32) : c >= 32 && c < 96 ? c : '?';
				}
				C.text[k] = 0;
				return 1;
			}
		}
		x ^= v[j];
		if (v[j] == NONE)
			clean = false;
	}
	return over || j >= t0 + 65u ? -1 : 0;
}

/* locked: what there is of the frame, DX at +10 + 20 k and its RX copy at +60 + 20 k */
static int try_frame(void)
{
	uint32_t bits = (s_nb - s_anchor) >> 3;       /* whole bits since the anchor */
	unsigned n = 0;
	bool over = false;

	for (int k = -2; n < ITEMS; k++) {
		unsigned d, r;

		if (bits < (uint32_t)(60 + 20 * k + 10))
			break;
		d = at(10 + 20 * k);
		r = at(60 + 20 * k);
		if (d == 125u)
			d = NONE;
		if (r >= 104u && r <= 111u)
			r = NONE;
		R->val[n] = (uint8_t)(d == NONE ? r : d);
		R->bad[n] = d != NONE && r != NONE && d != r;
		n++;
		if (k > 6 && R->val[n - 1u] == NONE && R->val[n - 2u] == NONE && R->val[n - 3u] == NONE) {
			over = true;
			break;
		}
	}
	return parse(n, over || n >= ITEMS);
}

/* one decision; true: a call is in C */
static bool decide(bool one)
{
	unsigned p = s_nb & 7u;
	uint32_t j = s_nb >> 3;
	uint8_t *b = &R->bits[p][(j & (LONG - 1u)) >> 3];
	int r;

	*b = (uint8_t)((*b & ~(1u << (j & 7u))) | (unsigned)one << (j & 7u));
	if (j >= 10u) {
		uint32_t q = j - 9u;
		unsigned w = 0;

		for (unsigned i = 0; i < 10u; i++)
			w |= (unsigned)raw_bit(p, q + i) << i;
		R->sym[0][p][q & 255u] = (uint8_t)sym_of(w);
		R->sym[1][p][q & 255u] = (uint8_t)sym_of(w ^ 1023u);
		for (unsigned pol = 0; pol < 2u && j > 170u; pol++) {
			const uint8_t *s = R->sym[pol][p];
			unsigned sc = 0;

			for (unsigned i = 0; i < 8u; i++)
				sc += (s[(q - 20u * i) & 255u] == 104u + i) + (s[(q - 10u - 20u * i) & 255u] == 125u);
			if (sc >= s_seen && sc >= 3u) {
				s_seen = (uint8_t)sc;
				s_seen_at = s_nb;
			}
			if (s_lock || sc < 7u)
				continue;
			if (sc > s_best) {
				s_best = (uint8_t)sc;
				s_pol = (uint8_t)pol;
				s_first = s_last = q * 8u + p;
			} else if (sc == s_best && pol == s_pol)
				s_last = q * 8u + p;
		}
	}
	s_nb++;
	if (s_seen && s_nb - s_seen_at > 8u * 160u)
		s_seen = 0;
	if (!s_lock && s_best && s_nb - (s_last + 72u) > 14u) {      /* the middle of the clocks that saw it best */
		s_lock = true;
		s_anchor = s_first + (s_last - s_first) / 2u;
		s_next_try = s_nb;
	}
	if (s_lock && s_nb >= s_next_try) {
		s_next_try = s_nb + 80u;
		if ((r = try_frame()) != 0) {
			s_lock = false;
			s_best = s_seen = 0;
			return r > 0;
		}
	}
	return false;
}

static void decoder_reset(void)
{
	memset(R, 0, sizeof *R);
	memset(R->sym, 0xFF, sizeof R->sym);
	s_nb = 0;
	s_lock = false;
	s_best = s_seen = 0;
}

/* ------------------------------------------------------------------------------------------------ source: the wire */
static const int8_t SINE[64] = { 0, 12, 25, 37, 49, 60, 71, 81, 90, 98, 106, 112, 117, 122, 125, 126, 127, 126, 125, 122, 117, 112, 106,
	98, 90, 81, 71, 60, 49, 37, 25, 12, 0, -12, -25, -37, -49, -60, -71, -81, -90, -98, -106, -112, -117, -122, -125, -126, -127, -126,
	-125, -122, -117, -112, -106, -98, -90, -81, -71, -60, -49, -37, -25, -12 };
#define STEP(hz) ((uint32_t)((uint64_t)(hz) * 4294967296ull / 8000u))
static int sine(uint32_t ph)             /* +-127 * 256, between the table's values */
{
	unsigned i = ph >> 26, f = ph >> 18 & 255u;
	int a = SINE[i], z = SINE[(i + 1u) & 63u];

	return a * 256 + (z - a) * (int)f;
}

static volatile uint16_t s_win;          /* samples put in so far */
static uint16_t s_wout;
static int32_t  s_wsum, s_dc;
static uint8_t  s_wn;
static void tap(const int16_t *x, uint32_t n)    /* in the interrupt: 24000 -> 8000 a second */
{
	uint16_t w = s_win;

	while (n--) {
		s_wsum += *x++;
		if (++s_wn == 3u) {
			R->wire[w++ & 1023u] = (int16_t)(s_wsum / 3);
			s_wsum = 0;
			s_wn = 0;
		}
	}
	s_win = w;
}

static uint32_t s_ph0, s_ph1;
static int32_t  s_acc[4], s_blk[4][8], s_sum[4];
static uint8_t  s_k, s_b;
static uint8_t  s_level;                 /* for the screen: how far the two tones are apart, 0 to 10 */

static int      s_lo, s_hi;              /* the wire's swing over a quarter of a second */
static uint16_t s_swn, s_swing;

static bool wire_sample(int v)
{
	int32_t a[4], e0, e1;
	uint32_t top = 0;
	unsigned sh = 0;

	if (!s_swn || v < s_lo)
		s_lo = v;
	if (!s_swn || v > s_hi)
		s_hi = v;
	if (++s_swn >= 2000u) {
		s_swing = (uint16_t)((s_hi - s_lo) / 16);
		s_swn = 0;
	}
	s_dc += (v * 256 - s_dc) / 256;
	v -= s_dc / 256;
	s_acc[0] += v * (sine(s_ph0) >> 8);
	s_acc[1] += v * (sine(s_ph0 + 0x40000000u) >> 8);
	s_acc[2] += v * (sine(s_ph1) >> 8);
	s_acc[3] += v * (sine(s_ph1 + 0x40000000u) >> 8);
	s_ph0 += STEP(F0);
	s_ph1 += STEP(F1);
	if (++s_k < 10u)
		return false;
	s_k = 0;
	for (unsigned i = 0; i < 4u; i++) {
		s_sum[i] += s_acc[i] - s_blk[i][s_b];
		s_blk[i][s_b] = s_acc[i];
		s_acc[i] = 0;
	}
	s_b = (uint8_t)((s_b + 1u) & 7u);
	for (unsigned i = 0; i < 4u; i++) {  /* to 14 bits: a weak sound is read as exactly as a loud one */
		uint32_t m = (uint32_t)(s_sum[i] < 0 ? -s_sum[i] : s_sum[i]);
		if (m > top)
			top = m;
	}
	while (top >> sh > 16383u)
		sh++;
	for (unsigned i = 0; i < 4u; i++)
		a[i] = s_sum[i] >> sh;
	e0 = a[0] * a[0] + a[1] * a[1];
	e1 = a[2] * a[2] + a[3] * a[3];
	top = (uint32_t)(e0 > e1 ? e0 : e1);
	if (!(s_nb & 7u))
		s_level = (uint8_t)((s_level * 7u + (top > 16u ? (uint32_t)(e0 > e1 ? e0 - e1 : e1 - e0) / (top / 10u + 1u) : 0u) + 4u) / 8u);
	return decide(e1 > e0);
}

/* ------------------------------------------------------------------------------------------------ source: the chip's modem */
/* Its receiver decides between two tones of its own, 1200 and 2400 Hz, 2400 times a second. How often it says "high" in a bit's
 * length still tells 1700 from 1870 Hz; the middle is found from the last 20 bits. The modem gives nothing before its sync word:
 * CHIP A waits for it as if the tones were 1200 and 1800 Hz (both of ours are "high" then: sixteen ones at once) and changes to 2400
 * when it runs; CHIP B is on 2400 from the start and tries several sync words. */
#define R58(ours) (uint16_t)(1u << 13 | ((ours) ? 4u << 10 | 3u << 1 : 7u << 10 | 1u << 1) | 3u << 8 | 3u << 6 | 1u)
#define SPB 24u
static const uint16_t SYNC[4] = { 0xFFFFu, 0xFFFCu, 0xAAAAu, 0xFF00u };       /* what starts the modem: anything steady will do */
static uint8_t  s_sync, s_ones[8], s_hist[160], s_cnt, s_cn, s_total;
static bool     s_run;
static uint32_t s_armed, s_syncs, s_words;

static void chip_arm(void)
{
	uint16_t w = K.rx == RX_CHIP_B ? SYNC[s_sync] : 0xFFFFu;

	BK4819_WriteRegister(0x70, 0x80E0);
	BK4819_WriteRegister(0x72, 24778);                                /* 2400 a second */
	BK4819_WriteRegister(0x58, R58(K.rx == RX_CHIP_B));
	BK4819_WriteRegister(0x5A, w);
	BK4819_WriteRegister(0x5B, w);
	BK4819_WriteRegister(0x5C, 0xAA30);
	BK4819_WriteRegister(0x5D, 0xFFE0);                               /* the longest window: 6.8 s */
	BK4819_WriteRegister(0x5E, (uint16_t)(64u << 3 | 4u));
	BK4819_WriteRegister(0x59, 0x4000);
	BK4819_WriteRegister(0x59, 0x1000);
	BK4819_WriteRegister(0x3F, (uint16_t)(BK4819_ReadRegister(0x3F) | BK4819_INT_FSK_RX));
	(void)BK4819_TakeFlags(BK4819_INT_FSK_RX);
	s_run = false;
	s_armed = SYSTEM_Ms();
}

static bool chip_bit(unsigned one)
{
	unsigned lo = 255, hi = 0, i;

	s_cnt = (uint8_t)(s_cnt + one);
	if (++s_cn < SPB / 8u)
		return false;
	i = s_nb & 7u;
	s_total = (uint8_t)(s_total + s_cnt - s_ones[i]);
	s_ones[i] = s_cnt;
	s_cnt = s_cn = 0;
	s_hist[s_nb % 160u] = s_total;
	for (i = 0; i < 160u; i++) {
		if (s_hist[i] < lo)
			lo = s_hist[i];
		if (s_hist[i] > hi)
			hi = s_hist[i];
	}
	if (!(s_nb & 7u))
		s_level = (uint8_t)((s_level * 7u + (hi - lo) * 10u / SPB + 4u) / 8u);
	return decide(s_total * 2u > lo + hi);
}

static bool chip_tick(void)
{
	uint32_t now = SYSTEM_Ms();
	bool got = false;
	uint16_t f;

	if ((BK4819_ReadRegister(0x3F) & BK4819_INT_FSK_RX) != BK4819_INT_FSK_RX || !(BK4819_ReadRegister(0x58) & 1u)) {
		chip_arm();                                                   /* the radio set the chip again */
		return false;
	}
	f = BK4819_TakeFlags(BK4819_INT_FSK_RX);
	if (f & BK4819_INT_FSK_SYNC) {
		if (!s_run)
			BK4819_WriteRegister(0x58, R58(true));
		s_run = true;
		s_syncs++;
		s_armed = now;
	}
	if (f & BK4819_INT_FSK_FULL) {
		for (unsigned i = 0; i < 4u; i++) {
			uint16_t w = BK4819_ReadRegister(0x5F);
			s_words++;
			for (unsigned k = 0; k < 16u; k++)                        /* the low byte first, its high bit first */
				got |= chip_bit(w >> (k ^ 7u) & 1u);
		}
	}
	if ((f & BK4819_INT_FSK_RX_DONE) || (s_run && now - s_armed > 7200u))
		chip_arm();
	else if (s_run && now - s_armed > 3000u && !s_lock && !s_best && !s_seen)
		chip_arm();                                                   /* a new window before a call needs it */
	else if (!s_run && now - s_armed > 700u) {
		s_sync = (uint8_t)((s_sync + 1u) & 3u);
		chip_arm();
	}
	return got;
}

/* ------------------------------------------------------------------------------------------------ receiving */
static bool s_rx_on;
static void rx_stop(void)
{
	if (!s_rx_on)
		return;
	s_rx_on = false;
	if (K.rx == RX_WIRE)
		WIRE_Stop();
	else {
		BK4819_WriteRegister(0x59, 0x4000);
		BK4819_WriteRegister(0x58, 0);
		BK4819_WriteRegister(0x70, 0);
		BK4819_WriteRegister(0x3F, (uint16_t)(BK4819_ReadRegister(0x3F) & ~BK4819_INT_FSK_RX));
	}
}
static void rx_start(void)
{
	rx_stop();
	decoder_reset();
	s_level = 0;
	s_total = s_cnt = s_cn = s_k = s_b = s_wn = 0;
	memset(s_ones, 0, sizeof s_ones);
	memset(s_hist, 0, sizeof s_hist);
	memset(s_acc, 0, sizeof s_acc);
	memset(s_sum, 0, sizeof s_sum);
	memset(s_blk, 0, sizeof s_blk);
	s_win = s_wout = s_swn = s_swing = 0;
	s_wsum = s_dc = 0;
	if (K.rx == RX_WIRE)
		s_rx_on = WIRE_Start(tap);
	else {
		s_rx_on = true;
		chip_arm();
	}
}

/* ------------------------------------------------------------------------------------------------ the state of the app */
enum { IDLE, TX_CALL, TX_ANSWER };
static uint8_t  s_tx, s_out;             /* what is sent, and where */
static uint32_t s_bit, s_t0, s_ph, s_until;
static uint32_t s_answer_at, s_quiet, s_ring_end, s_ring_next, s_talk_end, s_draw_at, s_meter_at;
static uint8_t  s_note;
static bool     s_redraw, s_have;
static Call_t   s_heard;                 /* the last call to this radio; s_other: to somebody else */
static uint32_t s_heard_at;
static bool     s_other;
static const char *s_say;
static uint16_t s_say_color;

enum { V_MAIN, V_ID, V_TO, V_SETUP };
static uint8_t  s_view, s_row, s_digit;  /* main: 0 MY ID, 1 CALL, 2 TX, 3 SETUP */
static uint32_t s_num;

static void say(const char *t, uint16_t color)
{
	s_say = t;
	s_say_color = color;
	s_redraw = true;
}

/* ------------------------------------------------------------------------------------------------ sending */
static uint16_t tone_word(unsigned hz) { return (uint16_t)((hz * 1032444u + 50000u) / 100000u); }
static void air_tone(unsigned hz) { BK4819_WriteRegister(BK4819_REG_71, hz ? tone_word(hz) : 0); }

static void tx_end(void)
{
	if (s_tx == IDLE)
		return;
	s_tx = IDLE;
	if (s_out == ON_AIR) {
		RADIO_TxToneOff();
		RADIO_EndTx();
	} else
		FMRX_PcmStop();
	rx_start();
	s_talk_end = gAppsUptimeMs + 30000u; /* the answer is to be heard */
	s_quiet = gAppsUptimeMs;
	s_redraw = true;
}

static bool tx_start(uint8_t what)
{
	const char *why;

	s_out = what == TX_ANSWER ? ON_AIR : K.out;
	if (s_out == ON_AIR) {
		APP_OwnSide();
		if (RADIO_State() != RADIO_RX || RADIO_Carrier()) {
			say("CHANNEL BUSY", COLOR_WARN);
			return false;
		}
		rx_stop();
		if (!RADIO_StartTx()) {
			why = RADIO_TxRefusal();
			say(why ? why : "TX REFUSED", COLOR_WARN);
			rx_start();
			return false;
		}
		/* no microphone; the next RADIO_StartTx sets its gain again. No local sound: on some radios it takes the tone off the air */
		BK4819_WriteRegister(BK4819_REG_7D, (uint16_t)(BK4819_ReadRegister(BK4819_REG_7D) & ~0x1Fu));
		(void)RADIO_TxTone(17, false);
		air_tone(what == TX_CALL ? F1 : 1000u);
		BK4819_WriteRegister(BK4819_REG_72, 0);
	} else {
		rx_stop();
		if (!FMRX_PcmStart()) {
			say("SPEAKER IN USE", COLOR_WARN);
			rx_start();
			return false;
		}
	}
	s_tx = what;
	s_bit = 0;
	s_ph = 0;
	s_until = gAppsUptimeMs;
	s_t0 = SYSTEM_Raw();
	return true;
}

static void tx_tick(void)
{
	uint32_t tps, all = bits_all();

	if (s_tx == IDLE)
		return;
	if (s_out == ON_AIR && RADIO_State() != RADIO_TX) {
		s_tx = IDLE;
		rx_start();
		say("TX ENDED", COLOR_WARN);
		return;
	}
	if (s_tx == TX_ANSWER) {             /* the called station's tones: 1000 and 1300 Hz by turns for 2.5 s */
		uint32_t t = gAppsUptimeMs - s_until;

		if (t >= 2500u) {
			tx_end();
			say("ANSWERED", COLOR_INFO);
		} else
			air_tone(t / 80u & 1u ? 1300u : 1000u);
		return;
	}
	if (s_out == ON_SPEAKER) {           /* s_bit: samples here, 80 a bit */
		int16_t x[64];
		unsigned n, k;

		while (s_bit < all * 80u && FMRX_PcmQueued() <= 448u) {
			for (n = 0; n < 64u && s_bit < all * 80u; n++, s_bit++) {
				x[n] = (int16_t)(sine(s_ph) / 2);
				s_ph += bit_at(s_bit / 80u) ? STEP(F1) : STEP(F0);
			}
			k = FMRX_PcmPut(x, n);
			if (k < n)
				break;
		}
		if (s_bit >= all * 80u && !FMRX_PcmQueued()) {
			tx_end();
			say("CALL SENT", COLOR_INFO);
		}
		return;
	}
	/* on the air: a tenth of a second at a time, each bit to the timer, then back to the radio's loop within the last bit */
	tps = SYSTEM_TicksPerSec();
	for (unsigned n = 0; n < 10u; n++) {
		uint32_t due = s_bit / 100u * tps + s_bit % 100u * tps / 100u;

		while (SYSTEM_Raw() - s_t0 < due)
			;
		SYSTEM_WatchdogClear();
		if (s_bit >= all) {
			tx_end();
			say("CALL SENT", COLOR_INFO);
			return;
		}
		air_tone(bit_at(s_bit++) ? F1 : F0);
	}
}

/* ------------------------------------------------------------------------------------------------ a call came */
static void called(void)
{
	uint32_t now = gAppsUptimeMs;
	bool mine = K.me && C.to == K.me;

	if (s_have && s_heard.to == C.to && s_heard.from == C.from && now - s_heard_at < 8000u)
		return;                          /* the same one again */
	if (!mine && s_have && !s_other)
		return;                          /* a call to this radio stays on the screen */
	s_heard = C;
	s_heard_at = now;
	s_other = !mine;
	s_have = true;
	s_redraw = true;
	if (!mine)
		return;
	say("YOU ARE CALLED", COLOR_RX);
	s_ring_end = now + 20000u;
	s_ring_next = now;
	s_note = 0;
	s_talk_end = now + 30000u;
	s_quiet = now;
	s_answer_at = K.answer && C.eos != 122u ? now : 0;
	APP_Notify();
}

static void rx_tick(void)
{
	if (s_tx != IDLE || !s_rx_on || RADIO_State() == RADIO_TX)
		return;
	if (K.rx == RX_WIRE) {
		for (unsigned n = 0; s_wout != s_win && n < 400u; n++)
			if (wire_sample(R->wire[s_wout++ & 1023u]))
				called();
	} else if (chip_tick())
		called();
}

static void after_tick(uint32_t now)
{
	if (RADIO_Carrier() || RADIO_State() != RADIO_RX)
		s_quiet = now;
	if (s_tx != IDLE)
		return;
	if (s_answer_at) {
		if (now - s_answer_at > 8000u)
			s_answer_at = 0;
		else if (now - s_quiet >= 1000u) {
			s_answer_at = 0;
			(void)tx_start(TX_ANSWER);
		}
		return;
	}
	if (!s_ring_end)
		return;
	if ((int32_t)(now - s_ring_end) >= 0) {
		s_ring_end = 0;
		s_redraw = true;
	} else if ((int32_t)(now - s_ring_next) >= 0 && now - s_quiet >= 300u) {
		RADIO_Beep(s_note & 1u ? 1300 : 1000, 80);
		s_note++;
		s_ring_next = now + (s_note % 10u ? 90u : 1000u);
	}
}

/* The wire hears the radio chip's audio output, so that is never muted (2.0 did, and heard nothing). REG_47 turns the output on, REG_48's
 * low 4 bits are its gain. Silent until called: the gain at 0, hardly heard, and the wire still decodes (as the P25 app does it).
 * Squelch closed: the radio has its amplifier off and mutes the chip too; the chip on again, for calls too weak for the squelch. */
static void speaker(uint32_t now)
{
	uint16_t r, want = 15;
	RadioState_t st = RADIO_State();

	if (st == RADIO_TX) {
		if (s_tx == IDLE)
			s_talk_end = now + 30000u;   /* PTT */
		return;
	}
	if (st == RADIO_RX_OPEN) {
		if ((int32_t)(s_talk_end - now) > 0)
			s_talk_end = now + 30000u;
		if (!K.always && (int32_t)(now - s_talk_end) >= 0)
			want = 0;
	} else if (K.rx == RX_WIRE) {
		r = BK4819_ReadRegister(BK4819_REG_47);
		if (s_ring_end || s_tx != IDLE) {    /* the bell, without the noise */
			if (r >> 8 & 15u)
				BK4819_WriteRegister(BK4819_REG_47, (uint16_t)(r & ~0x0F00u));
		} else if (!(r >> 8 & 15u))
			BK4819_WriteRegister(BK4819_REG_47, (uint16_t)(r | (gVfo.mod == MOD_USB ? BK4819_AF_BB2 : BK4819_AF_FM) << 8));
		want = 6;                        /* a key's beep turns the amplifier on */
	}
	r = BK4819_ReadRegister(BK4819_REG_48);
	if ((r & 15u) != want)
		BK4819_WriteRegister(BK4819_REG_48, (uint16_t)((r & ~15u) | want));
}

/* ------------------------------------------------------------------------------------------------ keys */
/* As a rotary encoder: UP and DOWN turn, MENU presses. The digits can also be typed. */
static unsigned digits(void) { return K.six ? 6u : 4u; }
static uint32_t place(unsigned i)
{
	uint32_t p = 1;

	while (++i < digits())
		p *= 10u;
	return p;
}

static void save(void)
{
	if (s_dirty && s_store && s_store->save(KEEP_KEY, &K, sizeof K))
		s_dirty = false;
}

static void edit(uint8_t view)
{
	s_view = view;
	s_num = view == V_ID ? K.me : K.to;
	s_digit = 0;
}

static void key_edit(KEY_Code_t k)
{
	int d = KEY_Digit(k);
	uint32_t p = place(s_digit);
	unsigned now = s_num / p % 10u;

	if (k == KEY_ACT_UP)
		d = (int)(now + 1u) % 10;
	else if (k == KEY_ACT_DOWN)
		d = (int)(now + 9u) % 10;
	if (d >= 0)
		s_num = s_num - now * p + (uint32_t)d * p;
	if (k == KEY_ACT_EXIT)
		s_view = V_MAIN;
	else if (k == KEY_STAR)
		s_digit = (uint8_t)(s_digit ? s_digit - 1u : 0u);
	else if (k == KEY_ACT_MENU || (d >= 0 && k != KEY_ACT_UP && k != KEY_ACT_DOWN)) {
		if (++s_digit < digits())
			return;
		if (s_view == V_ID)
			K.me = s_num;
		else
			K.to = s_num;
		s_dirty = true;
		s_row = s_view == V_ID ? 1 : 2;  /* the next thing to do */
		s_view = V_MAIN;
	}
}

#define SETS 6
static void key_setup(KEY_Code_t k)
{
	if (k == KEY_ACT_EXIT || (k == KEY_ACT_MENU && s_row == SETS)) {
		s_view = V_MAIN;
		s_row = 2;
	} else if (k == KEY_ACT_UP)
		s_row = (uint8_t)(s_row ? s_row - 1u : SETS);
	else if (k == KEY_ACT_DOWN)
		s_row = (uint8_t)(s_row < SETS ? s_row + 1u : 0u);
	else if (k == KEY_ACT_MENU) {
		s_dirty = true;
		switch (s_row) {
		case 0: K.out ^= 1u; break;
		case 1: K.pre = (uint8_t)((K.pre + 1u) & 3u); break;
		case 2:
			rx_stop();
			K.rx = (uint8_t)((K.rx + 1u) % 3u);
			rx_start();
			break;
		case 3: K.answer ^= 1u; break;
		case 4: K.always ^= 1u; break;
		default:
			K.six ^= 1u;
			K.me %= K.six ? 1000000u : 10000u;
			K.to %= K.six ? 1000000u : 10000u;
			break;
		}
	}
}

static AppsResult_t key(KEY_Code_t k)
{
	s_redraw = true;
	if (s_tx != IDLE) {
		if (k == KEY_ACT_EXIT || k == KEY_ACT_MENU) {
			tx_end();
			say("STOPPED", COLOR_WARN);
		}
		return APPS_STAY;
	}
	if (RADIO_State() == RADIO_TX)       /* PTT: the digits are its DTMF */
		return APPS_STAY;
	if (s_ring_end) {                    /* any key: heard it; the caller is the one to call back */
		s_ring_end = 0;
		s_answer_at = 0;
		if (s_heard.pairs == digits() / 2u) {
			K.to = s_heard.from;
			s_dirty = true;
		}
		s_view = V_MAIN;
		s_row = 2;
		say("", COLOR_DIM);
		return APPS_STAY;
	}
	if (s_view == V_SETUP)
		key_setup(k);
	else if (s_view != V_MAIN)
		key_edit(k);
	else if (k == KEY_ACT_EXIT)
		return APPS_EXIT;
	else if (k == KEY_ACT_UP)
		s_row = (uint8_t)((s_row + 3u) & 3u);
	else if (k == KEY_ACT_DOWN)
		s_row = (uint8_t)((s_row + 1u) & 3u);
	else if (KEY_Digit(k) >= 0) {
		edit(s_row ? V_TO : V_ID);
		key_edit(k);
	} else if (k == KEY_ACT_MENU) {
		if (s_row == 3) {
			s_view = V_SETUP;
			s_row = 0;
		} else if (s_row != 2)
			edit(s_row ? V_TO : V_ID);
		else if (!K.me)
			say("SET YOUR ID FIRST", COLOR_WARN);
		else {
			build(K.to, K.me, digits() / 2u, PRE[K.pre]);
			say(K.out ? "CALLING: SPEAKER" : "CALLING", COLOR_TX);
			s_have = s_have && !s_other;
			(void)tx_start(TX_CALL);
		}
	}
	return APPS_STAY;
}

/* ------------------------------------------------------------------------------------------------ the screen */
static char *num(char *o, uint32_t v, unsigned n)
{
	o[n] = 0;
	for (unsigned i = n; i--; v /= 10u)
		o[i] = (char)('0' + v % 10u);
	return o + n;
}
static void pad(char *b, unsigned n)
{
	unsigned i = 0;

	while (b[i])
		i++;
	while (i < n)
		b[i++] = ' ';
	b[i] = 0;
}

static void id_line(int y, const char *label, uint32_t v, bool on, uint8_t view)
{
	char b[12];
	bool ed = s_view == view;

	UI_PrintString(on ? ">" : " ", 2, (uint8_t)(y + 4), COLOR_WARN, COLOR_BG, 1);
	UI_PrintString(label, 10, (uint8_t)(y + 4), on ? COLOR_TEXT : COLOR_DIM, COLOR_BG, 1);
	num(b, ed ? s_num : v, digits());
	pad(b, 6);
	UI_PrintString(b, 48, (uint8_t)y, ed ? COLOR_WARN : view == V_TO ? COLOR_ACCENT : COLOR_INFO, COLOR_BG, 2);
	ST7735S_FillRect(48, (uint8_t)(y + 16), 72, 2, COLOR_BG);
	if (ed)
		ST7735S_FillRect((uint8_t)(48u + 12u * s_digit), (uint8_t)(y + 16), 10, 2, COLOR_WARN);
}

static void draw_setup(void)
{
	static const char *const RX[3] = { "CHIP A", "CHIP B", "WIRE" };
	char b[24], *o;

	for (int i = 0; i <= SETS; i++) {
		o = Put(b, i == s_row ? "> " : "  ");
		switch (i) {
		case 0: Put(Put(o, "SEND TO  "), K.out ? "SPEAKER" : "AIR"); break;
		case 1: Put(PutInt(Put(o, "PREAMBLE "), PRE[K.pre]), " S"); break;
		case 2: Put(Put(o, "RECEIVER "), RX[K.rx % 3u]); break;
		case 3: Put(Put(o, "ANSWER   "), K.answer ? "ON" : "OFF"); break;
		case 4: Put(Put(o, "SOUND    "), K.always ? "ALWAYS" : "ON CALL"); break;
		case 5: Put(Put(o, "ID       "), K.six ? "6 DIGITS" : "4 DIGITS"); break;
		default: Put(o, "BACK"); break;
		}
		Print(i, b, i == s_row ? COLOR_ACCENT : COLOR_TEXT);
	}
	if (K.rx == RX_WIRE)
		PutInt(Put(PutInt(Put(b, "WIRE "), 512 + s_dc / 4096), " SWING "), s_swing);
	else
		PutInt(Put(PutInt(Put(b, "SYNC "), (int)(s_syncs % 10000u)), " DATA "), (int)(s_words % 10000u));
	Print(8, b, COLOR_DIM);
}

static void meter(void)
{
	char b[24], *o = Put(b, "RX ");

	for (unsigned i = 0; i < 10u; i++)
		*o++ = i < s_level ? '=' : '.';
	*o = 0;
	if (s_lock || s_seen >= 4u)
		Put(o, s_lock ? " CALL" : " SYNC");
	else if (K.rx == RX_WIRE)
		PutInt(Put(o, " "), s_swing);    /* what the wire brings, of 1023 */
	Print(9, b, s_lock || s_seen >= 4u ? COLOR_RX : COLOR_DIM);
}

static void draw(void)
{
	char b[48], *o;
	bool len21 = false;

	if (s_view == V_SETUP) {
		draw_setup();
		return;
	}
	id_line(15, "MY ID", K.me, s_view == V_MAIN && s_row == 0, V_ID);
	id_line(35, "CALL", K.to, s_view == V_MAIN && s_row == 1, V_TO);
	o = Put(b, s_view == V_MAIN && s_row == 2 ? "> " : "  ");
	o = Put(o, s_tx != IDLE ? "TX  STOP" : "TX");
	pad(b, 11);
	Put(b + 11, s_view == V_MAIN && s_row == 3 ? "> SETUP" : "  SETUP");
	Print(4, b, s_tx != IDLE ? COLOR_TX : COLOR_TEXT);
	Print(5, s_say, s_say_color);
	b[0] = 0;
	if (s_have) {
		o = num(Put(b, "FROM "), s_heard.from, s_heard.pairs * 2u);
		o = s_other ? num(Put(o, " TO "), s_heard.to, s_heard.pairs * 2u) : o;
		if (!s_other) {
			uint32_t m = (gAppsUptimeMs - s_heard_at) / 60000u;
			Put(PutInt(Put(o, "  "), (int)(m < 999u ? m : 999u)), " MIN");
		}
	}
	Print(6, b, s_other ? COLOR_DIM : COLOR_RX);
	b[0] = 0;
	for (unsigned i = 0; s_have && i < 21u && s_heard.text[i]; i++) {
		b[i] = s_heard.text[i];
		b[i + 1u] = 0;
		len21 = i == 20u;
	}
	Print(7, b, COLOR_TEXT);
	Print(8, s_have && s_heard.text[0] && len21 ? s_heard.text + 21 : "", COLOR_TEXT);
}

static AppsResult_t tick(bool full)
{
	static uint8_t was;
	uint32_t now;
	char b[16];

	if (!R)
		return APPS_EXIT;
	tx_tick();
	now = gAppsUptimeMs;
	rx_tick();
	after_tick(now);
	speaker(now);
	if (s_dirty && s_tx == IDLE && s_view != V_SETUP && !s_lock && !s_seen && !s_answer_at && RADIO_State() == RADIO_RX && now - s_quiet >= 2000u
	    && now - s_saved >= 6000u) {
		s_saved = now;
		save();
	}
	if (s_tx == TX_CALL && s_out == ON_AIR && !s_redraw && !full)
		return APPS_STAY;                /* the bits need the time */
	if (now - s_draw_at >= 30000u)
		s_redraw = true;
	if (full || (s_redraw && (s_view != V_MAIN || !(s_lock || s_seen >= 3u)))) {   /* drawing takes some ms: not while a call comes in */
		uint8_t v = s_view == V_SETUP ? 2 : 1;
		if (full || v != was) {
			APPS_FormatMhz(b, APP_Vfo()->freq);
			Clear("SELCALL", b);
			was = v;
		}
		s_redraw = false;
		s_draw_at = now;
		draw();
	}
	if (s_view != V_SETUP && now - s_meter_at >= 250u) {
		s_meter_at = now;
		meter();
	} else if (s_view == V_SETUP && now - s_draw_at >= 500u)
		s_redraw = true;
	return APPS_STAY;
}

static void enter(void)
{
	uint32_t len = 0;

	R = (Room_t *)(void *)SCRATCH_Get(&len);
	if (!R || len < sizeof *R) {
		R = 0;
		return;
	}
	s_store = (const StorageFeature_t *)SYS_Feature(SYS_FEATURE_STORE, 1);
	if (!s_store || s_store->load(KEEP_KEY, &K, sizeof K) != sizeof K || K.me > 999999u || K.to > 999999u || K.pre > 3u || K.rx > RX_WIRE) {
		memset(&K, 0, sizeof K);
		K.to = 1234;
		K.pre = 2;
		K.answer = 1;
	}
	if (!K.rev) {                        /* new, or kept by 2.0: the wire, and the sound on */
		K.rev = 1;
		K.rx = RX_WIRE;
		K.always = 1;
		s_dirty = true;
	}
	APP_OwnSide();
	s_row = K.me ? 2 : 0;
	s_say = "";
	s_talk_end = s_quiet = s_saved = gAppsUptimeMs;
	rx_start();
	s_redraw = true;
}

static void leave(void)
{
	if (!R)
		return;
	tx_end();
	rx_stop();
	save();
	RADIO_Apply();                       /* the chip as the radio wants it */
}

static bool busy(void) { return true; }  /* the receiver is the app's: other calls do not cover it, dual watch waits */

USER_APP_FULL("SELCALL", enter, key, tick, leave, false, true,
	"UP/DN  TURN\n"
	"MENU  PRESS\n"
	"0-9  TYPE THE ID\n"
	"*  DIGIT BACK\n"
	"EXIT  STOP / BACK\n"
	"PTT  TALK\n"
	"CODAN SELCALL\n"
	"CCIR 493-4\n"
	"WIRE: BEST RECEIVER\n"
	"CHIP A, B: A TRIAL\n"
	"SPEAKER: HOLD IT TO\n"
	"THE HF RIG'S MIC", busy);
