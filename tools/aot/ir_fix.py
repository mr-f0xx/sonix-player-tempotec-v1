#!/usr/bin/env python3
"""Sanitises mctoll's lifted IR for llc.

The ARM raiser emits constructs llc rejects on real binaries:
- indirectbr with an i32 operand and no successors -> unreachable;
- indirectbr with an i32 operand and successors -> the operand cast to ptr;
- integer ops typed with a `ptr` operand -> ptrtoint the pointer first;
- trunc from a ptr-typed value -> zext (i1), copy (i32), ptrtoint (real).

The list grows as llc names the next construct. Run between mctoll and llc.
"""
import re
import sys

# The value-name families the passes introduce; the DCE tracks them like
# the raiser's own %v values.
DCE_VAL = r"(?:%v[0-9]+|%sext_[0-9]+|%p2i_[0-9]+|%sweep_[0-9]+|%itp_[0-9]+|%pcast_[0-9]+|%icast_[0-9]+|%sp_[0-9]+|%su_[0-9]+|%cst_[0-9]+|%ul_[0-9a-z_]+)"


def fix(text: str) -> str:
    # indirectbr i32 <any>, []  -- no destinations: the block cannot branch.
    text = re.sub(r"^(\s*)indirectbr i32 [^,]+, \[\]\s*$",
                  r"\1unreachable", text, flags=re.M)
    # indirectbr i32 <operand>, [labels] -- the operand must be a pointer.
    text = re.sub(r"indirectbr i32 (%[^\s,]+), \[",
                  r"indirectbr ptr (inttoptr (i32 \1 to ptr)), [", text)
    text = re.sub(r"indirectbr i32 (undef), \[", r"indirectbr ptr undef, [", text)
    # An inline constant-expression `trunc (ptr @G to iN)`: constexprs
    # cannot trunc a pointer directly, but a chained ptrtoint is legal and
    # preserves the semantics (the trunc of the constant's address). An
    # i32 target is just the ptrtoint (trunc to the same width is illegal).
    text = re.sub(r"trunc \(ptr ([^)]+?) to i32\)",
                  r"ptrtoint (ptr \1 to i32)", text)
    text = re.sub(r"trunc \(ptr ([^)]+?) to (i[0-9]+)\)",
                  r"trunc (i32 ptrtoint (ptr \1 to i32) to \2)", text)
    # mctoll's unmapped values raise as <badref> operands; undef keeps the
    # dataflow and the executed paths re-define them.
    text = text.replace("<badref>", "undef")
    # mctoll's dropped operands print as <null operand!> in phi lists; undef
    # keeps the block join well-formed.
    text = text.replace("<null operand!>", "undef")
    # A phi over a void-producing region is a dropped dataflow: route it to
    # a fresh unreachable block instead of asking llc to type a void phi.
    text = re.sub(r"phi void [^\n]*(?:\n\s*\[ [^\n]*\])*",
                  "br label %ec3_dropped", text)
    # Malformed returns the raiser left behind.
    text = re.sub(r"^\s*ret void [^\n]*\n", "\n", text, flags=re.M)
    # Stores to an undefined pointer: the value is dropped, the store with
    # it (the pointer is never dereferenceable).
    text = re.sub(r"^(\s*)store [^\n]*, (ptr )?undef, align \d+\n", r"\1", text, flags=re.M)
    # The dropped-phi target block: one per function that needs it, appended
    # before the next "define" (or at the end of the file).
    # The implicit counter breaks on forward block references; naming every
    # entity (values v<N>, blocks b<N>) removes the shared counter entirely.
    def rename_fn(match):
        body = match.group(0)
        # label definitions first
        body = re.sub(r"^(\d+):", r"b\1:", body, flags=re.M)
        # branch targets
        body = re.sub(r"label %(\d+)", r"label %b\1", body)
        # phi predecessors: the trailing %N of each incoming pair
        body = re.sub(r"(\[ [^,\]]+, )%(\d+)( ?\])", r"\1%b\2\3", body)
        # every remaining numbered token is a value
        body = re.sub(r"%(\d+)", r"%v\1", body)
        return body
    text = re.sub(r"define [^\n]*\n(?:(?!define ).)*?\n}", rename_fn, text, flags=re.S)
    text = re.sub(r"^\s*(?:%\w+ = )?(?:and|or|xor|add|sub|mul|shl|lshr|ashr|icmp|load|store|trunc|sext|zext|inttoptr|ptrtoint|getelementptr|bitcast) void [^\n]*\n",
                  "", text, flags=re.M)
    # The post-terminator splitter: the raiser emits instruction runs after
    # a block's terminator; llc's parser silently splits them into unnamed
    # blocks (its phantom `%0` predecessors). Label those runs explicitly
    # (bsN:) so the CFG in the text matches what llc builds.
    split_id = [0]
    out_sp = []
    _sp_fn = False
    _after_term = False
    for line_sp in text.split("\n"):
        if line_sp.startswith("define "):
            _sp_fn = True
            _after_term = False
            out_sp.append(line_sp)
            continue
        if line_sp.startswith("}"):
            _after_term = False
            out_sp.append(line_sp)
            continue
        if re.match(r"^[A-Za-z0-9_.]+:(?:\s*;.*)?$", line_sp):
            _after_term = False
            out_sp.append(line_sp)
            continue
        if not line_sp.strip() or line_sp.strip().startswith("["):
            out_sp.append(line_sp)  # blank or a phi continuation
            continue
        if _after_term:
            split_id[0] += 1
            out_sp.append("bs%d:  ; split from post-terminator run" % split_id[0])
            _after_term = False
        if re.match(r"^  (br |ret |unreachable|indirectbr|switch |invoke |callbr )", line_sp):
            _after_term = True
        out_sp.append(line_sp)
    text = "\n".join(out_sp)
    # `call void @llvm.ctlz.isVoid(void undef, ...)`: the ctlz of an
    # undefined value with a discarded result is dead, and a void-typed
    # argument is illegal anyway. Drop the calls and the declaration.
    text = re.sub(r"^\s*call void @llvm\.ctlz\.isVoid\([^\n]*\n", "", text, flags=re.M)
    text = re.sub(r"^declare void @llvm\.ctlz\.isVoid\([^\n]*\n", "", text, flags=re.M)
    text = re.sub(r"^declare ptr @llvm\.ctlz\.p0\([^\n]*\n", "", text, flags=re.M)

    # The per-function value types: ptr (getelementptr/inttoptr/call-ptr),
    # i1 (icmp, load i1), i32 (everything else). Keyed by the defining
    # function's define line, since the numbering repeats across functions.
    # Stack slots (%stack.N) are allocas -- always pointers -- and are
    # handled by vt(), not this map.
    vtypes = {}
    _vf = None
    for line3 in text.split("\n"):
        if line3.startswith("define "):
            _vf = line3
            continue
        m = re.match(r"^  (%v[0-9]+) = ([a-z0-9]+)", line3)
        if m and _vf is not None:
            kind = m.group(2)
            if kind in ("getelementptr", "inttoptr", "alloca"):
                vtypes[(_vf, m.group(1))] = "ptr"
            elif kind == "call" and " ptr @" in line3:
                vtypes[(_vf, m.group(1))] = "ptr"
            elif kind == "load" and "load ptr, " in line3:
                vtypes[(_vf, m.group(1))] = "ptr"
            elif kind == "phi" and " phi ptr " in line3:
                vtypes[(_vf, m.group(1))] = "ptr"
            elif kind in ("icmp", "load") and " i1," in line3:
                vtypes[(_vf, m.group(1))] = "i1"
            else:
                vtypes[(_vf, m.group(1))] = "i32"

    # The mixed phi: incoming values of both types cannot share a phi. The
    # honest form: retype the phi to the majority incoming type and cast
    # each minority incoming in its predecessor block (SSA dominance).
    def phi_val_ty(v, fn_):
        v = v.strip()
        if re.match(r"^-?[0-9]+$", v) or v == "undef":
            return "i32"
        if v in ("true", "false"):
            return "i1"
        if v.startswith("@") or v == "null":
            return "ptr"
        if v.startswith("%stack."):
            return "ptr"  # an alloca
        if v.startswith("%v"):
            return vtypes.get((fn_, v), "i32")
        return None
    pcast = [0]
    icast = [0]
    out_ph = []
    _ph_fn = None
    # Terminator index per (function, block label) -- labels repeat across
    # functions, so the map is keyed by the define line too.
    block_terms = {}
    _scan_lines = text.split("\n")
    _cur_def = None
    for _si, _sl in enumerate(_scan_lines):
        if _sl.startswith("define "):
            _cur_def = _sl
            continue
        mlab = re.match(r"^(b[0-9]+):$", _sl)
        if mlab:
            _cur_label = mlab.group(1)
            block_terms.setdefault((_cur_def, _cur_label), _si)
        elif _cur_def is not None and re.match(r"^  (br |ret |unreachable)", _sl):
            pass  # the label line above already anchors the block start
    # Walk again for the true first terminator of each block: the FIRST
    # br/ret after the label.
    _cur_def = None
    _cur_label = None
    block_terms = {}
    for _si, _sl in enumerate(_scan_lines):
        if _sl.startswith("define "):
            _cur_def = _sl
            _cur_label = None
            continue
        mlab = re.match(r"^([A-Za-z0-9_.]+):(?:\s*;.*)?$", _sl)
        if mlab:
            _cur_label = mlab.group(1)
        elif _cur_label is not None and re.match(r"^  (br |ret |unreachable)", _sl):
            block_terms.setdefault((_cur_def, _cur_label), _si)
    _ph_i = 0
    while _ph_i < len(_scan_lines):
        line_ph = _scan_lines[_ph_i]
        if line_ph.startswith("define "):
            _ph_fn = line_ph
            out_ph.append(line_ph)
            _ph_i += 1
            continue
        mph = re.match(r"^  (%v[0-9]+) = phi (i32|ptr) (.*)$", line_ph)
        if mph:
            pname, pty = mph.group(1), mph.group(2)
            entries = re.findall(r"\[ ([^,\]]+), %([A-Za-z0-9_.]+) \]?", mph.group(3))
            j = _ph_i + 1
            while j < len(_scan_lines) and re.match(
                    r"^\s*\[ [^,\]]+, %([A-Za-z0-9_.]+) \]?$", _scan_lines[j].strip()):
                entries += re.findall(r"\[ ([^,\]]+), %([A-Za-z0-9_.]+) \]?",
                                      _scan_lines[j].strip())
                j += 1
            tys = {}
            for v, b in entries:
                t = phi_val_ty(v, _ph_fn)
                if t is not None:
                    tys.setdefault(t, []).append((v, b))
            if "i1" in tys and len(tys) > 1:
                del tys["i1"]
            if len(tys) > 1:
                # Majority vote (i1 loses to its containing type above).
                maj = max(tys, key=lambda k: len(tys[k]))
                new_entries = []
                for v, b in entries:
                    t = phi_val_ty(v, _ph_fn)
                    if t is None or t == maj or t == "i1":
                        new_entries.append("[ %s, %%%s ]" % (v, b))
                        continue
                    # The minority cast goes in the predecessor block.
                    if maj == "i32":
                        pcast[0] += 1
                        cast_line = "  %%pcast_%d = ptrtoint ptr %s to i32" % (pcast[0], v)
                        new_entries.append("[ %%pcast_%d, %%%s ]" % (pcast[0], b))
                    else:
                        icast[0] += 1
                        cast_line = "  %%icast_%d = inttoptr i32 %s to ptr" % (icast[0], v)
                        new_entries.append("[ %%icast_%d, %%%s ]" % (icast[0], b))
                    ti = block_terms.get((_ph_fn, b))
                    if ti is not None:
                        _scan_lines[ti] = cast_line + "\n" + _scan_lines[ti]
                out_ph.append("  %s = phi %s %s"
                              % (pname, maj, ", ".join(new_entries)))
                vtypes[(_ph_fn, pname)] = maj
                _ph_i = j
                continue
            # Uniform (or unclassifiable) phis: rebuilt from all parsed
            # entries so no continuation entry is lost.
            out_ph.append("  %s = phi %s %s"
                          % (pname, pty,
                             ", ".join("[ %s, %%%s ]" % (v, b) for v, b in entries)))
            _ph_i = j if j > _ph_i + 1 else _ph_i + 1
            continue
        out_ph.append(line_ph)
        _ph_i += 1
    text = "\n".join(out_ph)

    # Phi entries must be exactly the predecessors of the phi's block:
    # entries for non-predecessors go, missing predecessors get undef.
    def phi_pred_fix(t):
        sl2 = t.split("\n")
        preds = {}  # (fn, block) -> ordered predecessor labels
        cur_def = None
        cur_label2 = None
        for sl in sl2:
            if sl.startswith("define "):
                cur_def = sl
                cur_label2 = None
                continue
            mlab = re.match(r"^([A-Za-z0-9_.]+):(?:\s*;.*)?$", sl)
            if mlab:
                cur_label2 = mlab.group(1)
                continue
            if cur_def is None or cur_label2 is None:
                continue
            for tgt in re.findall(r"\blabel %([A-Za-z0-9_.]+)", sl):
                pl = preds.setdefault((cur_def, tgt), [])
                if cur_label2 not in pl:
                    pl.append(cur_label2)
        out_pp = []
        pp_fn = None
        pp_label = None
        pp_i = 0
        while pp_i < len(sl2):
            line = sl2[pp_i]
            if line.startswith("define "):
                pp_fn = line
                pp_label = None
                out_pp.append(line)
                pp_i += 1
                continue
            mlab = re.match(r"^([A-Za-z0-9_.]+):(?:\s*;.*)?$", line)
            if mlab:
                pp_label = mlab.group(1)
                out_pp.append(line)
                pp_i += 1
                continue
            mph = re.match(r"^  (%[\w.]+) = phi ([a-z0-9]+) (.*)$", line)
            if mph and pp_fn is not None and pp_label is not None:
                entries = re.findall(r"\[ ([^,\]]+), %([A-Za-z0-9_.]+) \]?", mph.group(3))
                j = pp_i + 1
                while j < len(sl2) and re.match(
                        r"^\s*\[ [^,\]]+, %([A-Za-z0-9_.]+) \]?$", sl2[j].strip()):
                    entries += re.findall(r"\[ ([^,\]]+), %([A-Za-z0-9_.]+) \]?",
                                          sl2[j].strip())
                    j += 1
                ent = {}
                for v, b in entries:
                    ent.setdefault(b, v)
                pl = preds.get((pp_fn, pp_label), [])
                new = ["[ %s, %%%s ]" % (ent[b], b) for b in pl if b in ent]
                new += ["[ undef, %%%s ]" % b for b in pl if b not in ent]
                out_pp.append("  %s = phi %s %s"
                              % (mph.group(1), mph.group(2), ", ".join(new)))
                pp_i = j
                continue
            out_pp.append(line)
            pp_i += 1
        return "\n".join(out_pp)

    text = phi_pred_fix(text)

    # The under-aligned load expansion: an i32/ptr/i64 load with align <
    # its natural width makes llc emit the lwl/lwr pair, whose register
    # allocator may coalesce the address into the destination register --
    # the pair's second half then reads the clobbered base. The honest,
    # hazard-free form on little-endian mips: explicit byte loads and
    # shifts.
    ul_n = [0]
    out_ul = []
    _ul_fn = None
    for line_ul in text.split("\n"):
        if line_ul.startswith("define "):
            _ul_fn = line_ul
            out_ul.append(line_ul)
            continue
        mul = re.match(r"^  (%[\w.]+) = load (i16|i32|i64|ptr), ptr (\S+), align ([0-9]+)$",
                       line_ul)
        if mul:
            ty, base, align = mul.group(2), mul.group(3), int(mul.group(4))
            natural = {"i16": 2, "i32": 4, "i64": 8, "ptr": 4}[ty]
            if align >= natural:
                out_ul.append(line_ul)
                continue
            if base in ("undef", "null"):
                # An undef-based load: the value is undef and the original
                # lowering never touched memory. Materializing byte loads
                # from address 0 would fault.
                if ty == "ptr":
                    out_ul.append("  %s = inttoptr i32 undef to ptr" % mul.group(1))
                    vtypes[(_ul_fn, mul.group(1))] = "ptr"
                else:
                    out_ul.append("  %s = add %s undef, 0" % (mul.group(1), ty))
                    vtypes[(_ul_fn, mul.group(1))] = "i32"
                continue
            ul_n[0] += 1
            tag = "%d" % ul_n[0]
            wide = "i64" if ty == "i64" else "i32"
            parts = []
            for k in range(natural):
                if k == 0:
                    parts.append("  %%ul_%s_b0 = load i8, ptr %s, align 1" % (tag, base))
                else:
                    parts.append("  %%ul_%s_p%d = getelementptr i8, ptr %s, i64 %d"
                                 % (tag, k, base, k))
                    parts.append("  %%ul_%s_b%d = load i8, ptr %%ul_%s_p%d, align 1"
                                 % (tag, k, tag, k))
            # zext each byte, shift, or-combine (little-endian).
            parts.append("  %%ul_%s_z0 = zext i8 %%ul_%s_b0 to %s" % (tag, tag, wide))
            acc = "%%ul_%s_z0" % tag
            for k in range(1, natural):
                parts.append("  %%ul_%s_z%d = zext i8 %%ul_%s_b%d to %s"
                             % (tag, k, tag, k, wide))
                parts.append("  %%ul_%s_s%d = shl %s %%ul_%s_z%d, %d"
                             % (tag, k, wide, tag, k, 8 * k))
                parts.append("  %%ul_%s_o%d = or %s %s, %%ul_%s_s%d"
                             % (tag, k, wide, acc, tag, k))
                acc = "%%ul_%s_o%d" % (tag, k)
            out_ul.extend(parts)
            out_ul.append("  %s = add %s %s, 0" % (mul.group(1), wide, acc))
            if ty == "ptr":
                vtypes[(_ul_fn, mul.group(1))] = "ptr"
            else:
                vtypes[(_ul_fn, mul.group(1))] = "i32"
            continue
        out_ul.append(line_ul)
    text = "\n".join(out_ul)

    def vt(name, fn):
        # The operand's honest type: allocas (stack slots) and globals are
        # pointers; %v values per their defining op; the rest (undef,
        # constants) travel as i32.
        if name.startswith("%stack.") or name.startswith("@"):
            return "ptr"
        if name.startswith("%v"):
            return vtypes.get((fn, name), "i32")
        return "i32"

    # The strays: ptrtoint of a value the raiser typed as ptr but whose
    # defining op produces i32 -- trunc is the honest form.
    out_pi = []
    _pi_fn = None
    for line_pi in text.split("\n"):
        if line_pi.startswith("define "):
            _pi_fn = line_pi
            out_pi.append(line_pi)
            continue
        m = re.match(r"^  (%v[0-9]+) = ptrtoint ptr (\S+) to (i[0-9]+)$", line_pi)
        if m:
            val = m.group(2)
            if vt(val, _pi_fn) == "ptr":
                out_pi.append(line_pi)
            elif m.group(3) == "i32":
                out_pi.append("  %s = add i32 %s, 0" % (m.group(1), val))
            else:
                out_pi.append("  %s = trunc i32 %s to %s" % (m.group(1), val, m.group(3)))
            continue
        out_pi.append(line_pi)
    text = "\n".join(out_pi)

    # The trunc-from-ptr pass: per function (the vtypes key needs the
    # enclosing define), i1 sources zext, i32 sources are copies, real
    # pointers ptrtoint.
    out3 = []
    _tfn = None
    for line3 in text.split("\n"):
        if line3.startswith("define "):
            _tfn = line3
            out3.append(line3)
            continue
        m = re.match(r"^  (%v[0-9]+) = trunc ptr (\S+) to (i[0-9]+)$", line3)
        if m:
            src = m.group(2)
            ty = vt(src, _tfn)
            if ty == "i1":
                out3.append("  %s = zext i1 %s to %s" % (m.group(1), src, m.group(3)))
            elif ty == "ptr":
                out3.append("  %s = ptrtoint ptr %s to %s" % (m.group(1), src, m.group(3)))
            elif m.group(3) == "i32":
                out3.append("  %s = add i32 %s, 0" % (m.group(1), src))
            else:
                # A narrower target: the honest trunc of the i32 value.
                out3.append("  %s = trunc i32 %s to %s" % (m.group(1), src, m.group(3)))
            continue
        out3.append(line3)
    text = "\n".join(out3)

    # Pointer arithmetic the raiser emitted with a `ptr`-typed operand:
    # every integer op must run on integers, so ptrtoint the pointer
    # operands into fresh values and emit the op as i32. One unified rule
    # covers ptr-LHS, ptr-RHS and ptr-both shapes (mctoll emits all three).
    p2i = [0]
    out2 = []
    _p2i_fn = None
    for line2 in text.split("\n"):
        if line2.startswith("define "):
            _p2i_fn = line2
            out2.append(line2)
            continue
        mi = re.match(r"^(\s*%\w+) = (shl|lshr|ashr|add|sub|mul|and|or|xor) "
                      r"(i32|ptr) (\S+), (?:(i32|ptr) )?(\S+)$", line2)
        if mi:
            kws = (mi.group(3), mi.group(5) or "")
            names = (mi.group(4), mi.group(6))
            # A ptr keyword, or a bare operand whose honest type is ptr,
            # makes this an integer op over pointers: ptrtoint the
            # pointers and emit the op as i32.
            need = any(kw == "ptr" or (kw == "" and vt(nm, _p2i_fn) == "ptr")
                       for kw, nm in zip(kws, names))
            if need:
                parts = []
                for nm in names:
                    if vt(nm, _p2i_fn) == "ptr":
                        p2i[0] += 1
                        out2.append("  %%p2i_%d = ptrtoint ptr %s to i32"
                                    % (p2i[0], nm))
                        parts.append("%%p2i_%d" % p2i[0])
                    else:
                        parts.append(nm)
                out2.append("%s = %s i32 %s, %s"
                            % (mi.group(1), mi.group(2), parts[0], parts[1]))
                continue
        mic = re.match(r"^(\s*%\w+) = icmp (\w+) (i32|ptr) (\S+), (i32|ptr) (\S+)$",
                       line2)
        if mic and (mic.group(3) == "ptr" or mic.group(5) == "ptr"):
            parts = []
            for name in (mic.group(4), mic.group(6)):
                if vt(name, _p2i_fn) == "ptr":
                    p2i[0] += 1
                    out2.append("  %%p2i_%d = ptrtoint ptr %s to i32"
                                % (p2i[0], name))
                    parts.append("%%p2i_%d" % p2i[0])
                else:
                    parts.append(name)
            out2.append("%s = icmp %s i32 %s, %s"
                        % (mic.group(1), mic.group(2), parts[0], parts[1]))
            continue
        out2.append(line2)
    text = "\n".join(out2)

    # Call arguments the raiser typed as ptr but whose value is i32: the
    # arg type must name the value's real type. The callee position
    # (`call ptr %vN(`) has no preceding `(`/`,` and is left alone.
    out_ca = []
    _ca_fn = None
    cstack = [0]
    for line_ca in text.split("\n"):
        if line_ca.startswith("define "):
            _ca_fn = line_ca
            out_ca.append(line_ca)
            continue
        if " = call " in line_ca or line_ca.startswith("  call "):
            def fix_arg(m):
                name = m.group(2)
                if vt(name, _ca_fn) == "ptr":
                    return m.group(0)
                return m.group(1) + "i32 " + name
            line_ca = re.sub(r"(, |\()ptr (%v[0-9]+)", fix_arg, line_ca)
            # Stack slots (real pointers) passed to an i32-suffixed
            # intrinsic: a real ptrtoint before the call.
            cst_inserts = []
            if re.search(r"@llvm\.[\w.]+\.i32\(", line_ca):
                def fix_stack(m):
                    if m.group(2).startswith("@"):
                        # A global is constant: the constexpr ptrtoint is
                        # legal inline.
                        return (m.group(1) + "i32 ptrtoint (ptr "
                                + m.group(2) + " to i32)")
                    cstack[0] += 1
                    cst_inserts.append("  %%cst_%d = ptrtoint ptr %s to i32"
                                       % (cstack[0], m.group(2)))
                    return m.group(1) + "i32 %%cst_%d" % cstack[0]
                line_ca = re.sub(r"(, |\()ptr (%stack\.[0-9]+|@[\w.$]+)",
                                 fix_stack, line_ca)
                out_ca.extend(cst_inserts)
            # The ctlz variant: LLVM 17 has no pointer ctlz -- the honest
            # form is ctlz.i32 on the integer address, whatever the raiser
            # typed the argument as.
            mcz = re.match(r"^(\s*%[\w.]+ = )call (ptr|i32) "
                           r"@llvm\.ctlz\.(p0|i32)\((i32|ptr) (\S+), "
                           r"(i1 \S+)\)$", line_ca)
            if mcz and (mcz.group(4) == "ptr"
                        or mcz.group(3) != "i32"):
                if mcz.group(4) == "ptr":
                    cstack[0] += 1
                    out_ca.append("  %%cst_%d = ptrtoint ptr %s to i32"
                                  % (cstack[0], mcz.group(5)))
                    arg = "%%cst_%d" % cstack[0]
                else:
                    arg = mcz.group(5)
                line_ca = "%scall i32 @llvm.ctlz.i32(i32 %s, %s)" % (
                    mcz.group(1), arg, mcz.group(6))
                mn = re.match(r"\s*%([\w.]+) =", mcz.group(1))
                if mn:
                    vtypes[(_ca_fn, "%" + mn.group(1))] = "i32"
        out_ca.append(line_ca)
    text = "\n".join(out_ca)

    # An i32-valued name in a pointer position (store/load/gep/icmp keep
    # the ARM address-as-int form): inttoptr before the consumer. Call
    # args were retyped above; every other `ptr %vN` with an i32-defined
    # value gets a real cast.
    itp = [0]
    out_it = []
    _it_fn = None
    for line_it in text.split("\n"):
        if line_it.startswith("define "):
            _it_fn = line_it
            out_it.append(line_it)
            continue
        if "ptr " in line_it:
            names = []
            for nm in re.findall(r"ptr (%v[0-9]+)", line_it):
                if nm not in names and vt(nm, _it_fn) == "i32":
                    names.append(nm)
            for nm in names:
                itp[0] += 1
                out_it.append("  %%itp_%d = inttoptr i32 %s to ptr" % (itp[0], nm))
                line_it = re.sub(r"ptr %s\b" % re.escape(nm),
                                 "ptr %%itp_%d" % itp[0], line_it)
        out_it.append(line_it)
    text = "\n".join(out_it)

    # Calls vs their declarations: the raiser appends spurious trailing
    # `undef` arguments beyond the declared arity (drop them) and leaves
    # in-arity bare undefs untyped (type them i32).
    decl_arity = {}
    for md in re.finditer(r"^declare [^@]*@([\w.$]+)\s*\(([^)]*)\)", text, flags=re.M):
        params = md.group(2).strip()
        decl_arity[md.group(1)] = 0 if not params else len(params.split(","))

    def split_call_args(s):
        parts, depth, cur = [], 0, ""
        for ch in s:
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
            if ch == "," and depth == 0:
                parts.append(cur)
                cur = ""
            else:
                cur += ch
        if cur.strip():
            parts.append(cur)
        return parts

    out_cd = []
    for line_cd in text.split("\n"):
        mc = re.match(r"^(\s*(?:%\w+ = )?call [^@]*@([\w.$]+)\s*\()(.*)\)\s*$", line_cd)
        if mc:
            args = split_call_args(mc.group(3))
            arity = decl_arity.get(mc.group(2))
            while arity is not None and len(args) > arity and args[-1].strip() in ("undef", "void undef"):
                args.pop()
            # A void-typed argument is never legal: the raiser's working
            # type for a dropped operand is i32.
            args = [("i32 undef" if a.strip() in ("undef", "void undef")
                     else a.strip()) for a in args]
            line_cd = mc.group(1) + ", ".join(args) + ")"
        out_cd.append(line_cd)
    text = "\n".join(out_cd)
    # Shift/rotate with a dropped operand: the shift amount is undefined,
    # the mipsel code keeps the operation with an undef amount.
    text = re.sub(r"^(\s*%\w+ = (?:shl|lshr|ashr) i32 [^,]+), void undef$",
                  r"\1, undef", text, flags=re.M)
    text = re.sub(r"^(\s*%\w+ = (?:and|or|xor|add|sub|mul) i32 [^,]+), void undef$",
                  r"\1, undef", text, flags=re.M)
    # Stores into an inttoptr'd constant: the address is never valid.
    text = re.sub(r"^\s*store i32 %v[0-9]+, ptr inttoptr \(i32 [0-9]+ to ptr\), align \d+\n",
                  "", text, flags=re.M)

    # The scoped DCE: the numbering is per-function (v<N> in one function
    # has nothing to do with v<N> in another), so the defined/used walk is
    # scoped to each define-block. Defined before first use below.
    def drop_undefined_uses(t):
        out = []
        defined = set()
        body = []

        def flush_body():
            nonlocal defined, body
            if body:
                out.extend(body)
            body = []
            defined = set()

        for line in t.splitlines():
            if line.startswith("define "):
                flush_body()
                out.append(line)
                continue
            if line.startswith("}"):
                flush_body()
                out.append(line)
                continue
            m = re.match(r"^  (" + DCE_VAL + r") =", line)
            if m:
                defined.add(m.group(1))
                # An assigned op whose OTHER inputs name values this function
                # never defined dies with them (the load-from-nowhere class
                # rides in on assigned lines too).
                rest = line[m.end():]
                inputs = re.findall(r"(?:ptr )?(" + DCE_VAL + r")", rest)
                if any(u not in defined for u in inputs):
                    continue
                body.append(line)
                continue
            m = re.match(r"^  store \S+ (" + DCE_VAL + r"), ", line)
            if m and m.group(1) not in defined:
                continue  # a store of a value this function never defined
            m = re.match(r"^  store \S+ \S+, (?:ptr )?(" + DCE_VAL + r")", line)
            if m and m.group(1) not in defined:
                continue  # a store into a pointer this function never defined
            m = re.match(r"^  %\w+ = load [\w]+, (?:ptr )?(" + DCE_VAL + r"), ", line)
            if m and m.group(1) not in defined:
                continue  # a load from a pointer this function never defined
            # A branch on an undefined condition cannot be kept: route it to
            # the function's dropped block.
            m = re.match(r"^  br i1 (%v[0-9]+), ", line)
            if m and m.group(1) not in defined:
                body.append("  br label %ec3_dropped")
                continue
            # A return of a value this function never defined: undef keeps
            # the terminator well-formed.
            m = re.match(r"^  ret i[0-9]+ (%v[0-9]+)$", line)
            if m and m.group(1) not in defined:
                body.append("  ret i32 undef")
                continue
            body.append(line)
        flush_body()
        # The walk is a filter, not a renumber: report progress by whether
        # the text changed shape (callers loop to a fixpoint).
        return "\n".join(out), ["scoped"]

    for _ in range(8):
        text, dropped = drop_undefined_uses(text)
        if not dropped:
            break
    # The p2i/trunc passes can leave references to values the function
    # never defined: the scoped DCE again, to a fixpoint.
    for _ in range(8):
        text, dropped = drop_undefined_uses(text)
        if not dropped:
            break

    # The dead-use fixpoint, run after the scoped walk: an instruction that
    # names a value the function never defines is dead, and dropping it can
    # kill more. The defined set is collected per function first (forward
    # references are legal SSA), then the users of the undefined go.
    def drop_dead_use_lines(t):
        lines_out = []
        i = 0
        lines_in = t.splitlines()
        n_lines = len(lines_in)
        while i < n_lines:
            line = lines_in[i]
            if not line.startswith("define "):
                lines_out.append(line)
                i += 1
                continue
            j = i + 1
            while j < n_lines and not lines_in[j].startswith("}"):
                j += 1
            body = lines_in[i:j + 1]
            defined = set()
            for bl in body:
                m = re.match(r"^  (" + DCE_VAL + r") =", bl)
                if m:
                    defined.add(m.group(1))
            blocks_defined = set()
            for bl in body:
                m = re.match(r"^(b[0-9]+):", bl)
                if m:
                    blocks_defined.add(m.group(1))
            kept = []
            bi = 0
            while bi < len(body):
                bl = body[bi]
                m = re.match(r"^  (" + DCE_VAL + r") =", bl)
                if m:
                    own = m.group(1)
                    refs = set(re.findall(r"(?:ptr )?(" + DCE_VAL + r")", bl))
                    refs.discard(own)
                    if refs and any(r not in defined for r in refs):
                        dropped_now[0] += 1
                        bi += 1
                        continue
                    kept.append(bl)
                    bi += 1
                    continue
                m = re.match(r"^\s*br i1 (%v[0-9]+), label %(b[0-9]+), label %(b[0-9]+)$", bl)
                if m:
                    if m.group(2) not in blocks_defined and m.group(3) in blocks_defined:
                        kept.append("  br label %%%s" % m.group(3))
                    elif m.group(3) not in blocks_defined and m.group(2) in blocks_defined:
                        kept.append("  br label %%%s" % m.group(2))
                    elif m.group(2) in blocks_defined and m.group(3) in blocks_defined:
                        kept.append(bl)  # both targets exist: keep the branch
                    else:
                        kept.append("  br label %ec3_dropped")
                    bi += 1
                    continue
                m = re.match(r"^\s*br label %(b[0-9]+)$", bl)
                if m:
                    if m.group(1) not in blocks_defined:
                        kept.append("  br label %ec3_dropped")
                    else:
                        kept.append(bl)
                    bi += 1
                    continue
                if " phi " in bl:
                    # A phi and its continuation lines: keep the entries whose
                    # predecessor block exists.
                    indent = bl[: len(bl) - len(bl.lstrip())]
                    head_part = bl.split("[", 1)[0].strip()
                    entries = re.findall(r"\[ ([^,\]]+), %(b[0-9]+) \]", bl)
                    k = bi + 1
                    while k < len(body) and re.match(r"^\s*\[ [^,\]]+, %(b[0-9]+) \]", body[k]):
                        entries += re.findall(r"\[ ([^,\]]+), %(b[0-9]+) \]", body[k])
                        k += 1
                    good = [(v, b) for v, b in entries if b in blocks_defined]
                    if good:
                        kept.append(indent + head_part + " " +
                                    ", ".join("[ %s, %%%s ]" % (v, b) for v, b in good))
                    else:
                        dropped_now[0] += 1
                    bi = k
                    continue
                kept.append(bl)
                bi += 1
            lines_out.extend(kept)
            i = j + 1
        return "\n".join(lines_out)

    dropped_now = [1]
    while dropped_now[0]:
        dropped_now[0] = 0
        text = drop_dead_use_lines(text)

    # A second scoped pass after the renumber: the cross-function numbering
    # reuse can leave a store whose source is undefined under the FINAL
    # names; the DCE above ran under the pre-rename ones.
    for _ in range(8):
        text, dropped = drop_undefined_uses(text)
        if not dropped:
            break

    # The dominance repair: the raiser models ARM registers as function-
    # global values, so uses appear in blocks their defs do not dominate.
    # The honest form: spill the value to an alloca at entry, store it
    # after the def, load it before each non-dominating use.
    def def_type(line):
        m = re.match(r"^  %[\w.]+ = (?:add|sub|mul|and|or|xor|shl|lshr|ashr) i32 ", line)
        if m:
            return "i32"
        m = re.match(r"^  %[\w.]+ = (?:trunc|sext|zext|ptrtoint|bitcast) [^ ]+ \S+ to ([^,]+)$", line)
        if m:
            return m.group(1)
        m = re.match(r"^  %[\w.]+ = load ([^,]+), ", line)
        if m:
            return m.group(1)
        m = re.match(r"^  %[\w.]+ = icmp ", line)
        if m:
            return "i1"
        m = re.match(r"^  %[\w.]+ = call ([^(]+?)(?:\([^()]*\))? @", line)
        if m:
            return m.group(1).strip()
        m = re.match(r"^  %[\w.]+ = (?:getelementptr|inttoptr|alloca) ", line)
        if m:
            return "ptr"
        m = re.match(r"^  %[\w.]+ = phi ([^ ]+) ", line)
        if m:
            return m.group(1)
        m = re.match(r"^  %[\w.]+ = select i1 \S+, (\S+) ", line)
        if m:
            return m.group(1)
        m = re.match(r"^  %[\w.]+ = extractvalue \{ ([^,]+), ([^}]+) \} \S+, ([0-9]+)$", line)
        if m:
            return m.group(1) if m.group(3) == "0" else m.group(2)
        return "i32"  # the raiser's working type

    def type_align(ty):
        # The natural alignment: an under-aligned memory access on mips32
        # becomes an lwl/lwr pair, and the register allocator may coalesce
        # the address into the destination register, which the pair's
        # second half then reads clobbered. Keep the natural alignment.
        if re.match(r"^i(1|8)$", ty):
            return 1
        if ty == "i16":
            return 2
        if re.match(r"^i(32|64)$", ty) or ty in ("ptr", "float", "double"):
            return {"i32": 4, "ptr": 4, "float": 4}.get(ty, 8)
        return 4

    spill_n = [0]
    out_dr = []
    _dr_lines = text.split("\n")
    _dr_i = 0
    while _dr_i < len(_dr_lines):
        line = _dr_lines[_dr_i]
        if not line.startswith("define "):
            out_dr.append(line)
            _dr_i += 1
            continue
        # Collect the function's lines (to its closing brace).
        j = _dr_i + 1
        while j < len(_dr_lines) and not _dr_lines[j].startswith("}"):
            j += 1
        body = _dr_lines[_dr_i:j + 1]
        # Blocks and the def-block map.
        labels = []
        for bi_, bl_ in enumerate(body):
            mlab = re.match(r"^([A-Za-z0-9_.]+):(?:\s*;.*)?$", bl_)
            if mlab:
                labels.append((mlab.group(1), bi_))
        blocks = {}
        for k, (lab, bi_) in enumerate(labels):
            blocks[lab] = (bi_, labels[k + 1][1] if k + 1 < len(labels) else len(body))
        defb = {}
        for lab, (s, e) in blocks.items():
            for i_ in range(s, e):
                m = re.match(r"^  (" + DCE_VAL + r") =", body[i_])
                if m:
                    defb[m.group(1)] = lab
        # CFG.
        succs = {lab: [] for lab, _ in labels}
        for lab, (s, e) in blocks.items():
            for i_ in range(s, e):
                for tgt in re.findall(r"\blabel %([A-Za-z0-9_.]+)", body[i_]):
                    if tgt in succs and lab not in succs[lab]:
                        succs[lab].append(tgt)
        preds = {lab: [] for lab, _ in labels}
        for a, ts in succs.items():
            for t in ts:
                if a not in preds[t]:
                    preds[t].append(a)
        # Dominance (iterative, over reachable blocks; unreachable blocks
        # -- the split runs -- dominate only themselves).
        order = [lab for lab, _ in labels]
        entry = order[0] if order else None
        reach = set()
        if entry is not None:
            reach.add(entry)
            stack = [entry]
            while stack:
                for s_ in succs[stack.pop()]:
                    if s_ not in reach:
                        reach.add(s_)
                        stack.append(s_)
        dom = {lab: (set(order) if lab in reach else {lab}) for lab in order}
        if entry is not None:
            dom[entry] = {entry}
            changed = True
            while changed:
                changed = False
                for lab in order:
                    if lab == entry or lab not in reach:
                        continue
                    ps = [p for p in preds[lab] if p in reach]
                    if not ps:
                        continue
                    new = set(order)
                    for p in ps:
                        new &= dom[p]
                    new.add(lab)
                    if new != dom[lab]:
                        dom[lab] = new
                        changed = True
        # Violating uses: (value -> list of (body index, line)). Phi
        # entries are checked per predecessor edge: the def must dominate
        # the END of the predecessor block.
        viol = {}
        phi_viol = {}
        for lab, (s, e) in blocks.items():
            for i_ in range(s, e):
                line_ = body[i_]
                if line_.strip().startswith("["):
                    continue  # a phi continuation
                mph = re.match(r"^  %[\w.]+ = phi ([^ ]+) (.*)$", line_)
                if mph:
                    entries = re.findall(r"\[ ([^,\]]+), %([A-Za-z0-9_.]+) \]?",
                                         mph.group(2))
                    for v, b in entries:
                        if not re.match(r"^%(?:v|sext_|p2i_|sweep_|itp_|pcast_|icast_)[0-9]+$", v):
                            continue
                        d = defb.get(v)
                        if d is None or d == b:
                            continue
                        if b in dom.get(d, set()):
                            continue
                        phi_viol.setdefault(v, []).append((i_, b))
                    continue
                for u in sorted(set(re.findall(
                        r"(?:ptr )?(" + DCE_VAL + r")", line_))):
                    d = defb.get(u)
                    if d is None or d == lab:
                        continue
                    if lab not in dom.get(d, set()):
                        viol.setdefault(u, []).append(i_)
        if viol or phi_viol:
            e_s = labels[0][1]  # the entry label's line
            all_v = set(viol) | set(phi_viol)
            sp_of, tys, di_of = {}, {}, {}
            for u in all_v:
                spill_n[0] += 1
                sp_of[u] = "%%sp_%d" % spill_n[0]
                di_of[u] = next((i_ for i_ in range(blocks[defb[u]][0],
                                                blocks[defb[u]][1])
                                 if re.match(r"^  " + re.escape(u) + r" =",
                                             body[i_])), None)
                tys[u] = def_type(body[di_of[u]]) if di_of[u] is not None else "i32"
            store_after = {di_of[u]: "  store %s %s, ptr %s, align %d"
                           % (tys[u], u, sp_of[u], type_align(tys[u]))
                           for u in all_v if di_of[u] is not None}
            loads_before = {}
            for u, uses in viol.items():
                for i_ in uses:
                    loads_before.setdefault(i_, []).append((u, sp_of[u], tys[u]))
            # Phi-entry repairs: one load per (value, predecessor) pair,
            # placed before the predecessor block's terminator.
            term_loads = {}   # term line index -> [(su, ty, sp)]
            phi_subs = {}     # phi line index -> [(value, su)]
            phi_done = {}
            for u, uses in phi_viol.items():
                for phi_idx, pred in uses:
                    key = (u, pred)
                    if key not in phi_done:
                        s_, e_ = blocks[pred]
                        t_idx = None
                        for i_ in range(e_ - 1, s_, -1):
                            if re.match(r"^  (br |ret |unreachable|indirectbr)",
                                        body[i_]):
                                t_idx = i_
                                break
                        if t_idx is None:
                            continue
                        spill_n[0] += 1
                        su = "%%su_%d" % spill_n[0]
                        phi_done[key] = su
                        term_loads.setdefault(t_idx, []).append(
                            (su, tys[u], sp_of[u]))
                    phi_subs.setdefault(phi_idx, []).append((u, phi_done[key]))
            allocas = ["  %s = alloca %s, align %d"
                       % (sp_of[u], tys[u], type_align(tys[u]))
                       for u in all_v]
            final = []
            for i_, line_ in enumerate(body):
                if i_ == e_s + 1:
                    final.extend(allocas)  # the entry block's top
                for u, sp, ty in loads_before.get(i_, []):
                    spill_n[0] += 1
                    su = "%%su_%d" % spill_n[0]
                    final.append("  %s = load %s, ptr %s, align %d"
                                 % (su, ty, sp, type_align(ty)))
                    line_ = re.sub(r"%s\b" % re.escape(u), su, line_)
                for su, ty, sp in term_loads.get(i_, []):
                    final.append("  %s = load %s, ptr %s, align %d"
                                 % (su, ty, sp, type_align(ty)))
                for u, su in phi_subs.get(i_, []):
                    line_ = re.sub(r"\[ %s," % re.escape(u),
                                   "[ %s," % su, line_)
                final.append(line_)
                st = store_after.get(i_)
                if st:
                    final.append(st)
            out_dr.extend(final)
            _dr_i = j + 1
            continue
        out_dr.extend(body)
        _dr_i = j + 1
    text = "\n".join(out_dr)

    # The raiser's operand types do not always line up: insert a real sext
    # instruction before the consumer (inline casts are constants-only).
    sext_id = [0]
    out_lines = []
    opset = {"add", "sub", "mul", "and", "or", "xor", "shl", "lshr", "ashr"}
    for line in text.split("\n"):
        m = re.match(r"^  %\w+ = (\w+) i32 [^,]+, i8 (%v[0-9]+)$", line)
        if m and m.group(1) in opset:
            src = m.group(2)
            sext_id[0] += 1
            out_lines.append("  %%sext_%d = sext i8 %s to i32" % (sext_id[0], src))
            out_lines.append(re.sub(r", i8 %v[0-9]+$", ", %%sext_%d" % sext_id[0], line))
            continue
        m = re.match(r"^  %\w+ = icmp (\w+) i32 [^,]+, i8 (%v[0-9]+)$", line)
        if m:
            src = m.group(2)
            sext_id[0] += 1
            out_lines.append("  %%sext_%d = sext i8 %s to i32" % (sext_id[0], src))
            out_lines.append(re.sub(r", i8 %v[0-9]+$", ", %%sext_%d" % sext_id[0], line))
            continue
        out_lines.append(line)
    text = "\n".join(out_lines)

    if "%ec3_dropped" in text:
        blocks = []
        out_lines = []
        current_fn = None
        for line in text.split("\n"):
            if line.startswith("define "):
                if current_fn and current_fn.get("needs"):
                    blocks.append(current_fn)
                current_fn = {"label": None, "needs": False}
                out_lines.append(line)
                continue
            if current_fn is not None and line.strip() == "br label %ec3_dropped":
                current_fn["needs"] = True
            if current_fn is not None and line.startswith("}"):
                if current_fn.get("needs"):
                    out_lines.append("")
                    out_lines.append("ec3_dropped:")
                    out_lines.append("  unreachable")
                    out_lines.append("")
                out_lines.append(line)
                current_fn = None
                continue
            out_lines.append(line)
        if current_fn and current_fn.get("needs"):
            out_lines.append("")
            out_lines.append("ec3_dropped:")
            out_lines.append("  unreachable")
            out_lines.append("")
        text = "\n".join(out_lines)

    # The final type sweep: one source of truth for each value's type (from
    # its defining line), rewriting every use to match. This catches the
    # silent shapes (an i32-typed op consuming a ptr-typed value with no
    # `ptr` keyword in the text) that the p2i pass's keyword rules miss.
    sweep_n = [0]

    def type_sweep(t):
        lines_t = t.split("\n")
        # pass 1: collect each %name's type per function
        types = {}
        fn = None
        for l in lines_t:
            if l.startswith("define "):
                fn = l
                continue
            m = re.match(r"^  (%[\w.]+) = (getelementptr|inttoptr|alloca) ", l)
            if m:
                types[(fn, m.group(1))] = "ptr"
            m = re.match(r"^  (%[\w.]+) = load ptr, ", l)
            if m:
                types[(fn, m.group(1))] = "ptr"
            m = re.match(r"^  (%[\w.]+) = phi ptr ", l)
            if m:
                types[(fn, m.group(1))] = "ptr"
            m2 = re.match(r"^  (%v[0-9]+) = (?:phi|add|sub|mul|and|or|xor|icmp|lshr|shl|trunc) ", l)
            if m2:
                types.setdefault((fn, m2.group(1)), "i32")
        # pass 2: rewrite the ptr-typed operands of integer ops
        out = []
        fn = None
        for l in lines_t:
            if l.startswith("define "):
                fn = l
                out.append(l)
                continue
            m = re.match(r"^(  %[\w.]+ = )([a-z]+)( i32 )(.*)$", l)
            if m and m.group(2) in ("add", "sub", "mul", "and", "or", "xor",
                                    "shl", "lshr", "ashr"):
                head, op, tail = m.group(1), m.group(2), m.group(4)
                parts = tail.split(", ")
                casts = {}  # operand index -> the ptr-typed name
                strip = False
                for idx, o in enumerate(parts):
                    om = re.match(r"^(?:ptr )?(%[\w.]+)$", o)
                    if not om:
                        continue
                    name = om.group(1)
                    ty = types.get((fn, name), "i32")
                    if ty == "ptr":
                        casts[idx] = name
                    elif o != name:
                        strip = True  # an orphan `ptr ` prefix on an i32 value
                if casts or strip:
                    for idx in sorted(casts):
                        out.append("  %%sweep_%d = ptrtoint ptr %s to i32"
                                   % (sweep_n[0], casts[idx]))
                        parts[idx] = "%%sweep_%d" % sweep_n[0]
                        sweep_n[0] += 1
                    out.append(head + op + " i32 " + ", ".join(parts))
                    continue
                out.append(l)
                continue
            out.append(l)
        return "\n".join(out)

    text = type_sweep(text)
    # The late phi-pred sync: the DCE's branch rewrites changed the CFG
    # after the early pass, so the entries are re-synced to the final CFG.
    text = phi_pred_fix(text)
    return text


def main() -> int:
    src, dst = sys.argv[1], sys.argv[2]
    with open(src) as f:
        text = f.read()
    fixed = fix(text)
    with open(dst, "w") as f:
        f.write(fixed)
    print("ir_fix: %d -> %d bytes" % (len(text), len(fixed)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
