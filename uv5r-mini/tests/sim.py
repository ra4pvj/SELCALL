#!/usr/bin/env python3
"""SELCALL (CODAN) on a PC, against the codec and the recording of github.com/ra4pvj/SELCALL.
  python3 sim.py FIRMWARE_FOLDER SELCALL_FOLDER [SCREENS_FOLDER]"""
import ctypes, itertools, math, os, shutil, subprocess, sys, tempfile
import numpy as np
from scipy.signal import resample_poly
FW, SC = sys.argv[1:3]; SHOTS = sys.argv[3] if len(sys.argv) > 3 else None
sys.path.insert(0, SC + '/python'); import selcall
HERE = os.path.dirname(os.path.abspath(__file__)); APP = os.path.abspath(HERE + '/../selcall/selcall.c'); T = tempfile.mkdtemp(); so = T + '/r.so'
subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-attributes', '-shared', '-fPIC', '-Wl,-Bsymbolic', f'-DAPPFILE="{APP}"', f'-I{FW}/tests/stubs', f'-I{FW}/src',
                '-o', so, HERE + '/sim.c'] + [f'{FW}/src/ui/{f}.c' for f in ('helper', 'font', 'userfont', 'icons', 'status', 'screen_apps')] + ['-lm'], check=True)
prog = '#include <stdio.h>\n#include "app/keys.h"\nint main(){int k[]={KEY_0,KEY_1,KEY_2,KEY_3,KEY_4,KEY_5,KEY_6,KEY_7,KEY_8,KEY_9,KEY_ACT_MENU,KEY_ACT_EXIT,KEY_ACT_UP,KEY_ACT_DOWN,KEY_STAR};for(int i=0;i<15;i++)printf("%d ",k[i]);}'
subprocess.run(['gcc', '-x', 'c', f'-I{FW}/src', f'-I{FW}/tests/stubs', '-', '-o', T + '/k'], input=prog, text=True, check=True)
KEYS = dict(zip('0123456789MEUD*', map(int, subprocess.check_output([T + '/k']).split())))
cnt = itertools.count()
def radio():
    p = f'{T}/r{next(cnt)}.so'; shutil.copy(so, p); r = ctypes.CDLL(p); r.said.restype = r.text.restype = ctypes.c_char_p; r.step.restype = ctypes.c_double
    r.app_open(); return r
def press(r, s):
    for c in s: r.app_key(KEYS[c]); idle(r, 0.02)
D = ctypes.POINTER(ctypes.c_double)
def idle(r, sec, there=0):
    t = 0
    while t < sec: t += r.step(None, 0, there)
def hear(r, x, there=1, tick=240):           # x at 24000 a second, in ADC counts
    x = np.ascontiguousarray(x, dtype=np.float64)
    for i in range(0, len(x) - tick + 1, tick): r.step(x[i:].ctypes.data_as(D), tick, there)
bad = 0
def check(ok, what):
    global bad; bad += not ok; print(('ok    ' if ok else 'FAIL  ') + what, flush=True)
def shot(r, name):
    if SHOTS: b = (ctypes.c_uint8 * 49152)(); r.shot(b); open(f'{SHOTS}/{name}.ppm', 'wb').write(b'P6\n128 128\n255\n' + bytes(b))
said = lambda r: r.said().decode()
rng = np.random.default_rng(3)
def sig(to, fr, msg=None, dot=6.0, center=1785.0, snr=None, amp=100, lead=0.7, eos=117):
    y = selcall.modulate(selcall.build_call(to, fr, msg, eos=eos), fs=24000, dot_seconds=dot, center=center, amp=1.0)
    y = np.concatenate([np.zeros(int(lead * 24000)), y, np.zeros(12000)])
    if snr is not None: y = y + rng.normal(0, math.sqrt(0.5 / 10 ** (snr / 10) * 12000 / 3000), len(y))   # SNR in 3 kHz
    else: y = y + rng.normal(0, 0.01, len(y))
    return y * amp
def ours(calls): return [(c['to'], c['from']) for c in calls if c.get('ecc_ok', c.get('eccOK', True))]

