#!/usr/bin/env python3
"""asmdiff.py -- compares two pieces of x64 machine code, instruction by instruction (used by tools/score.py).

Compares two raw machine-code blobs (OURS = from the build, THEIRS = the
original, from your own exe) and reports how well they match.

ONE disassembler (capstone) decodes BOTH blobs, so the comparison never
depends on two tools formatting instructions differently. Each instruction is
normalized so that layout-dependent fields -- relative branch targets,
RIP-relative data displacements, and address-like immediates -- are masked on
BOTH sides. That lets us judge codegen equality independently of where things
landed in memory (which always differs between a .obj and the linked exe).

Two scores (objdiff-style):

  instr_eq%  (PRIMARY) -- positional equality of the NORMALIZED instruction
             stream over max(len_ours, len_theirs). 100% => structurally
             identical codegen (same instructions, same real operands, modulo
             addresses). This is the "matched" bar.

  byte_eq%   (SECONDARY) -- positional equality of raw bytes after zeroing the
             masked operand byte ranges on both sides, over max length. 100%
             together with instr_eq%==100 => byte-perfect modulo relocation.

Usage:
  python asmdiff.py OURS.bin THEIRS.bin --ours-base 0x0 --theirs-base 0x140001000 \
      [--json out.json] [--quiet]

Both blobs are decoded as a flat run of instructions starting at their base.
Requires: pip install capstone
"""
import argparse
import json
import sys

try:
    from capstone import (
        Cs, CS_ARCH_X86, CS_MODE_64, CS_OP_REG, CS_OP_IMM, CS_OP_MEM,
    )
    from capstone.x86 import X86_REG_RIP, X86_REG_INVALID
except ImportError:
    sys.stderr.write("ERROR: capstone not installed. Run: pip install capstone\n")
    sys.exit(2)

# image range of the retail exe (image_base .. image_base + ~38 MB), used to
# recognise absolute addresses baked into immediates.
IMAGE_BASE = 0x140000000
IMAGE_END = 0x140000000 + 0x2600000

# Mnemonics whose single immediate operand is a relative branch target.
BRANCH_MNEMONICS = {
    "call", "jmp", "ja", "jae", "jb", "jbe", "jc", "jcxz", "jecxz", "jrcxz",
    "je", "jg", "jge", "jl", "jle", "jna", "jnae", "jnb", "jnbe", "jnc",
    "jne", "jng", "jnge", "jnl", "jnle", "jno", "jnp", "jns", "jnz", "jo",
    "jp", "jpe", "jpo", "js", "jz", "loop", "loope", "loopne",
}


def disasm(blob, base):
    md = Cs(CS_ARCH_X86, CS_MODE_64)
    md.detail = True
    md.skipdata = True  # don't choke on trailing padding / data
    return list(md.disasm(bytes(blob), base))


def _addr_like(val):
    return IMAGE_BASE <= (val & 0xFFFFFFFFFFFFFFFF) < IMAGE_END


def normalize(insn, mask=()):
    """Return (token, masked_bytes).

    token: a layout-independent string key for the instruction.
    masked_bytes: the instruction's bytes with layout-dependent operand bytes
                  zeroed, so raw-byte comparison ignores addresses/relocations.
    mask: subset of {"imm", "disp"} -- fields that carry a SECREL fixup (a TLS
          slot offset the linker fills in), tokenized as <secrel> and zeroed.
    """
    mn = insn.mnemonic
    raw = bytearray(insn.bytes)
    # byte offsets of the imm / disp fields within this instruction
    imm_off = insn.imm_offset if hasattr(insn, "imm_offset") else 0
    imm_size = insn.imm_size if hasattr(insn, "imm_size") else 0
    disp_off = insn.disp_offset if hasattr(insn, "disp_offset") else 0
    disp_size = insn.disp_size if hasattr(insn, "disp_size") else 0
    if disp_size == 2:         # capstone's answer behind a 0x66 prefix; 64-bit code has only 1 or 4
        disp_size = 4

    parts = [mn]
    is_branch = mn in BRANCH_MNEMONICS
    try:
        operands = insn.operands
    except Exception:
        operands = []

    for op in operands:
        if op.type == CS_OP_REG:
            parts.append(insn.reg_name(op.reg))
        elif op.type == CS_OP_IMM:
            if "imm" in mask and imm_size:
                parts.append("<secrel>")
                for i in range(imm_off, min(imm_off + imm_size, len(raw))):
                    raw[i] = 0
            elif is_branch:
                parts.append("<rel>")
                # mask the relative displacement bytes
                if imm_size:
                    for i in range(imm_off, min(imm_off + imm_size, len(raw))):
                        raw[i] = 0
            elif _addr_like(op.imm):
                parts.append("<addr>")
                if imm_size:
                    for i in range(imm_off, min(imm_off + imm_size, len(raw))):
                        raw[i] = 0
            else:
                # a genuine literal constant -- must match
                parts.append("#%#x" % (op.imm & 0xFFFFFFFFFFFFFFFF))
        elif op.type == CS_OP_MEM:
            m = op.mem
            base_reg = insn.reg_name(m.base) if m.base != X86_REG_INVALID else "0"
            idx_reg = insn.reg_name(m.index) if m.index != X86_REG_INVALID else "0"
            if m.base == X86_REG_RIP:
                # RIP-relative data reference: displacement depends on layout.
                parts.append("[rip+<disp>*%d+%s]" % (m.scale, idx_reg))
                if disp_size:
                    for i in range(disp_off, min(disp_off + disp_size, len(raw))):
                        raw[i] = 0
            elif "disp" in mask and disp_size:
                parts.append("[%s+%s*%d+<secrel>]" % (base_reg, idx_reg, m.scale))
                for i in range(disp_off, min(disp_off + disp_size, len(raw))):
                    raw[i] = 0
            else:
                # stack / struct offset: the displacement is MEANINGFUL, keep it.
                parts.append("[%s+%s*%d+%#x]" % (base_reg, idx_reg, m.scale, m.disp & 0xFFFFFFFF))
        else:
            parts.append("?")
    return " ".join(parts), bytes(raw)


