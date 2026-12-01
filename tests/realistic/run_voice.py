#!/usr/bin/env python3
"""
AbleVoice test: does the own-voice gate keep my voice and turn down other voices?

The input stands for the AbleAEC output: mostly my voice (through the room to the mic), plus what
AbleAEC did not remove or could not know about:
  - residual far-end voice of a call (another talker, about 15 dB below my voice)
  - another person in the room (about 6 dB below my voice)
My voice and the other voices are TTS (espeak-ng) with different voices; real people are harder
to tell apart than TTS voices, so treat the numbers as an upper bound.

Scenarios
  gate_female / gate_male     learn for 45 s (with a few short leaks), then alternate me / other
  room_person                 another person in the room, louder than call residue
  sidechain_learning          heavy far-end leak while learning; with vs without the sidechain
  relearn                     the mic changes after learning (EQ); learning on -> relearns,
                              learning off (model loaded and locked) -> no relearn

Per scenario (after learning):
  me_loss_dB        level change of my voice where only I talk (0 = untouched)
  onset_loss_dB     the first 0.3 s of my voice right after another voice
  other_atten_dB    how far the other voice is turned down where only it talks

usage: run_voice.py [--check] [--lookahead ms] <voice_wav binary> <output dir>
requires: numpy, scipy, espeak-ng
"""

import json
import os
import subprocess
import sys

import numpy as np
from scipy.io import wavfile
from scipy.signal import butter, fftconvolve, lfilter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import run_realistic as rr  # noqa: E402  (TTS, room model)

FS = rr.FS
EXTRA = []  # extra voice_wav options for every run (e.g. --lookahead 150)
ME_VOICE = ("ko", 45)
ME_LINES = [
    "안녕하세요 오늘 방송 시작하겠습니다", "지금 마이크 소리 잘 들리시나요", "잠깐만요 화면 설정 좀 바꿀게요",
    "네 맞아요 저도 그렇게 생각해요", "다음 곡은 조금 느린 노래로 해볼게요", "채팅 보니까 다들 잘 계셨네요",
    "오늘은 새로 산 마이크로 녹음해 보고 있어요", "아 그거 좋네요 다음에 같이 해봐요",
    "목소리가 너무 작으면 말씀해 주세요", "이제 본격적으로 시작해 보겠습니다",
]
OTHER_LINES = [
    "네 잘 들려요 오늘 회의는 다음 주 일정부터 이야기해 볼까요",
    "좋습니다 먼저 지난번에 말씀드린 녹음 품질 문제부터 확인해 보겠습니다",
    "스피커로 나오는 목소리가 마이크로 다시 들어가면 상대방은 자기 목소리를 듣게 됩니다",
    "그럼 다음 시간에 다시 이야기해요",
]
OTHERS = {"female": ("ko+f2", 55), "male": ("ko+m1", 60)}

# Checked with --lookahead 100 (the plugin default). (scenario, metric) -> (op, value)
THRESHOLDS = {
    ("gate_female", "me_loss_dB"): (">=", -1.0),
    ("gate_female", "onset_loss_dB"): (">=", -1.5),
    ("gate_female", "other_atten_dB"): (">=", 10.0),
    ("gate_male", "me_loss_dB"): (">=", -1.0),
    ("gate_male", "other_atten_dB"): (">=", 8.0),
    ("room_person", "me_loss_dB"): (">=", -1.0),
    ("room_person", "other_atten_dB"): (">=", 8.0),
    ("sidechain_learning", "me_loss_dB"): (">=", -1.0),
    ("sidechain_learning", "other_atten_dB"): (">=", 12.0),
    ("relearn", "relearns_learning_on"): (">=", 1),
    ("relearn", "relearns_locked"): ("<=", 0),
    ("relearn", "me_loss_end_dB"): (">=", -1.0),
}


def tts_line(text, voice):
    v, pitch = voice
    return rr.tts(text, voice=v, speed=160, pitch=pitch)


def room(x, src):
    return fftconvolve(x, rr.rir(src, rr.MIC_POS))[: len(x)]


def place(n, segs, lines, voice, rng):
    """Fill each (t0, t1) segment with TTS speech (whole lines, cut at t1)."""
    x = np.zeros(n)
    k = int(rng.integers(len(lines)))
    for t0, t1 in segs:
        t = t0
        while t < t1 - 0.5:
            s = tts_line(lines[k % len(lines)], voice)
            k += 1
            i0, i1 = int(t * FS), min(int(t1 * FS), int(t * FS) + len(s))
            x[i0:i1] += s[: i1 - i0]
            t += (i1 - i0) / FS + 0.35
    return x


