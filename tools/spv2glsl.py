#!/usr/bin/env python3
"""GoW's shaders, as the Android port translated them to SPIR-V (one file per GXP program, named by its hash), as GLSL
that xsdk's shader compiler (xost: SPIR-V to Xenos microcode) takes.

The Android port's translation keeps the Vita's register file as it is: the USSE's half registers packed two to a
32-bit word (PackHalf2x16 / UnpackHalf2x16 and bit ors of their lanes), the uniforms as words of a storage buffer, the
bone matrices read at a byte offset worked out with integer and bit operations. Xenos has neither bit operations nor
storage buffers. Here each value is followed symbolically: a packed word is its two halves, an or of lanes picks the
lane that isn't zero, the bone offset's bit fields become the integer index they hold; the uniforms are a uniform
block of vec4s (word n is u[n / 4][n % 4]), the dynamically indexed reads the same block at a run-time index. What it
can't follow raises Unsupported, and the shader stays on the runtime's own path.

The shaders are game data (derived from the user's own copy): they're converted beside the game, never kept here.
usage: spv2glsl.py <in.spv or in.dis> [out.glsl]
"""
import re
import struct
import subprocess
import sys


class Unsupported(Exception):
    pass


def disassemble(path):
    if path.endswith(".dis"):
        return open(path).read()
    return subprocess.run(["spirv-dis", "--raw-id", path], capture_output=True, text=True, check=True).stdout


def f32(bits):
    return struct.unpack("<f", struct.pack("<I", bits & 0xFFFFFFFF))[0]


def half_to_float(h):
    s = -1.0 if h & 0x8000 else 1.0
    e = (h >> 10) & 31
    m = h & 1023
    if e == 0:
        return s * m * 2.0 ** -24
    if e == 31:
        return s * 65504.0
    return s * (1 + m / 1024.0) * 2.0 ** (e - 15)


def flit(v):
    if v != v or abs(v) > 1e30:
        v = 0.0
    s = repr(float(v))
    if "e" in s or "E" in s:
        s = "%.9e" % v
    return s


# symbolic values
class F:  # a float expression
    def __init__(self, e, const=None):
        self.e, self.const = e, const


class P:  # a 32-bit word holding two halves (each F)
    def __init__(self, lo, hi):
        self.lo, self.hi = lo, hi


class V:  # a vector of components (each F, or B)
    def __init__(self, comps):
        self.c = comps


class B:  # a bool expression
    def __init__(self, e):
        self.e = e


class I:  # an integer: bit fields (src expr, src_lo, dst_lo, width), or an int expression (expr)
    def __init__(self, fields=None, expr=None, const=None):
        self.fields, self.expr, self.const = fields, expr, const


ZERO = F("0.0", 0.0)
DYNAMIC_VECS = 128  # the uniform block's registers when it's read at a run-time index (the bones)


def is_zero(f):
    return isinstance(f, F) and f.const == 0.0


