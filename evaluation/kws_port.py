# -*- coding: utf-8 -*-
"""Bit-faithful Python port of MISO's on-device wake-word stage 1 (miso_bot.ino: micTask block front end, kwInit,
kwFrame, kwPush, kwDtw, kwBest, kwFinishEnroll and the VS_WAIT check schedule), used for the offline benchmark.

Differences from the firmware, all numerically negligible: numpy rfft instead of the radix-2 FFT, float64 arithmetic.
Input: 16 kHz samples on the INMP441's 24-bit scale (full scale 2^23; -26 dBFS = 94 dB SPL, so SPL = dBFS + 120)."""
import numpy as np
from scipy.signal import lfilter

KW_N, KW_HOP, KW_MEL, KW_CEP, KW_TMAX, KW_TN, KW_WIN, KW_Q = 256, 100, 20, 12, 80, 5, 96, 8.0
FS_SCALE = 8388608.0
BLOCK = 400                                   # 25 ms at 16 kHz

# ---------------------------------------------------------------- kwInit
WIN = 0.54 - 0.46 * np.cos(2 * np.pi * np.arange(KW_N) / (KW_N - 1))
def _mel(f): return 2595.0 * np.log10(1 + f / 700.0)
def _hz(m): return 700.0 * (10 ** (m / 2595.0) - 1)
_m0, _m1 = _mel(125.0), _mel(3800.0)
_bins = np.array([_hz(_m0 + (_m1 - _m0) * i / (KW_MEL + 1)) / (8000.0 / KW_N) for i in range(KW_MEL + 2)])
FB = np.zeros((KW_MEL, KW_N // 2 + 1))
for b in range(KW_MEL):
    lo, mid, hi = _bins[b], _bins[b + 1], _bins[b + 2]
    k = int(lo) + 1
    while k < hi and k <= KW_N // 2:
        FB[b, k] = (k - lo) / (mid - lo) if k <= mid else (hi - k) / (hi - mid)
        k += 1
DCT = np.array([[np.sqrt(2.0 / KW_MEL) * np.cos(np.pi * (c + 1) * (b + 0.5) / KW_MEL) for b in range(KW_MEL)]
                for c in range(KW_CEP)])

def kw_frame(x256):
    """12 MFCCs of 256 samples at 8 kHz (kwFrame)."""
    sp = np.fft.rfft(x256 * WIN)
    lm = np.log(FB @ (sp.real ** 2 + sp.imag ** 2) + 1e6)
    return DCT @ lm


class FrontEnd:
    """micTask block processing + kwPush: high-pass, block level (dB SPL), background tracker, 2-sample decimation,
    a feature frame every 100 samples at 8 kHz with running cepstral mean normalization on voiced blocks."""
    def __init__(self, cmn=True):
        self.cmn = cmn
        self.zi = np.zeros(1); self.bg = None
        self.buf8 = np.zeros(0); self.n8 = 0; self.next8 = KW_N   # a frame when the 8 kHz count reaches 256, 356, 456, ...
        self.mean = None
        self.feat = []; self.lvl = []; self.bgl = []

    def push(self, x16):
        """x16: 16 kHz samples (24-bit scale), any length; processed in 25 ms blocks (a tail < 400 is dropped)."""
        nb = len(x16) // BLOCK
        if nb == 0: return
        # high-pass y[i] = x[i] - x[i-1] + 0.975 y[i-1] (about 65 Hz), state kept across calls like hpIn/hpOut
        y, self.zi = lfilter([1.0, -1.0], [1.0, -0.975], np.asarray(x16[:nb * BLOCK], float), zi=self.zi)
        Y = y.reshape(nb, BLOCK)
        spl_b = 20.0 * np.log10(np.maximum(np.sqrt((Y * Y).mean(1)), 1.0) / FS_SCALE) + 120.0
        d8 = (y[0::2] + y[1::2]) * 0.5                         # 16 -> 8 kHz, the wake word's path (2-sample average)
        base = self.n8
        self.buf8 = np.concatenate([self.buf8[-KW_N:], d8]); off = base - (len(self.buf8) - len(d8))
        for b in range(nb):
            spl = spl_b[b]
            if self.bg is None: self.bg = spl
            self.bg += (spl - self.bg) * (0.1 if spl < self.bg else 0.003)
            voiced = spl > self.bg + 6
            end8 = base + (b + 1) * (BLOCK // 2)                # 8 kHz samples seen after this block
            while self.next8 <= end8:
                e = self.next8 - off
                f = kw_frame(self.buf8[e - KW_N:e])
                if self.mean is None: self.mean = f.copy()
                if voiced: self.mean += (f - self.mean) * 0.008
                self.feat.append(f - self.mean if self.cmn else f)
                self.lvl.append(spl); self.bgl.append(self.bg)
                self.next8 += KW_HOP
        self.n8 = base + len(d8)

    @property
    def n(self): return len(self.feat)
    def F(self): return np.asarray(self.feat)


def quantize(T):
    """Templates are stored as int8 = value x 8 (kwT)."""
    return np.clip(np.rint(T * KW_Q), -127, 127) / KW_Q


def kw_dtw(T, X):
    """kwDtw: template T (m x 12) inside X (n x 12); free start/end in X, local slopes 1/2..2, weights (2 | 2+1 | 2+1);
    returns the path cost divided by its normalizing length (m + j - start + 1)."""
    m, n = len(T), len(X)
    if m < 4 or n < m // 2 + 2 or n > 128: return 1e9
    INF = 1e30
    D = np.sqrt(((T[:, None, :] - X[None, :, :]) ** 2).sum(-1))      # m x n local distances
    gA = np.full(n, INF); gB = np.full(n, INF); sA = np.zeros(n, int); sB = np.zeros(n, int)
    dP = None
    for i in range(m):
        dC = D[i]
        if i == 0:
            gC = 2 * dC; sC = np.arange(n)
        else:
            gC = np.full(n, INF); sC = np.zeros(n, int)
            # (i-1, j-1)
            v = np.full(n, INF); v[1:] = np.where(gB[:-1] < INF, gB[:-1] + 2 * dC[1:], INF)
            better = v < gC; gC = np.where(better, v, gC); sC = np.where(better, np.r_[0, sB[:-1]], sC)
            # (i-1, j-2)
            v = np.full(n, INF); v[2:] = np.where(gB[:-2] < INF, gB[:-2] + 2 * dC[1:-1] + dC[2:], INF)
            better = v < gC; gC = np.where(better, v, gC); sC = np.where(better, np.r_[0, 0, sB[:-2]], sC)
            # (i-2, j-1)
            if i >= 2:
                v = np.full(n, INF); v[1:] = np.where(gA[:-1] < INF, gA[:-1] + 2 * dP[1:] + dC[1:], INF)
                better = v < gC; gC = np.where(better, v, gC); sC = np.where(better, np.r_[0, sA[:-1]], sC)
        gA, gB = gB, gC; sA, sB = sB, sC; dP = dC
    j = np.arange(n); ok = gB < INF
    if not ok.any(): return 1e9
    return float(np.min(gB[ok] / (m + j[ok] - sB[ok] + 1)))


def enroll_cut(fe, f0, f1):
    """Cut one enrollment recording from frames [f0, f1) of a front end, as the firmware's teaching mode does:
    frames louder than max(bg+14, 50 dB) are voice; the word is trimmed to within 18 dB of its peak, 3 frames of margin;
    valid if 28..80 frames (0.35-1 s)."""
    lv = np.asarray(fe.lvl[f0:f1]); bg = np.asarray(fe.bgl[f0:f1])
    v = lv > np.maximum(bg + 14, 50.0)
    if not v.any(): return None
    first = int(np.argmax(v)); last = len(v) - 1 - int(np.argmax(v[::-1]))
    a = max(first - 10, 0); z = min(len(v), last + 6)
    peak = lv[first:last + 1][v[first:last + 1]].max()
    while a < z and lv[a] < peak - 18: a += 1
    while z > a and lv[z - 1] < peak - 18: z -= 1
    a = max(a - 3, 0); end = min(len(v), z + 3)
    if not (28 <= end - a <= KW_TMAX): return None
    return quantize(fe.F()[f0 + a:f0 + end])


def finish_enroll(T):
    """kwFinishEnroll: pairwise DTW (capped at 50), drop an odd one out (> 1.4 x median of the mean distances),
    threshold theta = mean pairwise distance of the kept recordings. Returns (kept templates, theta)."""
    K = len(T)
    D = np.zeros((K, K))
    for a in range(K):
        for b in range(K):
            if a != b: D[a, b] = min(kw_dtw(T[a], T[b]), 50.0)
    avg = np.array([sum((D[a, b] + D[b, a]) / 2 for b in range(K) if b != a) / (K - 1) for a in range(K)])
    med = np.sort(avg)[K // 2]
    keep = avg <= med * 1.4
    vals = [D[a, b] for a in range(K) for b in range(K) if a != b and keep[a] and keep[b]]
    theta = float(np.mean(vals)) if vals else float(med)
    return [T[a] for a in range(K) if keep[a]], theta


def burst_score(fe, T, f0, f1, tail=40):
    """Best (smallest) kwBest score over the checks the firmware makes for a sound in frames [f0, f1):
    a check every 8 frames while close speech (lvl > max(bg+8, 48 dB)) was heard in the last 40 frames,
    each over the last 96 frames. Returns (best score, number of checks)."""
    F = fe.F(); lv = np.asarray(fe.lvl); bg = np.asarray(fe.bgl)
    best, checks, voice_at, nxt = 1e9, 0, -10 ** 9, f0
    for k in range(f0, min(f1 + tail, fe.n)):
        if lv[k] > max(bg[k] + 8, 48.0): voice_at = k
        if k - voice_at < 40 and k >= nxt:
            nxt = k + 8
            X = F[max(k + 1 - KW_WIN, 0):k + 1]
            s = min(kw_dtw(t, X) for t in T)
            best = min(best, s); checks += 1
    return best, checks