def _secrel_mask(ins, rel):
    """Which of ins's fields a SECREL fixup at insn-relative offsets `rel` covers."""
    m = set()
    if getattr(ins, "imm_size", 0) and ins.imm_offset in rel:
        m.add("imm")
    if getattr(ins, "disp_size", 0) and ins.disp_offset in rel:
        m.add("disp")
    return m


def analyze(blob, base, secrel=()):
    """Tokens + masked bytes. `secrel`: blob offsets of SECREL fixups (ours only)."""
    insns = disasm(blob, base)
    tokens = []
    masked = []        # per-instruction masked bytes
    secrel_idx = set()  # indices of instructions with a SECREL-masked field
    decoded_bytes = 0
    for ins in insns:
        if ins.id == 0:   # capstone skipdata ".byte" -- has no detail; treat as data
            tokens.append(("(data)", ins.address, ins.bytes.hex(), ".byte"))
            masked.append(bytes(ins.bytes))
            decoded_bytes += ins.size
            continue
        mask = ()
        if secrel:
            o = ins.address - base
            mask = _secrel_mask(ins, {r - o for r in secrel if o <= r < o + ins.size})
            if mask:
                secrel_idx.add(len(tokens))
        tok, mb = normalize(ins, mask)
        tokens.append((tok, ins.address, ins.bytes.hex(), "%s %s" % (ins.mnemonic, ins.op_str)))
        masked.append(mb)
        decoded_bytes += ins.size
    return tokens, masked, decoded_bytes, insns, secrel_idx


def _pair_secrel(o_tok, ot_idx, t_tok, t_masked, t_insns):
    """Retail has the linked TLS offset where ours has a SECREL fixup (0 in the .obj).
    For each mismatch hunk holding one of OUR secrel instructions, align the hunk
    with retail instructions masked the same way, and adopt the masked retail
    token/bytes for every retail instruction that lands opposite a secrel one.
    Retail instructions not paired with a secrel instruction are left untouched."""
    import difflib
    if not ot_idx:
        return
    sm = difflib.SequenceMatcher(a=o_tok, b=t_tok, autojunk=False)
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag == "equal" or j1 == j2:
            continue
        mine = [i for i in range(i1, i2) if i in ot_idx]
        if not mine:
            continue
        want = {o_tok[i] for i in mine}
        alt = {}
        sub_t = []
        for j in range(j1, j2):
            ins = t_insns[j]
            hit = None
            if ins.id != 0:
                for m in ({"imm"}, {"disp"}, {"imm", "disp"}):
                    tok, mb = normalize(ins, m)
                    if tok in want:
                        hit = (tok, mb)
                        break
            if hit:
                alt[j] = hit
            sub_t.append(hit[0] if hit else t_tok[j])
        if not alt:
            continue
        sub = difflib.SequenceMatcher(a=o_tok[i1:i2], b=sub_t, autojunk=False)
        for blk in sub.get_matching_blocks():
            for k in range(blk.size):
                i, j = i1 + blk.a + k, j1 + blk.b + k
                if i in ot_idx and j in alt:
                    t_tok[j], t_masked[j] = alt[j]


BYTE_LCS_MAX = 4096   # masked bytes; above this the byte LCS is anchored on the instruction alignment


def pct(n, d):
    return 100.0 * n / d if d else 0.0