def norm(x, rms_db):
    act = x[np.abs(x) > 1e-4]
    r = np.sqrt(np.mean(act ** 2)) if len(act) else 1.0
    return x * 10 ** (rms_db / 20) / r


def run_tool(binary, d, name, x, extra=(), ref=None):
    os.makedirs(d, exist_ok=True)
    i = os.path.join(d, name + "_in.wav")
    o = os.path.join(d, name + "_out.wav")
    wavfile.write(i, FS, x.astype(np.float32))
    cmd = [binary, i, o, "--trace", os.path.join(d, name + "_trace.csv")] + list(extra) + EXTRA
    if ref is not None:
        r = os.path.join(d, name + "_ref.wav")
        wavfile.write(r, FS, ref.astype(np.float32))
        cmd += ["--ref", r]
    res = subprocess.run(cmd, check=True, capture_output=True, text=True)
    _, y = wavfile.read(o)
    trace = np.genfromtxt(os.path.join(d, name + "_trace.csv"), delimiter=",", names=True, dtype=None, encoding="utf-8")
    return y.astype(np.float64), res.stdout.strip(), trace


def level_change(x, y, mask):
    if mask.sum() == 0:
        return float("nan")
    return float(10 * np.log10((np.sum(y[mask] ** 2) + 1e-20) / (np.sum(x[mask] ** 2) + 1e-20)))


def active(sig, thr_db=-50):
    """Samples where a clean component is audibly active (10 ms envelope)."""
    env = np.sqrt(np.convolve(sig ** 2, np.ones(480) / 480, mode="same"))
    return 20 * np.log10(env + 1e-12) > thr_db


def alternating(t0, t1, me_len=3.0, other_len=3.0, gap=0.6):
    me, other, t, turn = [], [], t0, 0
    while t + 2.0 < t1:
        L = me_len if turn % 2 == 0 else other_len
        (me if turn % 2 == 0 else other).append((t, min(t1, t + L)))
        t += L + (gap if turn % 3 else 0.05)  # sometimes the other voice follows mine almost at once
        turn += 1
    return me, other