# ---- what it sends, read by the SELCALL program's decoder
r = radio(); shot(r, '0'); idle(r, 0.1); shot(r, '1_first')
press(r, 'M5678'); idle(r, .3); check(r.me() == 5678, 'MY ID typed'); press(r, 'UMUUMDMMM'[0:0]); press(r, '1234'); check(r.dest() == 1234, 'CALL typed'); idle(r, .3); shot(r, '2_main')
press(r, 'M'); idle(r, 2); shot(r, '3_tx'); check(r.tx_on() == 1, 'MENU: on the air'); idle(r, 9)
check(not r.tx_on() and said(r) == 'CALL SENT' and r.get(4) == 0, 'sent: ' + said(r))
n = r.get(9); t = (ctypes.c_double * n)(); h = (ctypes.c_int * n)(); r.take_tx(t, h); t, h = np.array(t), np.array(h)
fs = 24000; e = np.arange(int((t[-1] - t[0]) * fs)) / fs + t[0]; f = h[np.searchsorted(t, e, 'right') - 1]; y = np.where(f > 0, np.sin(2 * np.pi * np.cumsum(f) / fs), 0)
tr = t[1:][(np.diff(h) != 0)]; bits = (tr - tr[1]) * 100; jit = np.abs(bits - np.round(bits))[1:-2].max() * 10
c = selcall.decode(y, fs, center=1785.0); check(ours(c) == [('1234', '5678')], f'air: the SELCALL program reads {[selcall.fmt_call(x) for x in c]}'); check(set(h) <= {0, 1000, 1700, 1870}, f'tones {sorted(set(h.tolist()))}, a bit is late by {jit:.1f} ms at most, {t[-1] - t[0]:.1f} s')
a2 = y
r.cfg(5678, 1234, 0, 1, 2, 0, 0); r.set(2, 0); press(r, 'M'); idle(r, 11); n = r.get(8); p = np.zeros(n, dtype=np.int16); r.take_pcm(p.ctypes.data_as(ctypes.POINTER(ctypes.c_int16)))
c = selcall.decode(p / 32768.0, 8000, center=1785.0); check(ours(c) == [('1234', '5678')] and r.get(3) == 1, f'speaker: {[selcall.fmt_call(x) for x in c]}, the transmitter stays off')
r.cfg(123456, 654321, 0, 1, 0, 1, 0); r.set(2, 0); press(r, 'M'); idle(r, 8); n = r.get(8); p = np.zeros(n, dtype=np.int16); r.take_pcm(p.ctypes.data_as(ctypes.POINTER(ctypes.c_int16)))
c = selcall.decode(p / 32768.0, 8000); check(ours(c) == [('654321', '123456')], 'six digits, 2 s of dots')

# ---- what it reads
x, f0 = selcall.read_wav(SC + '/testdata/SELCALL_from_1111_to_1234.wav')[:2]; x = np.asarray(x, dtype=float); x = x.mean(axis=1) if x.ndim > 1 else x
rec = resample_poly(x, 80, 147) if f0 == 44100 else resample_poly(x, 24000, f0); rec = rec / np.abs(rec).max()
names = {0: 'chip A (model)', 1: 'chip B (model)', 2: 'wire'}
for rx in (2, 0):
    for amp in (100, 15) if rx == 2 else (100,):
        r = radio(); r.cfg(1234, 1111, rx, 0, 2, 0, int(amp == 15)); hear(r, np.concatenate([rng.normal(0, 1, 12000), rec * amp, np.zeros(12000)]))
        check(r.have() == 1 and getattr(r, 'from')() == 1111, f'{names[rx]}: the recording of the CODAN call 1111 -> 1234 is read' + (f', swing {amp}' if rx == 2 else ''))
    ok = 0; L = [('1234', '9999', 6), ('1234', '0001', 2), ('1234', '5555', 10), ('1234', '1235', 4)]
    for to, fr, dot in L:
        r = radio(); r.cfg(1234, 1, rx, 0, 2, 0, 0); hear(r, sig(to, fr, dot=dot)); ok += r.have() == 1 and getattr(r, 'from')() == int(fr)
    check(ok == len(L), f'{names[rx]}: dots of 2 to 10 s')
    r = radio(); r.cfg(1234, 1, rx, 0, 2, 0, 0); hear(r, sig('1234', '7777', msg='PRIVET 73 DE RA4PVJ TEST LONG')); check(r.text() == b'PRIVET 73 DE RA4PVJ TEST LONG', f'{names[rx]}: a message call: {r.text().decode()}') if rx == 2 else print('      chip A (model): a message call of 28 letters:', 'read' if r.text() == b'PRIVET 73 DE RA4PVJ TEST LONG' else 'not read (longer than the modem\'s window)'); idle(r, .3); shot(r, '5_message') if rx == 2 else None
    r = radio(); r.cfg(1234, 1, rx, 0, 2, 0, 0); hear(r, sig('4321', '7777')); check(r.have() == 2 and not r.ringing(), f'{names[rx]}: a call to another station: shown, no bell')
    if rx < 2: r = radio(); r.set(1, 1); r.cfg(1234, 1, rx, 0, 2, 0, 0); hear(r, sig('1234', '7777')); check(r.have() == 1, f'{names[rx]}: data the other way up')
    for snr in (20, 10, 5, 0, -3) if rx == 2 else (30, 20, 15, 10):
        k = 0
        for i in range(12): r = radio(); r.cfg(1234, 1, rx, 0, 2, 0, 0); hear(r, sig('1234', '7777', snr=snr, amp=60)); k += r.have() == 1 and getattr(r, 'from')() == 7777
        print(f'      {names[rx]}: {snr} dB in 3 kHz: {k} of 12')
    r = radio(); r.cfg(1234, 1, rx, 0, 2, 0, 0); hear(r, rng.normal(0, 60, 24000 * 120)); check(r.have() == 0, f'{names[rx]}: 2 minutes of noise: nothing')
    if rx == 2:
        for alw in (0, 1):
            for there in (1, 0): r = radio(); r.cfg(1234, 1, rx, 0, 2, 0, alw); hear(r, sig('4321', '7777', amp=100), there); check(r.have() == 2, f'wire: SOUND {"ALWAYS" if alw else "ON CALL"}, squelch {"open" if there else "closed"}: read')
        r = radio(); r.cfg(1234, 1, rx, 0, 2, 0, 1); hear(r, sig('4321', '7777')[:72000]); check(r.speaker_on() == 1, 'wire: SOUND ALWAYS: the channel is heard'); idle(r, 1); check(not r.speaker_on(), 'squelch closed: the speaker is off')
