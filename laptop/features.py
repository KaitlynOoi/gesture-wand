"""Feature extraction for one wand window (shared by train.py and live.py).

Input:  raw window from the wand, int16 array of shape (150, 6)
        columns = ax, ay, az, gx, gy, gz
Output: 80 features = 10 features x 8 signals
        signals = 6 axes + |a| (accel magnitude) + |w| (gyro magnitude)

Per signal:
  time domain:      mean, std, min, max, RMS, zero crossings
  frequency domain: dominant frequency, energy in 0.5-3 Hz, 3-6 Hz, 6-12 Hz


"""
import numpy as np
from scipy.signal import butter, filtfilt

FS = 100                                   # Hz, wand sample rate
ACC_LSB_PER_G = 8192.0                     # +-4 g range
GYR_LSB_PER_DPS = 65.5                     # +-500 deg/s range
BANDS = [(0.5, 3), (3, 6), (6, 12)]        # Hz
B, A = butter(4, 15, fs=FS)                # 4th-order 15 Hz low-pass (removes jitter)

SIGNALS = ["ax", "ay", "az", "gx", "gy", "gz", "|a|", "|w|"]
PER_SIGNAL = ["mean", "std", "min", "max", "rms", "zero_cross",
              "dom_freq", "e_0.5-3Hz", "e_3-6Hz", "e_6-12Hz"]
FEATURE_NAMES = [f"{s} {f}" for s in SIGNALS for f in PER_SIGNAL]


def to_units(raw):
    """int16 (150, 6) -> float (150, 6) in g and deg/s."""
    w = np.asarray(raw, dtype=float).copy()
    w[:, :3] /= ACC_LSB_PER_G
    w[:, 3:] /= GYR_LSB_PER_DPS
    return w


def features(raw):
    w = filtfilt(B, A, to_units(raw), axis=0)
    sig = np.column_stack([w,
                           np.linalg.norm(w[:, :3], axis=1),
                           np.linalg.norm(w[:, 3:], axis=1)])
    f = np.fft.rfftfreq(len(sig), 1 / FS)
    out = []
    for x in sig.T:
        xc = x - x.mean()
        P = np.abs(np.fft.rfft(xc)) ** 2                    # power spectrum
        out += [x.mean(), x.std(), x.min(), x.max(),
                np.sqrt((x ** 2).mean()),
                np.count_nonzero(np.diff(np.sign(xc))),     # zero crossings
                f[P[1:].argmax() + 1]]                      # dominant frequency (skip DC)
        out += [P[(f >= lo) & (f < hi)].sum() for lo, hi in BANDS]
    return np.array(out)                                    # 80 values
