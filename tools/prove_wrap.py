#!/usr/bin/env python3
# prove_wrap: the integer math of tsf_lanes_interp (synth/sharksynth/tsf.h) is right for every phase, pitch and loop its caller lets
# through, not only for the ones somebody tried. needs z3 (python-z3-solver, or pip install z3-solver). run from the despair directory:
#   python3 tools/prove_wrap.py
#
# proven, for loops, in 64 and 32 bit numbers that overflow as the ones in C do:
#   wrap    one subtraction is as good as "while (phase >= wrapAt) phase -= loopLen", also for the second group of 8 of a step
#   place   each of the 8 results is at the right place between two samples, at most 120 / 2^32 of a sample before it
#   sample  the two samples it takes, straight or from the seam copy, are the ones a plain loop would take
#   memory  nothing outside of [0, loopEnd] is read, and nothing outside of the seam copy
# not proven: that the C is what is written down here. the lines that matter are compared with the file, and check_simd.c runs the real ones
import sys
from concurrent.futures import ProcessPoolExecutor
from multiprocessing import get_context
from z3 import *

SOURCE = "synth/sharksynth/tsf.h"
LINES = [ # what this is about. when one of them is not there anymore the proof is of something else
    "v->loopEnd - v->loopStart >= 128 && v->loopEnd >= 72) ? 8.0 : 2.0);",
    "looping ? (v->loopEnd - v->loopStart < 32 || v->loopEnd < 24 || v->sourceSamplePosition >= (double)v->loopEnd + 1.0)",
    "!(v->pitchRatio > 1e-6 && v->pitchRatio <= maxRatio)",
    "!(ratio > 1e-6 && ratio <= maxRatio)",
    "if (inc > ((tsf_u64)2 << 32))",
    "if (inc <= ((tsf_u64)1 << 32))",
    "const __m256i iota = wide == 1 ? _mm256_setr_epi32(0, 1, 2, 3, 0, 1, 2, 3) : _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);",
    "_mm256_set1_epi32(wide == 2 ? (int)(unsigned int)inc : (int)(inc >> 4)));",
    "wrapAt = ((tsf_u64)loopEnd + 1) << 32, loopLen = (tsf_u64)(loopEnd - loopStart + 1) << 32;",
    "reach = (wide == 2 ? 72 : 24), seamAt = loop ? loopEnd - (reach - 1) : 0xFFFFFFFFu;",
    "short seam16[144]; float seamF[144];",
    "_mm256_storeu_ps(seamF + reach + k, _mm256_loadu_ps(inF + loopStart + k));",
    "_mm_storeu_si128((__m128i*)(seam16 + reach + k), _mm_loadu_si128((const __m128i*)(in16 + loopStart + k)));",
    "#define TSF_WRAP(P) (loop && (P) >= wrapAt ? (P) - loopLen : (P))",
    "const tsf_u64 inc8 = inc * 8, inc16 = inc * 16;",
    "const tsf_u64 mid = phase + inc8, next = phase + inc16;",
    "const tsf_u64 next = phase + inc * (tsf_u64)(n - i < 8 ? n - i : 8);",
    "const float *direct = input + pos, *copied = seamBase + (tsf_u64)(pos - seamAt), *src = (pos >= seamAt ? copied : direct);",
    "const short *direct = input + pos, *copied = seamBase + (tsf_u64)(pos - seamAt), *src = (pos >= seamAt ? copied : direct);",
    "tsf_u64 half = (phase & 0xFFFFFFFFu) + 4 * inc;",
    "TSF_MEMCPY(&at[i], src + ((fr + (tsf_u64)i * inc) >> 32), 4);",
]

phase, inc = BitVecs("phase inc", 64)
start32, end32 = BitVecs("loopStart loopEnd", 32)
LOW = BitVecVal(0xFFFFFFFF, 64)
def u64(x): return ZeroExt(32, x)
def u32(x): return Extract(31, 0, x)
def n64(x): return BitVecVal(x, 64)
start, end = u64(start32), u64(end32)
wrap_at, length = (end + 1) << 32, u64(end32 - start32 + 1) << 32
def wrap(p): return If(UGE(p, wrap_at), p - length, p)

ONE = 1 << 32
KINDS = [ # wide, lowest and highest inc, shortest loopEnd - loopStart, lowest loopEnd
    ("pitch up to 1", 0, 1, ONE, 32, 24),
    ("pitch 1 to 2", 1, ONE + 1, 2 * ONE, 32, 24),
    ("pitch 2 to 8", 2, 2 * ONE + 1, 8 * ONE, 128, 72),
]

def allowed(low, high, shortest, lowest):
    return [ULT(start32, end32), UGE(end32 - start32, shortest), UGE(end32, lowest), ULT(end32, 1 << 31), # positions are ints elsewhere
            UGE(inc, low), ULE(inc, high), ULT(phase, wrap_at)]

failed = 0
def prove(name, assume, *claims):
    global failed
    s = Solver()
    s.set("timeout", 60000)
    s.add(assume)
    s.add(Not(And(*claims)))
    r = s.check()
    if r == unsat: return
    failed += 1
    print(f"  NOT PROVEN ({'z3 gave up' if r == unknown else 'there is a counterexample'}): {name}")
    if r == sat:
        m = s.model()
        value = lambda x: m.eval(x, model_completion=True).as_long()
        print(f"    loop {value(start32)} to {value(end32)}, phase {value(phase) / ONE:.9f}, pitch {value(inc) / ONE:.9f}")