class Lifter:
    def __init__(self, text):
        self.text = text
        self.names, self.types, self.consts, self.decor, self.vars = {}, {}, {}, {}, {}
        self.float_text = {}
        self.ptr_target = {}
        self.out = []
        self.vals = {}
        self.n_uniform_words = 0
        self.uniform_vars = set()
        self.memory_vars = set()
        self.stage = None
        self.inputs, self.outputs, self.samplers = {}, {}, {}
        self.parse()

    def parse(self):
        lines = self.text.split("\n")
        self.body = []
        in_body = False
        for l in lines:
            s = l.strip()
            if not s or s.startswith(";"):
                continue
            m = re.match(r'OpName %(\d+) "([^"]*)"', s)
            if m:
                self.names[m.group(1)] = m.group(2)
                continue
            m = re.match(r"OpEntryPoint (\w+)", s)
            if m:
                self.stage = m.group(1)
                continue
            m = re.match(r"OpDecorate %(\d+) (\w+)(?: (\S+))?", s)
            if m:
                self.decor.setdefault(m.group(1), {})[m.group(2)] = m.group(3)
                continue
            m = re.match(r"%(\d+) = (\w+)\s*(.*)", s)
            op_line = m
            if op_line:
                rid, op, rest = m.groups()
                args = rest.split()
                if op == "OpFunction":
                    in_body = True
                if in_body:
                    self.body.append((rid, op, args))
                    continue
                if op.startswith("OpType"):
                    self.types[rid] = (op, args)
                elif op == "OpConstant":
                    # spirv-dis writes a float constant as a decimal or a hex float
                    tv = args[1]
                    try:
                        self.float_text[rid] = float.fromhex(tv) if "p" in tv.lower() else float(tv)
                    except ValueError:
                        self.float_text[rid] = 0.0
                    self.consts[rid] = (args[0], int(args[1], 0) if re.match(r"^-?(0x)?[0-9a-fA-F]+$", args[1]) else args[1])
                elif op == "OpConstantComposite":
                    self.consts[rid] = (args[0], ("comp", [a[1:] for a in args[1:]]))
                elif op == "OpConstantNull":
                    self.consts[rid] = (args[0], 0)
                elif op in ("OpConstantTrue", "OpConstantFalse"):
                    self.consts[rid] = (args[0], op == "OpConstantTrue")
                elif op == "OpVariable":
                    self.vars[rid] = (args[0][1:], args[1])
                continue
            if in_body:
                self.body.append((None, s.split()[0], s.split()[1:]))
        # pointer types
        for rid, (op, args) in self.types.items():
            if op == "OpTypePointer":
                self.ptr_target[rid] = (args[0], args[1][1:])

    # type helpers
    def tkind(self, tid):
        op, args = self.types[tid]
        if op == "OpTypeFloat":
            return "f"
        if op == "OpTypeInt":
            return "i"
        if op == "OpTypeBool":
            return "b"
        if op == "OpTypeVector":
            return "v" + self.tkind(args[0][1:]) + args[1]
        return op

    def const_val(self, rid):
        tid, v = self.consts[rid]
        k = self.tkind(tid[1:])
        if isinstance(v, tuple):
            comps = [self.const_val(c) for c in v[1]]
            return V(comps)
        if k == "f":
            fv = self.float_text.get(rid, 0.0)  # (OpConstantNull: 0)
            return F(flit(fv), fv)
        if k == "i":
            return I(expr=str(v), const=v if isinstance(v, int) else 0)
        if k == "b":
            return B("true" if v else "false")
        raise Unsupported("constant of " + k)

    def val(self, rid):
        if rid in self.vals:
            return self.vals[rid]
        if rid in self.consts:
            return self.const_val(rid)
        raise Unsupported("value %%%s before its definition" % rid)

    def emit(self, line):
        self.out.append("\t" + line)

    def name_f(self, rid, e):
        """a float SSA value as a named temporary"""
        n = "v" + rid
        self.emit("float %s = %s;" % (n, e))
        return F(n)

    def ival(self, x):
        """an integer value as an int expression"""
        if isinstance(x, I):
            if x.expr is not None:
                return x.expr
            terms = []
            for src, slo, dlo, w in x.fields:
                t = src
                if slo:
                    t = "(%s >> %d)" % (t, slo)
                if w < 32:
                    # the fields GoW's shaders hold are small, positive values: no masking needed (Xenos can't)
                    pass
                if dlo:
                    t = "(%s * %d)" % (t, 1 << dlo)
                terms.append(t)
            return "(" + " + ".join(terms) + ")" if terms else "0"
        raise Unsupported("int of %s" % type(x).__name__)

    def as_fields(self, x):
        if isinstance(x, I):
            if x.fields is not None:
                return x.fields
            if x.const is not None and x.expr is not None and re.match(r"^-?\d+$", x.expr):
                return [("CONST%d" % x.const, 0, 0, 32)] if x.const else []
            return [(x.expr, 0, 0, 32)]
        raise Unsupported("bits of " + type(x).__name__)

    def lift(self):
        cur_if = None
        skip_until = None
        labels_kill = set()
        # find blocks that are just OpKill
        prev_label = None
        for rid, op, args in self.body:
            if op == "OpLabel":
                prev_label = rid
            elif op == "OpKill":
                labels_kill.add(prev_label)
        pending_cond = None
        in_kill_block = False
        for rid, op, args in self.body:
            a = [x[1:] if x.startswith("%") else x for x in args]
            if op in ("OpFunction", "OpFunctionEnd", "OpReturn", "OpSelectionMerge"):
                continue
            if op == "OpLabel":
                in_kill_block = rid in labels_kill
                continue
            if op == "OpBranchConditional":
                cond, t, f = a[0], a[1], a[2]
                c = self.val(cond)
                if t in labels_kill:
                    self.emit("if (%s) discard;" % c.e)
                elif f in labels_kill:
                    self.emit("if (!(%s)) discard;" % c.e)
                else:
                    raise Unsupported("a branch other than a discard")
                continue
            if op == "OpKill":
                continue
            if op == "OpBranch":
                continue
            if in_kill_block:
                raise Unsupported("work before a discard")
            if op == "OpStore":
                self.store(a[0], self.val(a[1]))
                continue
            if rid is None:
                raise Unsupported(op)
            tid = a[0]
            res = self.instr(rid, op, tid, a[1:])
            self.vals[rid] = res
        return self.finish()

    def comp(self, x, i):
        if isinstance(x, V):
            return x.c[i]
        raise Unsupported("component of " + type(x).__name__)

    def instr(self, rid, op, tid, a):
        k = self.tkind(tid) if tid in self.types else None
        if op == "OpVariable":
            return None
        if op == "OpLoad":
            return self.load(a[0], tid)
        if op == "OpAccessChain":
            return ("chain", a[0], a[1:])
        if op == "OpCompositeExtract":
            x = self.val(a[0])
            idx = [int(i) for i in a[1:]]
            for i in idx:
                x = self.comp(x, i)
            return x
        if op == "OpCompositeConstruct":
            comps = []
            for x in a:
                v = self.val(x)
                comps.extend(v.c if isinstance(v, V) else [v])
            return V(comps)
        if op == "OpVectorShuffle":
            v1, v2 = self.val(a[0]), self.val(a[1])
            allc = v1.c + v2.c
            return V([allc[int(i)] for i in a[2:]])
        if op == "OpExtInst":
            name = a[1]
            ops = [self.val(x) for x in a[2:]]
            if name == "PackHalf2x16":
                return P(ops[0].c[0], ops[0].c[1])
            if name == "UnpackHalf2x16":
                p = ops[0]
                if isinstance(p, P):
                    return V([p.lo, p.hi])
                if isinstance(p, I) and p.const is not None:
                    c = p.const & 0xFFFFFFFF
                    return V([F(flit(half_to_float(c & 0xFFFF)), half_to_float(c & 0xFFFF)),
                              F(flit(half_to_float(c >> 16)), half_to_float(c >> 16))])
                if isinstance(p, I) and getattr(p, "float_of", None) is not None:
                    # a float's own bits read as two halves (GoW II's afterimage, c2bb74094f062de0: a register
                    # reused across a 32-bit value and a half pair); written out only if a lane is used
                    e = self.fexpr(p.float_of)
                    return V([F("unpackHalf2x16(floatBitsToUint(%s)).x" % e, None),
                              F("unpackHalf2x16(floatBitsToUint(%s)).y" % e, None)])
                raise Unsupported("unpack of " + type(p).__name__)
            fn = {"Fma": None, "FMax": "max", "FMin": "min", "Pow": "pow", "FMix": "mix", "FClamp": "clamp",
                  "InverseSqrt": "inversesqrt", "Sqrt": "sqrt", "Floor": "floor", "SmoothStep": "smoothstep",
                  "Exp2": "exp2", "Log2": "log2", "FAbs": "abs", "Fract": "fract", "Normalize": "normalize",
                  "Exp": "exp", "Log": "log", "Sin": "sin", "Cos": "cos", "Step": "step", "Trunc": "trunc",
                  "Round": "round", "FSign": "sign"}.get(name, "?")
            if fn == "?":
                raise Unsupported("ext " + name)
            if k != "f":
                raise Unsupported("ext %s on %s" % (name, k))
            es = [self.fexpr(o) for o in ops]
            if name == "Fma":
                return self.name_f(rid, "%s * %s + %s" % tuple(es))
            return self.name_f(rid, "%s(%s)" % (fn, ", ".join(es)))
        if op in ("OpFMul", "OpFAdd", "OpFSub", "OpFDiv"):
            if k != "f":
                raise Unsupported(op + " on " + str(k))
            x, y = self.fexpr(self.val(a[0])), self.fexpr(self.val(a[1]))
            sym = {"OpFMul": "*", "OpFAdd": "+", "OpFSub": "-", "OpFDiv": "/"}[op]
            return self.name_f(rid, "%s %s %s" % (x, sym, y))
        if op == "OpFNegate":
            if k != "f":
                raise Unsupported("negate of " + str(k))
            return self.name_f(rid, "-%s" % self.fexpr(self.val(a[0])))
        if op in ("OpDPdx", "OpDPdy"):
            if k != "f":
                raise Unsupported("derivative of " + str(k))
            return self.name_f(rid, "%s(%s)" % ("dFdx" if op == "OpDPdx" else "dFdy", self.fexpr(self.val(a[0]))))
        if op in ("OpFOrdEqual", "OpFOrdLessThan", "OpFOrdGreaterThanEqual", "OpFOrdNotEqual", "OpFOrdGreaterThan",
                  "OpFOrdLessThanEqual", "OpFUnordNotEqual"):
            sym = {"OpFOrdEqual": "==", "OpFOrdLessThan": "<", "OpFOrdGreaterThanEqual": ">=", "OpFOrdNotEqual": "!=",
                   "OpFOrdGreaterThan": ">", "OpFOrdLessThanEqual": "<=", "OpFUnordNotEqual": "!="}[op]
            n = "b" + rid
            self.emit("bool %s = %s %s %s;" % (n, self.fexpr(self.val(a[0])), sym, self.fexpr(self.val(a[1]))))
            return B(n)
        if op == "OpSelect":
            c = self.val(a[0])
            x, y = self.val(a[1]), self.val(a[2])
            if k == "f":
                # a denormal constant (an integer's bits, a flag the program tests against 0) as 1.0: Xenos flushes
                # denormals to 0, and the test would always see 0
                def flag(v):
                    if isinstance(v, F) and v.const is not None and v.const != 0.0 and abs(v.const) < 1e-37:
                        return F("1.0", 1.0)
                    return v
                return self.name_f(rid, "%s ? %s : %s" % (c.e, self.fexpr(flag(x)), self.fexpr(flag(y))))
            raise Unsupported("select of " + str(k))
        if op == "OpBitcast":
            x = self.val(a[0])
            if isinstance(x, I) and k == "f" and getattr(x, "float_of", None) is not None:
                return x.float_of  # a float's bits come back as the float
            if isinstance(x, (P, I)):
                return x
            if isinstance(x, F):
                if k == "f":
                    return x
                if x.const is not None:
                    bits = struct.unpack("<I", struct.pack("<f", x.const))[0]
                    return I(expr=str(bits), const=bits)
                # a float's bits as an int: kept as the float (an or with 0 and back), or a field to be masked away
                i = I(fields=[("BITS(%s)" % x.e, 0, 0, 32)])
                i.float_of = x
                return i
            raise Unsupported("bitcast of " + type(x).__name__)
        if op == "OpConvertFToU" or op == "OpConvertFToS":
            x = self.val(a[0])
            return I(fields=[("int(%s)" % self.fexpr(x), 0, 0, 16)])
        if op in ("OpConvertUToF", "OpConvertSToF"):
            return self.name_f(rid, "float(%s)" % self.ival(self.val(a[0])))
        if op == "OpBitwiseOr":
            x, y = self.val(a[0]), self.val(a[1])
            if isinstance(y, I) and y.const == 0:
                return x
            if isinstance(x, I) and x.const == 0:
                return y
            if isinstance(x, P) or isinstance(y, P):
                return self.or_packed(x, y)
            fx, fy = self.as_fields(x), self.as_fields(y)
            for f in fx + fy:
                if f[0].startswith("CONST"):
                    raise Unsupported("or with a constant integer")
            return I(fields=fx + fy)
        if op == "OpBitwiseAnd":
            x, y = self.val(a[0]), self.val(a[1])
            if isinstance(y, I) and y.const is not None and not isinstance(x, P):
                return self.and_mask(x, y.const & 0xFFFFFFFF)
            if isinstance(x, P) and isinstance(y, I) and y.const is not None:
                m = y.const & 0xFFFFFFFF
                lo = x.lo if (m & 0xFFFF) == 0xFFFF else (ZERO if (m & 0xFFFF) == 0 else None)
                hi = x.hi if (m >> 16) == 0xFFFF else (ZERO if (m >> 16) == 0 else None)
                if lo is None or hi is None:
                    raise Unsupported("and of a packed word with a partial mask")
                return P(lo, hi)
            raise Unsupported("and")
        if op in ("OpShiftLeftLogical", "OpShiftRightLogical", "OpShiftRightArithmetic"):
            x, y = self.val(a[0]), self.val(a[1])
            if not (isinstance(y, I) and y.const is not None):
                raise Unsupported("shift by data")
            sh = y.const
            if isinstance(x, I) and x.fields is None:
                e = self.ival(x)
                if op == "OpShiftLeftLogical":
                    return I(expr="(%s * %d)" % (e, 1 << sh))
                return I(expr="(%s / %d)" % (e, 1 << sh) if sh else e)
            fields = self.as_fields(x)
            out = []
            for src, slo, dlo, w in fields:
                if op == "OpShiftLeftLogical":
                    nd = dlo + sh
                    if nd >= 32:
                        continue
                    w = min(w, 32 - nd)
                    out.append((src, slo, nd, w))
                else:
                    nd = dlo - sh
                    if nd < 0:
                        cut = -nd
                        if cut >= w:
                            continue
                        out.append((src, slo + cut, 0, w - cut))
                    else:
                        out.append((src, slo, nd, w))
            return I(fields=out)
        if op in ("OpIMul", "OpIAdd", "OpISub"):
            x, y = self.val(a[0]), self.val(a[1])
            sym = {"OpIMul": "*", "OpIAdd": "+", "OpISub": "-"}[op]
            for f in (self.as_fields(x) if isinstance(x, I) and x.fields else []):
                if f[0].startswith("BITS("):
                    raise Unsupported("arithmetic on a float's bits")
            return I(expr="(%s %s %s)" % (self.ival(x), sym, self.ival(y)))
        if op in ("OpLogicalAnd", "OpLogicalOr", "OpLogicalNot"):
            if op == "OpLogicalNot":
                return B("(!%s)" % self.val(a[0]).e)
            return B("(%s %s %s)" % (self.val(a[0]).e, "&&" if op == "OpLogicalAnd" else "||", self.val(a[1]).e))
        if op == "OpImageSampleImplicitLod":
            si = self.val(a[0])
            coord = self.val(a[1])
            if not (isinstance(si, tuple) and si[0] == "sampler"):
                raise Unsupported("sample of an image not loaded from a sampler")
            cs = [self.fexpr(c) for c in coord.c[:2]]
            n = "t" + rid
            self.emit("vec4 %s = texture(%s, vec2(%s, %s));" % (n, si[1], cs[0], cs[1]))
            return V([F(n + ".x"), F(n + ".y"), F(n + ".z"), F(n + ".w")])
        if op == "OpPhi":
            raise Unsupported("phi")
        raise Unsupported(op)

    def and_mask(self, x, m):
        # a run of bits
        if m == 0:
            return I(fields=[])
        lo = (m & -m).bit_length() - 1
        hi = m.bit_length()
        if m != ((1 << hi) - 1) ^ ((1 << lo) - 1):
            raise Unsupported("and with bits that aren't a run")
        out = []
        for src, slo, dlo, w in self.as_fields(x):
            a0, a1 = max(dlo, lo), min(dlo + w, hi)
            if a0 >= a1:
                continue
            out.append((src, slo + (a0 - dlo), a0, a1 - a0))
        return I(fields=out)

    def or_packed(self, x, y):
        def lanes(v):
            if isinstance(v, P):
                return v.lo, v.hi
            if isinstance(v, I) and v.const is not None:
                c = v.const & 0xFFFFFFFF
                lo = ZERO if not (c & 0xFFFF) else F(flit(half_to_float(c & 0xFFFF)), half_to_float(c & 0xFFFF))
                hi = ZERO if not (c >> 16) else F(flit(half_to_float(c >> 16)), half_to_float(c >> 16))
                return lo, hi
            raise Unsupported("or of a packed word with " + type(v).__name__)
        (xl, xh), (yl, yh) = lanes(x), lanes(y)

        def pick(p, q):
            if is_zero(p):
                return q
            if is_zero(q):
                return p
            raise Unsupported("or of two lanes neither zero")
        return P(pick(xl, yl), pick(xh, yh))

    def fexpr(self, x):
        if isinstance(x, F):
            return x.e
        if isinstance(x, P):
            raise Unsupported("a packed word used as a float")
        if isinstance(x, I):
            raise Unsupported("an int used as a float")
        raise Unsupported("float of " + type(x).__name__)

    def load(self, ptr, tid):
        if ptr in self.vars:
            vt, sc = self.vars[ptr]
            name = self.names.get(ptr, "x" + ptr)
            if sc == "Input":
                loc = int(self.decor.get(ptr, {}).get("Location", 0))
                k = self.tkind(tid)
                self.inputs[loc] = k
                n = "in%d" % loc
                return V([F(n + "." + c) for c in "xyzw"[: int(k[2:]) if k.startswith("v") else 1]]) if k.startswith("v") else F(n)
            if sc == "UniformConstant":
                d = self.decor.get(ptr, {})
                b = int(d.get("Binding", 0))
                self.samplers[b] = int(d.get("DescriptorSet", 0))
                return ("sampler", "s%d" % b)
            raise Unsupported("load of a %s variable" % sc)
        chain = self.vals.get(ptr)
        if isinstance(chain, tuple) and chain[0] == "chain":
            base, idx = chain[1], chain[2]
            vt, sc = self.vars[base]
            if sc != "StorageBuffer" and sc != "Uniform":
                raise Unsupported("chain into " + sc)
            last = self.val(idx[-1])
            kind = self.tkind(tid)
            if isinstance(last, I) and last.const is not None and last.expr is not None and re.match(r"^\d+$", last.expr):
                w = last.const
                self.n_uniform_words = max(self.n_uniform_words, w + 1)
                e = "u[%d].%s" % (w >> 2, "xyzw"[w & 3])
            else:
                # a run-time word index: base * 4 + k, the base a bone's first word
                ie = self.ival(last)
                m = re.match(r"^\((.*) \+ (\d+)\)$", ie)
                basee, k = (m.group(1), int(m.group(2))) if m else (ie, 0)
                self.dynamic = True
                # worked out in floats (int(x) as floor(x), the literals as floats: exact for these small values) and
                # kept inside the block: a register past it (a bone index out of range) is a read past the constants,
                # which lost X360 Mobile's GPU
                fb = re.sub(r"\bint\(", "floor(", basee)
                fb = re.sub(r"(?<![\w.])(\d+)(?![\w.])", r"\1.0", fb)
                # the bones don't always start on a register: the programs that turn an enemy to stone keep
                # g_frozeneffectamount (2 words) before g_transforms, from word 58, so each matrix begins at a
                # register's z. The words past the register go to the components (dropping them, as this did, read
                # every matrix two words early: Medusa's victims vanished)
                r = self.base_remainder(basee)
                if r:
                    k += r
                    fb = "%s - %d.0" % (fb, r)
                e = "u[int(clamp((%s) / 4.0, 0.0, %d.0)) + %d].%s" % (fb, DYNAMIC_VECS - (5 if r else 4), k >> 2,
                                                                      "xyzw"[k & 3])
            if kind == "f":
                return F(e)
            if kind == "i":
                return F(e)  # a word read as an int, bitcast to a float next (the bone matrices)
            raise Unsupported("load of " + kind)
        raise Unsupported("load through %s" % ptr)

    @staticmethod
    def base_remainder(base):
        """the words a run-time word index is past a register, whatever the bone"""
        found = set()
        for bone in (0, 1, 2, 7):
            e, n = base, 0
            while "int(" in e:
                i = e.index("int(")
                j, depth = i + 3, 0
                while True:
                    depth += {"(": 1, ")": -1}.get(e[j], 0)
                    j += 1
                    if not depth:
                        break
                e = "%s%d%s" % (e[:i], bone, e[j:])
            if not re.match(r"^[\d\s()+*/-]+$", e):
                raise Unsupported("a run-time index of another form: " + base)
            found.add(eval(e.replace("/", "//"), {"__builtins__": {}}) % 4)
        if len(found) != 1:
            raise Unsupported("a run-time index that isn't whole registers apart: " + base)
        return found.pop()

    def store(self, ptr, v):
        chain = self.vals.get(ptr)
        if isinstance(chain, tuple) and chain[0] == "chain":
            base = chain[1]
            if self.vars.get(base, (None, None))[1] == "Output" and [self.val(i).const for i in chain[2]] == [0]:
                comps = v.c if isinstance(v, V) else [v]
                # the viewport GXM applies, to Xenos's clip space (the runtime's block X: graphics/xenos/gxm_gpu.c,
                # as its own shaders/gxm_mesh.vert does it): x' = x vp.x + w vp.y, y' = y vp.z + w vp.w,
                # z' = z vz.x + w vz.y (GoW's depth runs from -1, Xenos's from 0)
                self.emit("vec4 pos_ = vec4(%s);" % ", ".join(self.fexpr(c) for c in comps))
                self.emit("gl_Position = vec4(pos_.x * vpk.x + pos_.w * vpk.y, pos_.y * vpk.z + pos_.w * vpk.w, "
                          "pos_.z * vzk.x + pos_.w * vzk.y, pos_.w);")
                self.wrote_position = True
                return
            raise Unsupported("store through a chain")
        if ptr not in self.vars:
            raise Unsupported("store through a chain")
        vt, sc = self.vars[ptr]
        if sc != "Output":
            raise Unsupported("store to " + sc)
        d = self.decor.get(ptr, {})
        name = self.names.get(ptr, "")
        if "BuiltIn" in d or name == "gl_PerVertex":
            raise Unsupported("builtin store")
        loc = int(d.get("Location", 0))
        comps = v.c if isinstance(v, V) else [v]
        self.outputs[loc] = len(comps)
        self.emit("o%d = vec%d(%s);" % (loc, len(comps), ", ".join(self.fexpr(c) for c in comps)) if len(comps) > 1
                  else "o%d = %s;" % (loc, self.fexpr(comps[0])))

    def finish(self):
        hdr = ["#version 450"]
        for loc in sorted(self.inputs):
            k = self.inputs[loc]
            hdr.append("layout(location = %d) in %s in%d;" % (loc, "vec" + k[2:] if k.startswith("v") else "float", loc))
        for loc in sorted(self.outputs):
            n = self.outputs[loc]
            hdr.append("layout(location = %d) out %s o%d;" % (loc, "vec%d" % n if n > 1 else "float", loc))
        # (21 December, the console's photo: the fights' sparks, a pale cloud with a black dot in each sprite's middle,
        # in both games) a pixel shader's colour clamped to 0..1 as the Vita's U8 output register does before blending:
        # these programs leave rgb up to 2 and alpha unclamped, and an alpha over 1 turns 1 - SRC_ALPHA negative
        if not getattr(self, "wrote_position", False):
            # (on the store itself: xost can't read an output back)
            for k, line in enumerate(self.out):
                m = re.match(r"^(\s*)(o\d+) = (.*);$", line)
                if m:
                    self.out[k] = "%s%s = clamp(%s, 0.0, 1.0);" % m.groups()
        nvec = max(1, (self.n_uniform_words + 3) // 4)
        if getattr(self, "dynamic", False):
            nvec = max(nvec, DYNAMIC_VECS)
        hdr.append("layout(set = 0, binding = 0) uniform U { vec4 u[%d]; };" % nvec)
        if getattr(self, "wrote_position", False):
            hdr.append("layout(set = 0, binding = 1) uniform X { vec4 vpk; vec4 vzk; };")
        for b in sorted(self.samplers):
            hdr.append("layout(set = 1, binding = %d) uniform sampler2D s%d;" % (b, b))
        return "\n".join(hdr) + "\nvoid main()\n{\n" + "\n".join(self.out) + "\n}\n"


def convert(path):
    return Lifter(disassemble(path)).lift()


if __name__ == "__main__":
    g = convert(sys.argv[1])
    if len(sys.argv) > 2:
        open(sys.argv[2], "w").write(g)
    else:
        print(g)
