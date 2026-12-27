"""
Reference model of Ryu (Ulf Adams, "Ryu: fast float-to-string conversion", PLDI 2018) for stdlib/core/float_text.fo.

It builds the 125-bit tables the Fool code uses (INV: 2^k / 5^i, POW: 5^i) and computes the shortest digits of a double the same way
the Fool code does, with Python's exact integers. Run it alone to check the model against Python's own repr() (which gives the
shortest text that reads back) on random and decimal-looking doubles:

    python tools/float_text/ryu_model.py [count]
"""
import struct, random, sys
M64 = (1 << 64) - 1
INV_BITS = 125; POW_BITS = 125
def pow5bits(e): return ((e * 1217359) >> 19) + 1
def log10pow2(e): return (e * 78913) >> 18
def log10pow5(e): return (e * 732923) >> 20
INV = []
for i in range(342):
    p = 5 ** i; j = p.bit_length() - 1 + INV_BITS
    INV.append((1 << j) // p + 1)
POW = []
for i in range(326):
    p = 5 ** i; j = p.bit_length() - POW_BITS
    POW.append(p >> j if j >= 0 else p << -j)
def mulshift(m, mul, j):   # mul: 128-bit, split in two 64-bit halves as the Fool code will do
    lo, hi = mul & M64, mul >> 64
    b0 = m * lo; b2 = m * hi
    return (((b0 >> 64) + b2) >> (j - 64)) & M64
def pow5factor(v):
    c = 0
    while v % 5 == 0: v //= 5; c += 1
    return c
def d2d(bits):
    mant = bits & ((1 << 52) - 1); exp = (bits >> 52) & 0x7FF
    if exp == 0: e2 = 1 - 1023 - 52 - 2; m2 = mant
    else: e2 = exp - 1023 - 52 - 2; m2 = (1 << 52) | mant
    even = (m2 & 1) == 0; accept = even
    mv = 4 * m2
    mmshift = 1 if (mant != 0 or exp <= 1) else 0
    vmtz = vrtz = False
    if e2 >= 0:
        q = log10pow2(e2) - (1 if e2 > 3 else 0)
        e10 = q
        k = INV_BITS + pow5bits(q) - 1
        i = -e2 + q + k
        vr = mulshift(4 * m2, INV[q], i); vp = mulshift(4 * m2 + 2, INV[q], i); vm = mulshift(4 * m2 - 1 - mmshift, INV[q], i)
        if q <= 21:
            if mv % 5 == 0: vrtz = pow5factor(mv) >= q
            elif accept: vmtz = pow5factor(mv - 1 - mmshift) >= q
            else: vp -= 1 if pow5factor(mv + 2) >= q else 0
    else:
        q = log10pow5(-e2) - (1 if -e2 > 1 else 0)
        e10 = q + e2
        i = -e2 - q
        k = pow5bits(i) - POW_BITS
        j = q - k
        vr = mulshift(4 * m2, POW[i], j); vp = mulshift(4 * m2 + 2, POW[i], j); vm = mulshift(4 * m2 - 1 - mmshift, POW[i], j)
        if q <= 1:
            vrtz = True
            if accept: vmtz = mmshift == 1
            else: vp -= 1
        elif q < 63:
            vrtz = (mv & ((1 << q) - 1)) == 0
    removed = 0; last = 0
    if vmtz or vrtz:
        while vp // 10 > vm // 10:
            vmtz = vmtz and vm % 10 == 0
            vrtz = vrtz and last == 0
            last = vr % 10; vr //= 10; vp //= 10; vm //= 10; removed += 1
        if vmtz:
            while vm % 10 == 0:
                vrtz = vrtz and last == 0
                last = vr % 10; vr //= 10; vp //= 10; vm //= 10; removed += 1
        if vrtz and last == 5 and vr % 2 == 0: last = 4
        out = vr + (1 if ((vr == vm and (not accept or not vmtz)) or last >= 5) else 0)
    else:
        roundup = False
        while vp // 100 > vm // 100:
            roundup = vr % 100 >= 50
            vr //= 100; vp //= 100; vm //= 100; removed += 2
        while vp // 10 > vm // 10:
            roundup = vr % 10 >= 5
            vr //= 10; vp //= 10; vm //= 10; removed += 1
        out = vr + (1 if (vr == vm or roundup) else 0)
    return out, e10 + removed
def check(bits):
    v = struct.unpack('<d', struct.pack('<Q', bits))[0]
    if v != v or v in (float('inf'), float('-inf')) or v == 0: return True
    d, e = d2d(bits & ~(1 << 63))
    r = repr(abs(v)); mant, _, ex = r.partition('e')
    digits = mant.replace('.', '').lstrip('0'); ex = int(ex) if ex else 0
    if '.' in mant: ex -= len(mant.split('.')[1])
    t = digits.rstrip('0'); ex += len(digits) - len(t)
    ok = (str(d) == t and e == ex)
    if not ok: print('MISMATCH', bits, repr(v), d, e)
    return ok
if __name__ == '__main__':
    rnd = random.Random(1); bad = 0
    special = [1, 2, 0x000FFFFFFFFFFFFF, 0x0010000000000000, 0x7FEFFFFFFFFFFFFF, 0x3FF0000000000000, 0x4340000000000000]
    special += [struct.unpack('<Q', struct.pack('<d', x))[0] for x in [0.1, 0.3, 1e23, 5e-324, 9007199254740993.0, 1.5, 123456.0, 2**60, 1e21, 1e22]]
    for b in special: bad += not check(b)
    for _ in range(int(sys.argv[1]) if len(sys.argv) > 1 else 300000): bad += not check(rnd.getrandbits(64))
    for _ in range(100000): bad += not check(struct.unpack('<Q', struct.pack('<d', rnd.random() * 10 ** rnd.randint(-20, 20)))[0])
    for _ in range(50000): bad += not check(struct.unpack('<Q', struct.pack('<d', float(rnd.randint(1, 10**rnd.randint(1, 18)))))[0])
    print('mismatches:', bad)