def possible(assume, *also):
    s = Solver()
    s.add(assume)
    s.add(*also)
    return s.check() == sat

def prove_wraps(assume):
    for m in range(1, 17): # m samples further: 8 and 16 in the loop of pairs, 1 to 8 at the end
        after = phase + inc * m
        prove(f"wrap after {m}", assume, UGE(after, phase), ULT(wrap(after), wrap_at),              # no overflow, and a while would stop too
              Implies(UGE(after, wrap_at), UGE(wrap(after), start << 32)))                          # it does not go below the loop
    prove("wrap: 16 at once is 8 twice", assume, wrap(phase + inc * 16) == wrap(wrap(phase + inc * 8) + inc * 8))

def prove_groups(assume, wide, results):
    reach = 72 if wide == 2 else 24
    pos, seam_at = LShR(phase, 32), u64(end32 - (reach - 1))
    in_seam = UGE(pos, seam_at)
    prove("memory: the seam copy is made from inside of the sample", assume, UGE(end, reach - 1), ULE(start + reach - 1, end))
    def copied(k): return If(ULT(k, reach), seam_at + k, start + (k - reach)) # the sample that is at k of the seam copy
    frac, half = phase & LOW, (phase & LOW) + 4 * inc
    furthest = [n64(11)] if wide == 0 else [n64(8), LShR(half, 32) + 8] if wide == 1 else [] # the last sample a load touches, from src on
    for i in results:
        exact = frac + i * inc
        if wide == 2:
            at = LShR(exact, 32)
            rel = LShR(i * u32(inc) + u32(phase), 4)
            used = (at << 32) + (u64(rel & 0x0FFFFFFF) << 4)
            close = [used == exact & ~n64(15)]
            furthest.append(at + 1)
        else:
            upper = wide == 1 and i >= 4
            base = u32(LShR(half & LOW, 4)) if upper else u32(LShR(frac, 4))
            rel = (i - 4 if wide == 1 and i >= 4 else i) * u32(LShR(inc, 4)) + base
            idx = LShR(rel, 28)
            at = u64(idx) + (LShR(half, 32) if upper else 0)
            used = (at << 32) + (u64(rel & 0x0FFFFFFF) << 4)
            close = [ULE(used, exact), ULE(exact - used, 120), ULE(idx, 6 if wide == 1 else 7)] # idx: what the shuffles can reach
        prove(f"place of result {i}", assume, *close)
        there = pos + at
        want0 = If(UGT(there, end), there - (end - start + 1), there)
        want1 = If(want0 == end, start, want0 + 1)
        k = pos - seam_at + at
        prove(f"samples of result {i}", assume, ULE(want0, end),
              If(in_seam, And(copied(k) == want0, copied(k + 1) == want1, ULT(k + 1, 2 * reach)), And(there == want0, there + 1 == want1)))
    for f in furthest:
        prove("memory: what a group loads", assume, If(in_seam, ULT(pos - seam_at + f, 144), ULE(pos + f, end)))

PARTS = 5 # of every kind, to be done at the same time: the wraps, and the results by twos
def prove_part(job):
    kind, part = job
    name, wide, *limits = KINDS[kind]
    if part == 0: prove_wraps(allowed(*limits))
    else: prove_groups(allowed(*limits), wide, range(2 * part - 2, 2 * part))
    return failed

def main():
    global failed
    text = open(SOURCE).read()
    gone = [l for l in LINES if l not in text]
    for l in gone: print(f"{SOURCE} does not have this anymore, look if the proof still is about what it does:\n    {l}")
    if gone: return 2
    for name, wide, *limits in KINDS:
        if not possible(allowed(*limits)): print(f"{name}: nothing is allowed, that proves nothing"); return 2
    jobs = [(k, part) for k in range(len(KINDS)) for part in range(PARTS)]
    with ProcessPoolExecutor(min(6, len(jobs)), get_context("spawn")) as pool: results = list(pool.map(prove_part, jobs))
    for k, kind in enumerate(KINDS):
        bad = sum(r for r, job in zip(results, jobs) if job[0] == k)
        failed += bad
        if not bad: print(f"{kind[0]}: proven")
    # the limits are needed: with a little shorter loops, or a step of 32 samples, it does go wrong
    for name, wide, low, high, shortest, lowest in KINDS[1:]:
        short = shortest - 2
        if not possible(allowed(low, high, short, lowest), UGE(wrap(phase + inc * 16), wrap_at)): print(f"{name}: should fail with loops of {short + 1}, it does not"); failed += 1
        if not possible(allowed(low, high, shortest, lowest), UGE(wrap(phase + inc * 32), wrap_at)): print(f"{name}: should fail with 32 samples at once, it does not"); failed += 1
    if not failed: print("and it goes wrong as it should with loops 2 samples shorter, or 32 results at once")
    return failed > 0

if __name__ == "__main__": sys.exit(main())
