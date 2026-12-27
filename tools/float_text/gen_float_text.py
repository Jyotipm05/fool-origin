"""
Writes stdlib/core/float_text.fo: its code and the two tables of the Ryu algorithm, from ryu_model.py.

    python tools/float_text/gen_float_text.py           write the file
    python tools/float_text/gen_float_text.py --check   only say whether the file in the tree is what this script writes

Change the Fool code here, not in the .fo file, and check the model with ryu_model.py after changing the algorithm.
"""
import os, sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from ryu_model import INV, POW
TARGET = os.path.join(HERE, '..', '..', 'stdlib', 'core', 'float_text.fo')
M64 = (1 << 64) - 1
def table(name, values, what):
    lines = [f"/* {what} */", f"fn {name}(i: i32) -> u128 {{", "    match i {"]
    for i, v in enumerate(values):
        lines.append(f"        {i} => {{ return 0x{v:032X}; }}")
    lines += ["        _ => { return 0; }", "    }", "}", ""]
    return "\n".join(lines)
head = r'''/*
   core:float_text: the decimal digits of a double, for `format` (and anyone who writes numbers).

   `shortestDigits` gives the fewest digits that read back as the same double, the closest of them to the exact value: the Ryu
   algorithm (Ulf Adams, "Ryu: fast float-to-string conversion", PLDI 2018; reference code under Apache 2.0 / Boost 1.0), with its
   tables of 5^i and 2^k / 5^i at 125 bits. Two 64 x 64 -> 128-bit products per number.

   Generated: edit tools/float_text/gen_float_text.py and run it, not this file; tools/float_text/ryu_model.py checks the method.

   `exactDigits` gives every digit of the exact value (a double is m * 2^e, so it has a finite decimal expansion), for a fixed
   number of places, which must round the exact value, not the shortest digits: 1.005 is 1.00499999999999989..., so `{:.2}` is 1.00.
   `roundDigits` rounds such digits half to even, as C's printf and Rust do.
*/
#import string;
#import vec;

/* 64 x 64 -> 128 bits: the low half, and the high one in `hi` (one machine multiply). */
fn mul128(a: u64, b: u64, hi: &u64) -> u64 {
    const product = (a as u128) * (b as u128);
    *hi = (product >> 64) as u64;
    return product as u64;
}

/* (lo, hi) >> dist for 0 < dist < 64 */
fn shiftRight128(lo: u64, hi: u64, dist: i32) -> u64 {
    const d = dist as u64;
    return (hi << (64 - d)) | (lo >> d);
}

/* The three scaled bounds at once, (4m, 4m + 2, 4m - 1 - mm_shift) * mul >> j for a 128-bit `mul` (lo, hi), from two 64 x 64
   products instead of six: Ryu's way for machines without 128-bit integers. `m` has at most 55 bits. */
fn mulShiftAll(m: u64, mul_lo: u64, mul_hi: u64, j: i32, vp: &u64, vm: &u64, mm_shift: u64) -> u64 {
    const m2 = m << 1;
    var tmp: u64 = 0;
    const lo = mul128(m2, mul_lo, &tmp);
    var hi: u64 = 0;
    const mid = tmp + mul128(m2, mul_hi, &hi);
    if mid < tmp { hi = hi + 1; }

    const lo2 = lo + mul_lo;
    var mid2 = mid + mul_hi;
    if lo2 < lo { mid2 = mid2 + 1; }
    var hi2 = hi;
    if mid2 < mid { hi2 = hi2 + 1; }
    *vp = shiftRight128(mid2, hi2, j - 64 - 1);

    if mm_shift == 1 {
        const lo3 = lo - mul_lo;
        var mid3 = mid - mul_hi;
        if lo3 > lo { mid3 = mid3 - 1; }
        var hi3 = hi;
        if mid3 > mid { hi3 = hi3 - 1; }
        *vm = shiftRight128(mid3, hi3, j - 64 - 1);
    } else {
        const lo3 = lo + lo;
        var mid3 = mid + mid;
        if lo3 < lo { mid3 = mid3 + 1; }
        var hi3 = hi + hi;
        if mid3 < mid { hi3 = hi3 + 1; }
        const lo4 = lo3 - mul_lo;
        var mid4 = mid3 - mul_hi;
        if lo4 > lo3 { mid4 = mid4 - 1; }
        var hi4 = hi3;
        if mid4 > mid3 { hi4 = hi4 - 1; }
        *vm = shiftRight128(mid4, hi4, j - 64);
    }
    return shiftRight128(mid, hi, j - 64 - 1);
}

fn pow5bits(e: i32) -> i32 { return ((e * 1217359) >> 19) + 1; }   /* ceil(log2(5^e)), 1 for e = 0 */
fn log10Pow2(e: i32) -> i32 { return (e * 78913) >> 18; }           /* floor(log10(2^e)) */
fn log10Pow5(e: i32) -> i32 { return (e * 732923) >> 20; }          /* floor(log10(5^e)) */

fn pow5Factor(value: u64) -> i32 {
    var v = value;
    var count: i32 = 0;
    while v % 5 == 0 {
        v = v / 5;
        count = count + 1;
    }
    return count;
}

/* The shortest digits of the positive finite double with these bits (the sign bit clear, not zero): `digits * 10^exponent`. */
pkg fn shortestDigits(bits: u64, digits: &u64, exponent: &i32) {
    const mantissa = bits & 0xFFFFFFFFFFFFF;
    const biased = ((bits >> 52) & 0x7FF) as i32;
    var e2: i32 = 0;
    var m2: u64 = 0;
    if biased == 0 {
        e2 = 1 - 1023 - 52 - 2;
        m2 = mantissa;
    } else {
        e2 = biased - 1023 - 52 - 2;
        m2 = 0x10000000000000 | mantissa;
    }
    const accept = (m2 & 1) == 0;        /* the bounds of the interval read back as this double too: round half to even */
    const mv = 4 * m2;
    var mm_shift: u64 = 0;
    if mantissa != 0 || biased <= 1 { mm_shift = 1; }
    var vm_zeros = false;
    var vr_zeros = false;
    var vr: u64 = 0;
    var vp: u64 = 0;
    var vm: u64 = 0;
    var e10: i32 = 0;
    if e2 >= 0 {
        var q = log10Pow2(e2);
        if e2 > 3 { q = q - 1; }
        e10 = q;
        const k = 125 + pow5bits(q) - 1;
        const i = 0 - e2 + q + k;
        const mul = pow5InvSplit(q);
        const lo = mul as u64;
        const hi = (mul >> 64) as u64;
        vr = mulShiftAll(m2, lo, hi, i, &vp, &vm, mm_shift);
        if q <= 21 {
            if mv % 5 == 0 {
                vr_zeros = pow5Factor(mv) >= q;
            } else if accept {
                vm_zeros = pow5Factor(mv - 1 - mm_shift) >= q;
            } else if pow5Factor(mv + 2) >= q {
                vp = vp - 1;
            }
        }
    } else {
        var q = log10Pow5(0 - e2);
        if 0 - e2 > 1 { q = q - 1; }
        e10 = q + e2;
        const i = 0 - e2 - q;
        const k = pow5bits(i) - 125;
        const j = q - k;
        const mul = pow5Split(i);
        const lo = mul as u64;
        const hi = (mul >> 64) as u64;
        vr = mulShiftAll(m2, lo, hi, j, &vp, &vm, mm_shift);
        if q <= 1 {
            vr_zeros = true;
            if accept {
                vm_zeros = mm_shift == 1;
            } else {
                vp = vp - 1;
            }
        } else if q < 63 {
            const low_bits: u64 = 1;
            vr_zeros = (mv & ((low_bits << (q as u64)) - 1)) == 0;
        }
    }
    var removed: i32 = 0;
    var last: u64 = 0;
    var out: u64 = 0;
    if vm_zeros || vr_zeros {
        while vp / 10 > vm / 10 {
            vm_zeros = vm_zeros && vm % 10 == 0;
            vr_zeros = vr_zeros && last == 0;
            last = vr % 10;
            vr = vr / 10;
            vp = vp / 10;
            vm = vm / 10;
            removed = removed + 1;
        }
        if vm_zeros {
            while vm % 10 == 0 {
                vr_zeros = vr_zeros && last == 0;
                last = vr % 10;
                vr = vr / 10;
                vp = vp / 10;
                vm = vm / 10;
                removed = removed + 1;
            }
        }
        if vr_zeros && last == 5 && vr % 2 == 0 { last = 4; }   /* exactly half way: to the even one */
        out = vr;
        if (vr == vm && (!accept || !vm_zeros)) || last >= 5 { out = out + 1; }
    } else {
        var round_up = false;
        while vp / 100 > vm / 100 {   /* two digits a step while it can: short numbers drop many */
            const vr100 = vr / 100;
            round_up = vr - vr100 * 100 >= 50;
            vr = vr100;
            vp = vp / 100;
            vm = vm / 100;
            removed = removed + 2;
        }
        while vp / 10 > vm / 10 {
            round_up = vr % 10 >= 5;
            vr = vr / 10;
            vp = vp / 10;
            vm = vm / 10;
            removed = removed + 1;
        }
        out = vr;
        if vr == vm || round_up { out = out + 1; }
    }
    *digits = out;
    *exponent = e10 + removed;
}

/* The decimal text of the big number `limbs` (32-bit limbs, lowest first; consumed) appended to `out`. */
fn appendBig(limbs: &Vec<u32>, out: &String) {
    const start = out.len();
    var count = limbs.len();
    while count > 0 && limbs.get(count - 1) == 0 { count = count - 1; }
    if count == 0 {
        out.push('0');
        return;
    }
    while count > 0 {
        /* divide by 10^9: the remainder is the next nine digits from the end */
        var rest: u64 = 0;
        var i = count;
        while i > 0 {
            i = i - 1;
            const cur = (rest << 32) | (limbs.get(i) as u64);
            limbs.set(i, (cur / 1000000000) as u32);
            rest = cur % 1000000000;
        }
        while count > 0 && limbs.get(count - 1) == 0 { count = count - 1; }
        var k: i32 = 0;
        while k < 9 && (count > 0 || rest != 0) {
            out.push((48 + rest % 10) as char8);
            rest = rest / 10;
            k = k + 1;
        }
    }
    var a = start;
    var b = out.len() - 1;
    while a < b {   /* the digits came last first */
        const unit = out[a];
        out[a] = out[b];
        out[b] = unit;
        a = a + 1;
        b = b - 1;
    }
}

/* limbs = limbs * factor */
fn mulSmall(limbs: &Vec<u32>, factor: u32) {
    var carry: u64 = 0;
    var i: usize = 0;
    const n = limbs.len();
    while i < n {
        const cur = (limbs.get(i) as u64) * (factor as u64) + carry;
        limbs.set(i, (cur & 0xFFFFFFFF) as u32);
        carry = cur >> 32;
        i = i + 1;
    }
    if carry != 0 { limbs.push(carry as u32); }
}

/* Every digit of the exact value of the positive finite double with these bits, without leading or trailing zeros, into
   `digits` (replaced); the result is the decimal exponent of the first digit: the value is d.ddd * 10^result. Zero gives "0", 0. */
pkg fn exactDigits(bits: u64, digits: &String) -> i32 {
    digits.clear();
    const mantissa = bits & 0xFFFFFFFFFFFFF;
    const biased = ((bits >> 52) & 0x7FF) as i32;
    var m: u64 = mantissa;
    var e2: i32 = 1 - 1075;
    if biased != 0 {
        m = m | 0x10000000000000;
        e2 = biased - 1075;
    }
    if m == 0 {
        digits.push('0');
        return 0;
    }
    while (m & 1) == 0 {   /* fewer factors of 2: smaller numbers below */
        m = m >> 1;
        e2 = e2 + 1;
    }
    var limbs: Vec<u32> = Vec<u32>::create();
    var e10: i32 = 0;
    if e2 >= 0 {
        /* m * 2^e2: whole zero limbs below, then the rest of the shift */
        var whole = e2 / 32;
        while whole > 0 {
            limbs.push(0);
            whole = whole - 1;
        }
        limbs.push((m & 0xFFFFFFFF) as u32);
        limbs.push((m >> 32) as u32);
        const shift = e2 % 32;
        const one: u32 = 1;
        if shift > 0 { mulSmall(&limbs, one << (shift as u32)); }
    } else {
        limbs.push((m & 0xFFFFFFFF) as u32);
        limbs.push((m >> 32) as u32);
        /* m * 2^e2 = m * 5^-e2 / 10^-e2 */
        var five = 0 - e2;
        while five >= 13 {
            mulSmall(&limbs, 1220703125);   /* 5^13 */
            five = five - 13;
        }
        var rest: u32 = 1;
        while five > 0 {
            rest = rest * 5;
            five = five - 1;
        }
        if rest != 1 { mulSmall(&limbs, rest); }
        e10 = e2;
    }
    appendBig(&limbs, digits);
    var n = digits.len();
    while n > 1 && digits.asView().bytes[n - 1] == '0' {
        n = n - 1;
        e10 = e10 + 1;
    }
    digits.truncate(n);
    return e10 + (n as i32) - 1;
}

/* Keeps the first `keep` digits of `digits` (exact digits, the first one at 10^exponent), rounded half to even; the result is
   the new exponent (one more when 9.99 became 10). `keep` <= 0 rounds to a digit before the first: "0" or "1". */
pkg fn roundDigits(digits: &String, keep: i32, exponent: i32) -> i32 {
    const n = digits.len() as i32;
    if keep >= n { return exponent; }
    const view = digits.asView();
    var up = false;
    if keep < 0 {
        up = false;
    } else {
        const next = view.bytes[keep as usize];
        if next > '5' {
            up = true;
        } else if next == '5' {
            var more = false;   /* anything after the 5: above half way */
            var i = keep + 1;
            while i < n {
                if view.bytes[i as usize] != '0' { more = true; }
                i = i + 1;
            }
            if more {
                up = true;
            } else if keep == 0 {
                up = false;   /* 0.5 of the unit before: to the even 0 */
            } else {
                up = ((view.bytes[(keep - 1) as usize] as u32) & 1) == 1;
            }
        }
    }
    if keep <= 0 {
        digits.clear();
        if up {
            digits.push('1');
            return exponent + 1 - keep;
        }
        digits.push('0');
        return 0;   /* zero */
    }
    digits.truncate(keep as usize);
    if !up { return exponent; }
    var i = keep;
    while i > 0 {
        i = i - 1;
        const d = digits.asView().bytes[i as usize];
        if d != '9' {
            digits[i as usize] = ((d as u32) + 1) as char8;
            return exponent;
        }
        digits[i as usize] = '0';
    }
    digits.clear();   /* 99..9 + 1 */
    digits.push('1');
    return exponent + 1;
}

'''
code = head + table("pow5InvSplit", INV, "2^(bits(5^i) - 1 + 125) / 5^i + 1, for 0 <= i < 342") + "\n" + \
       table("pow5Split", POW, "5^i scaled to 125 bits, for 0 <= i < 326")
if '--check' in sys.argv[1:]:
    with open(TARGET, encoding='utf-8', newline='') as f:
        same = f.read() == code.replace('\n', '\r\n')
    print('float_text.fo is up to date' if same else 'float_text.fo differs from what this script writes')
    sys.exit(0 if same else 1)
with open(TARGET, 'w', encoding='utf-8', newline='\r\n') as f:
    f.write(code)