def compare(ours, ours_base, theirs, theirs_base, ours_secrel=()):
    """ours_secrel: offsets into `ours` of SECREL/SECREL7 relocation fields (TLS slot
    offsets); those fields are masked on ours and on the aligned retail instruction."""
    import difflib
    ot, omb, odec, _oins, osec = analyze(ours, ours_base, ours_secrel)
    tt, tmb, tdec, tins, _ = analyze(theirs, theirs_base)

    # LCS alignment on the normalized instruction tokens (objdiff-style), so a
    # single inserted/removed instruction does not cascade into a total mismatch.
    o_tok = [x[0] for x in ot]
    t_tok = [x[0] for x in tt]
    _pair_secrel(o_tok, osec, t_tok, tmb, tins)
    ob, tb = b"".join(omb), b"".join(tmb)
    sm = difflib.SequenceMatcher(a=o_tok, b=t_tok, autojunk=False)
    matched = sum(b.size for b in sm.get_matching_blocks())
    n = max(len(o_tok), len(t_tok)) or 1

    # aligned side-by-side rows + first divergence
    rows = []
    first_div = None
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag == "equal":
            for k in range(i2 - i1):
                o = ot[i1 + k]; t = tt[j1 + k]
                rows.append({"match": True, "ours": {"text": o[3], "bytes": o[2]},
                             "theirs": {"text": t[3], "bytes": t[2]}})
        else:
            if first_div is None:
                first_div = len(rows)
            span = max(i2 - i1, j2 - j1)
            for k in range(span):
                o = ot[i1 + k] if i1 + k < i2 else None
                t = tt[j1 + k] if j1 + k < j2 else None
                rows.append({"match": False,
                             "ours": None if o is None else {"text": o[3], "bytes": o[2]},
                             "theirs": None if t is None else {"text": t[3], "bytes": t[2]}})

    # byte-eq over masked streams, also LCS-aligned (opcode bytes). A whole-stream byte LCS is roughly quadratic
    # (a 15 KB function took hours per flag set), so large functions are byte-aligned region by region along the
    # instruction alignment above instead.
    if max(len(ob), len(tb)) <= BYTE_LCS_MAX:
        bsm = difflib.SequenceMatcher(a=ob, b=tb, autojunk=False)
        bmatched = sum(b.size for b in bsm.get_matching_blocks())
    else:
        bmatched = 0
        for tag, i1, i2, j1, j2 in sm.get_opcodes():
            a, b = b"".join(omb[i1:i2]), b"".join(tmb[j1:j2])
            if a == b:
                bmatched += len(a)
            elif a and b:   # (a region that is itself huge falls back to difflib's junk heuristic)
                big = max(len(a), len(b)) > BYTE_LCS_MAX
                bmatched += sum(m.size for m in difflib.SequenceMatcher(a=a, b=b, autojunk=big)
                                .get_matching_blocks())
    bn = max(len(ob), len(tb)) or 1

    instr_eq = pct(matched, n)
    byte_eq = pct(bmatched, bn)
    verdict = ("byte-match" if instr_eq == 100.0 and byte_eq == 100.0 else
               "structural-match" if instr_eq == 100.0 else
               "partial" if instr_eq >= 50.0 else "fail")
    return {
        "instr_eq_pct": round(instr_eq, 2),
        "byte_eq_pct": round(byte_eq, 2),
        "matched_instrs": matched,
        "n_ours": len(ot),
        "n_theirs": len(tt),
        "bytes_ours": len(ob),
        "bytes_theirs": len(tb),
        "decoded_bytes_ours": odec,
        "decoded_bytes_theirs": tdec,
        "first_divergence": first_div,
        "verdict": verdict,
        "rows": rows,
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ours")
    ap.add_argument("theirs")
    ap.add_argument("--ours-base", default="0x0")
    ap.add_argument("--theirs-base", default="0x140001000")
    ap.add_argument("--ours-secrel", default="",
                    help="comma-separated offsets in OURS of SECREL fixup fields (TLS)")
    ap.add_argument("--json")
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args()

    with open(a.ours, "rb") as f:
        ours = f.read()
    with open(a.theirs, "rb") as f:
        theirs = f.read()

    secrel = [int(x, 0) for x in a.ours_secrel.split(",") if x.strip()]
    res = compare(ours, int(a.ours_base, 0), theirs, int(a.theirs_base, 0), secrel)
    if a.json:
        with open(a.json, "w") as f:
            json.dump(res, f, indent=2)

    print("instr_eq=%.2f%%  byte_eq=%.2f%%  verdict=%s  (ours %d insn / theirs %d insn)"
          % (res["instr_eq_pct"], res["byte_eq_pct"], res["verdict"],
             res["n_ours"], res["n_theirs"]))
    if not a.quiet and res["instr_eq_pct"] < 100.0:
        fd = res["first_divergence"] or 0
        print("first divergence at row %s (ours | theirs):" % fd)
        for idx, row in enumerate(res["rows"][max(0, fd - 2): fd + 10]):
            mark = "  " if row["match"] else ">>"
            o = row["ours"]["text"] if row["ours"] else "--"
            t = row["theirs"]["text"] if row["theirs"] else "--"
            print("%s %-34s | %-34s" % (mark, o, t))
    return 0 if res["instr_eq_pct"] == 100.0 else 1


if __name__ == "__main__":
    sys.exit(main())