def gate_scenario(binary, d, name, other_voice, other_db, learn_leaks, dur=120.0, learn_end=45.0, use_ref=False,
                  seed=1):
    rng = np.random.default_rng(seed)
    n = int(dur * FS)
    learn_me = [(0.5 + 7.0 * i, 0.5 + 7.0 * i + 5.5) for i in range(int(learn_end // 7))]
    me_t, other_t = alternating(learn_end + 1.0, dur)
    me = room(place(n, learn_me + me_t, ME_LINES, ME_VOICE, rng), rr.MOUTH)
    other_segs = list(learn_leaks) + other_t
    src = rr.SPK_STEREO[0] if other_db < -10 else (1.5, 3.5, 1.6)
    other_dry = place(n, other_segs, OTHER_LINES, other_voice, rng)
    other = room(other_dry, src)
    me = norm(me, -26)
    other = norm(other, -26 + other_db)
    x = me + other + 10 ** (-70 / 20) * rng.standard_normal(n)
    ref = other_dry if use_ref else None
    y, summary, trace = run_tool(binary, d, name, x, ref=ref)

    t = np.arange(n) / FS
    a_me, a_other = active(me, -46), active(other, -46 + other_db)
    after = t > learn_end + 1.0
    me_only = after & a_me & ~active(other, -60)
    other_only = after & a_other & ~active(me, -60)
    onset = np.zeros(n, bool)
    for (s0, _), prev in zip(me_t[1:], other_t):
        if s0 - prev[1] < 0.2:  # my voice right after the other voice
            onset[int(s0 * FS): int((s0 + 0.3) * FS)] = True
    onset &= a_me
    return dict(summary=summary,
                me_loss_dB=level_change(x, y, me_only),
                onset_loss_dB=level_change(x, y, onset),
                other_atten_dB=-level_change(x, y, other_only),
                converged_at_s=first_time(trace, "converged"),
                gate_usable_at_s=first_gate_time(trace))


def first_time(trace, state):
    idx = np.where(trace["state"] == state)[0]
    return float(trace["t"][idx[0]]) if len(idx) else None


def first_gate_time(trace):
    idx = np.where(trace["gate"] == 1)[0]
    return float(trace["t"][idx[0]]) if len(idx) else None


def relearn_scenario(binary, d):
    rng = np.random.default_rng(7)
    learn_dur, test_dur = 60.0, 120.0
    n1, n2 = int(learn_dur * FS), int(test_dur * FS)
    segs1 = [(0.5 + 6.5 * i, 0.5 + 6.5 * i + 5.0) for i in range(int(learn_dur // 6.5))]
    segs2 = [(0.5 + 6.5 * i, 0.5 + 6.5 * i + 5.0) for i in range(int(test_dur // 6.5))]
    me1 = norm(room(place(n1, segs1, ME_LINES, ME_VOICE, rng), rr.MOUTH), -26)
    me2 = room(place(n2, segs2, ME_LINES, ME_VOICE, rng), rr.MOUTH)
    # another mic: thin (high-pass 350 Hz) and dull (low-pass 3.5 kHz), plus a resonance-ish tilt
    b, a = butter(2, [350 / (FS / 2), 3500 / (FS / 2)], btype="band")
    me2 = norm(lfilter(b, a, me2), -26)
    noise = lambda k: 10 ** (-70 / 20) * rng.standard_normal(k)  # noqa: E731
    x1, x2 = me1 + noise(n1), me2 + noise(n2)
    model = os.path.join(d, "relearn_model.bin")
    run_tool(binary, d, "relearn_learn", x1, ["--save", model])
    y_on, s_on, tr_on = run_tool(binary, d, "relearn_on", x2, ["--load", model])
    y_off, s_off, tr_off = run_tool(binary, d, "relearn_locked", x2, ["--load", model, "--nolearn"])
    end = (np.arange(n2) / FS > test_dur - 30) & active(me2, -46)
    return dict(summary_on=s_on, summary_locked=s_off,
                relearns_learning_on=int(tr_on["relearns"][-1]),
                relearns_locked=int(tr_off["relearns"][-1]),
                relearn_at_s=first_time(tr_on, "relearning"),
                me_loss_end_dB=level_change(x2, y_on, end),
                me_loss_end_locked_dB=level_change(x2, y_off, end))


def main():
    args = sys.argv[1:]
    check = "--check" in args
    args = [a for a in args if a != "--check"]
    if "--lookahead" in args:
        i = args.index("--lookahead")
        EXTRA.extend(["--lookahead", args[i + 1]])
        del args[i:i + 2]
    if len(args) != 2:
        print(__doc__)
        return 2
    binary, out = args
    os.makedirs(out, exist_ok=True)
    leaks = [(9.0, 10.5), (23.0, 24.0), (37.0, 38.5)]
    heavy = [(6.2 + 7.0 * i, 7.4 + 7.0 * i) for i in range(6)]
    R = {}
    R["gate_female"] = gate_scenario(binary, out, "gate_female", OTHERS["female"], -15, leaks)
    R["gate_male"] = gate_scenario(binary, out, "gate_male", OTHERS["male"], -15, leaks)
    R["room_person"] = gate_scenario(binary, out, "room_person", OTHERS["male"], -6, leaks, seed=3)
    R["sidechain_learning"] = gate_scenario(binary, out, "sidechain_learning", OTHERS["male"], -10, heavy,
                                            use_ref=True, seed=5)
    R["sidechain_learning_without_ref"] = gate_scenario(binary, out, "sidechain_learning_noref", OTHERS["male"], -10,
                                                        heavy, use_ref=False, seed=5)
    R["relearn"] = relearn_scenario(binary, out)

    for k, v in R.items():
        print(f"[{k}] " + " | ".join(f"{m} {val:.1f}" if isinstance(val, float) else f"{m} {val}"
                                     for m, val in v.items() if not m.startswith("summary")))
    with open(os.path.join(out, "results.json"), "w") as f:
        json.dump(R, f, indent=1)

    if check:
        failed = []
        for (sc, m), (op, v) in THRESHOLDS.items():
            got = R[sc][m]
            ok = got is not None and not (isinstance(got, float) and np.isnan(got)) and \
                (got >= v if op == ">=" else got <= v)
            if not ok:
                failed.append(f"FAIL {sc} {m}: {got} (want {op} {v})")
        print("\n".join(failed) if failed else "ALL PASSED")
        return 1 if failed else 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