# off frequency (an HF receiver)
print('      wire, off frequency:', ', '.join(f'{d:+} Hz {"yes" if [r := radio(), r.cfg(1234, 1, 2, 0, 2, 0, 0), hear(r, sig("1234", "7777", center=1785 + d)), r.have()][3] == 1 else "no"}' for d in (-50, -30, 30, 50)))

# ---- called: bell, answer, speaker, call back
r = radio(); r.cfg(1234, 1, 2, 0, 2, 0, 0); hear(r, sig('1234', '5678')); check(r.speaker_on() == 1, 'called: the speaker opens'); idle(r, .2); r.set(2, 0); idle(r, 1.5); check(r.tx_on() == 1, 'the answer goes out once the caller has let go'); shot(r, '4_called'); idle(r, 3.5)
n = r.get(9); t = (ctypes.c_double * (n + 1))(); h = (ctypes.c_int * (n + 1))(); r.take_tx(t, h); check(not r.tx_on() and set(h) >= {1000, 1300} and 2.3 < t[n - 1] - t[0] < 2.8, f'1000 / 1300 Hz, {t[n-1]-t[0]:.1f} s')
idle(r, 2); check(r.get(0) > 5 and r.get(1) == 1, 'the bell after it'); press(r, 'M'); check(not r.ringing() and r.dest() == 5678 and not r.tx_on(), 'a key: quiet, and the caller is the one to call back'); idle(r, .3); shot(r, '6_after')
r = radio(); r.cfg(1234, 1, 2, 0, 2, 0, 0); hear(r, sig('9999', '5678')); check(r.speaker_on() == 0, 'a call to another: the speaker stays silent')
r = radio(); r.cfg(1234, 1, 2, 0, 2, 0, 0); hear(r, sig('1234', '5678', eos=122)); idle(r, 3); check(r.have() == 1 and r.get(3) == 0, 'an acknowledgement (122) is not answered')
# ---- the encoder way, refusals, setup
r = radio(); press(r, 'MUMUUMUUUMUUUUM'); check(r.me() == 1234, f'ID set with UP / MENU alone: {r.me()}')
r.cfg(1, 2, 0, 0, 2, 0, 0); r.set(0, 1); press(r, 'M'); check(said(r) == 'TX LOCKED HERE' and not r.tx_on(), said(r)); r.set(0, 0)
idle(r, .2, 1); press(r, 'M') if False else r.app_key(KEYS['M']); check(said(r) == 'CHANNEL BUSY', said(r)); idle(r, 1)
press(r, 'M'); idle(r, 1); press(r, 'E'); check(not r.tx_on() and said(r) == 'STOPPED', 'EXIT stops a call')
r.cfg(1, 2, 2, 0, 2, 0, 1); press(r, 'DM'); hear(r, rng.normal(0, 60, 24000)); shot(r, '7_setup'); press(r, 'DDDDDDM'); idle(r, 9); press(r, 'E'); check(r.get(7) == 0 and r.get(2) > 0, 'EXIT leaves, settings kept')
check(r.get(5) == 0 and r.get(6) == 0, 'nothing off the screen')
print('FAILED' if bad else 'ALL OK'); sys.exit(bool(bad))
