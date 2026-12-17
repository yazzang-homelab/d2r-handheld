#!/usr/bin/env python3
"""GLSL ES 3.20 optimizer for shaders produced by maxwell2glsl.py.

Can be imported as a library (`optimize_glsl(text)`) or run directly as a CLI:
  mx_opt.py IN.glsl [-o OUT.glsl]
  mx_opt.py --dir IN_DIR --out OUT_DIR
"""
import math
import os
import re
import struct
import sys

# ---------------------------------------------------------------------------
# Constant folding & algebraic simplification helpers
# ---------------------------------------------------------------------------

_F_CONST_RE = re.compile(r'\bF\((0x[0-9a-fA-F]+u|[0-9]+u)\)')
_REG_RE = re.compile(r'\br(\d+)\b')
_FREG_RE = re.compile(r'\bf(\d+)\b')
_PRED_RE = re.compile(r'\bp(\d+)\b')
_CC_RE = re.compile(r'\bcc_([zsc])\b')
_F_REG_READ_RE = re.compile(r'\bF\(r(\d+)\)')
_UINT_CONST_RE = re.compile(r'^(0x[0-9a-fA-F]+u|[0-9]+u)$')
_SIMPLE_ATOM_RE = re.compile(r'^(?:[a-zA-Z_]\w*(?:\.[xyzw]{1,4})?|\d+(?:\.\d+)?(?:e[+-]?\d+)?|\([^()]+\))$')
_R_ASSIGN_RE = re.compile(r'^r(\d+)\s*=\s*(.+);$')
_R_WRITE_RE = re.compile(r'^r(\d+)\s*=')
_R_COPY_RE = re.compile(r'^r(\d+)$')
_R_T_ASSIGN_RE = re.compile(r'^r(\d+)\s*=\s*t_\.[xyzw];$')
_GEN_ASSIGN_RE = re.compile(r'^([a-zA-Z_]\w*(?:\.[xyzw]+)?)\s*=\s*(.+);$')
_NEG_NEG_RE = re.compile(r'\(-\(-([a-zA-Z_]\w*(?:\.[xyzw])?)\)\)')
_ADD_NEG_RE = re.compile(r' \+ \(-([a-zA-Z_]\w*(?:\.[xyzw])?|\d+\.\d+)\)')
_NEG_ADD_RE = re.compile(r'^\(-([a-zA-Z_]\w*(?:\.[xyzw])?)\) \+ ([a-zA-Z_]\w*(?:\.[xyzw])?)$')
_ADD_ZERO_U_RE = re.compile(r'\b([a-zA-Z_]\w*) \+ 0u\b')
_MUL_ONE_R_RE = re.compile(r'^([a-zA-Z_]\w*(?:\.[xyzw])?) \* 1\.0$')
_MUL_ONE_L_RE = re.compile(r'^1\.0 \* ([a-zA-Z_]\w*(?:\.[xyzw])?)$')
_ADD_ZERO_R_RE = re.compile(r'^([a-zA-Z_]\w*(?:\.[xyzw])?) [+-] 0\.0$')
_ADD_ZERO_L_RE = re.compile(r'^0\.0 \+ ([a-zA-Z_]\w*(?:\.[xyzw])?)$')
_DBL_NOT_RE = re.compile(r'!!(p\d+|cc_[zsc])')

# Side-effecting expressions on RHS that must never be eliminated by DSE
_SIDE_EFFECT_RE = re.compile(
    r'\b(?:discard|stg|imageStore|barrier|memoryBarrier\w*|atomic\w*|g_\w+)\b'
)


def uint_to_float_literal(uval):
    """Convert a 32-bit uint to a bit-exact GLSL float literal, or None for NaN/Inf/subnormal."""
    exp = (uval >> 23) & 0xff
    frac = uval & 0x7fffff
    if exp == 0xff:
        return None  # NaN or Inf
    if exp == 0 and frac != 0:
        return None  # subnormal
    if uval == 0:
        return '0.0'
    if uval == 0x80000000:
        return '(-0.0)'
    f = struct.unpack('<f', struct.pack('<I', uval))[0]
    if math.isnan(f) or math.isinf(f):
        return None
    # Try compact representation first, then %.9g; verify exact float32 bit round-trip
    for cand in (repr(f), '%.9g' % f):
        if '.' not in cand and 'e' not in cand and 'E' not in cand:
            cand += '.0'
        try:
            rt = struct.unpack('<I', struct.pack('<f', float(cand)))[0]
        except (ValueError, OverflowError):
            continue
        if rt == uval:
            return ('(%s)' % cand) if cand.startswith('-') else cand
    return None


def parse_uint_literal(s):
    if s.endswith('u'):
        s = s[:-1]
    return int(s, 16) if s.startswith('0x') or s.startswith('0X') else int(s)


def _find_matching_paren(s, open_idx):
    depth = 0
    for i in range(open_idx, len(s)):
        c = s[i]
        if c == '(':
            depth += 1
        elif c == ')':
            depth -= 1
            if depth == 0:
                return i
    return -1


def strip_outer_parens(s):
    s = s.strip()
    while len(s) >= 2 and s[0] == '(' and _find_matching_paren(s, 0) == len(s) - 1:
        s = s[1:-1].strip()
    return s


def _strip_call_wrapper(s, outer_prefix, inner_prefix):
    """Replace outer(inner(X)) -> X whenever X has balanced parens."""
    out = []
    i = 0
    n = len(s)
    combo = outer_prefix + inner_prefix
    clen = len(combo)
    while i < n:
        idx = s.find(combo, i)
        if idx < 0:
            out.append(s[i:])
            break
        # Ensure word boundary before outer_prefix
        if idx > 0 and (s[idx - 1].isalnum() or s[idx - 1] == '_'):
            out.append(s[i:idx + 1])
            i = idx + 1
            continue
        outer_open = idx + len(outer_prefix) - 1
        outer_close = _find_matching_paren(s, outer_open)
        inner_open = idx + clen - 1
        inner_close = _find_matching_paren(s, inner_open)
        if outer_close > 0 and inner_close == outer_close - 1:
            out.append(s[i:idx])
            out.append(s[inner_open + 1:inner_close])
            i = outer_close + 1
        else:
            out.append(s[i:idx + 1])
            i = idx + 1
    return ''.join(out)


def simplify_expr(expr):
    """Apply bit-exact constant folding and safe algebraic simplifications to a GLSL expression."""
    # 1. Fold F(0x...u) / F(0u) -> float literal
    def _fold_fconst(m):
        uval = parse_uint_literal(m.group(1))
        lit = uint_to_float_literal(uval)
        return lit if lit is not None else m.group(0)

    expr = _F_CONST_RE.sub(_fold_fconst, expr)

    # 2. Eliminate direct U(F(x)) and F(U(x))
    if 'U(F(' in expr:
        expr = _strip_call_wrapper(expr, 'U(', 'F(')
    if 'F(U(' in expr:
        expr = _strip_call_wrapper(expr, 'F(', 'U(')

    # 3. Safe algebraic simplifications
    if '(-(-' in expr:
        expr = _NEG_NEG_RE.sub(r'\1', expr)
    if ' + (-' in expr:
        expr = _ADD_NEG_RE.sub(r' - \1', expr)
    if expr.startswith('(-'):
        m = _NEG_ADD_RE.match(expr)
        if m:
            expr = '%s - %s' % (m.group(2), m.group(1))
    if ' + 0u' in expr:
        expr = _ADD_ZERO_U_RE.sub(r'\1', expr)
    if '1.0' in expr:
        m = _MUL_ONE_R_RE.match(expr)
        if m:
            expr = m.group(1)
        else:
            m = _MUL_ONE_L_RE.match(expr)
            if m:
                expr = m.group(1)
    if '0.0' in expr:
        m = _ADD_ZERO_R_RE.match(expr)
        if m:
            expr = m.group(1)
        else:
            m = _ADD_ZERO_L_RE.match(expr)
            if m:
                expr = m.group(1)
    if 'true' in expr:
        expr = expr.replace(' && true', '').replace('true && ', '')
    if 'false' in expr:
        expr = expr.replace(' || false', '').replace('false || ', '')
    if '!!' in expr:
        expr = _DBL_NOT_RE.sub(r'\1', expr)
    return expr


def negate_cond(cond):
    cond = cond.strip()
    if cond.startswith('!') and re.match(r'^!(?:p\d+|cc_[zsc])$', cond):
        return cond[1:]
    if re.match(r'^(?:p\d+|cc_[zsc])$', cond):
        return '!' + cond
    return '!(%s)' % cond


# ---------------------------------------------------------------------------
# AST for main() body
# ---------------------------------------------------------------------------

class Stmt:
    pass


class Raw(Stmt):
    __slots__ = ('text',)
    def __init__(self, text):
        self.text = text


class Scope(Stmt):
    """A `{ ... }` block (e.g., texture fetch, bool c_, uint temp)."""
    __slots__ = ('stmts',)
    def __init__(self, stmts):
        self.stmts = stmts


class If(Stmt):
    __slots__ = ('cond', 'then_body', 'else_body')
    def __init__(self, cond, then_body, else_body=None):
        self.cond = cond
        self.then_body = then_body
        self.else_body = else_body


class Loop(Stmt):
    __slots__ = ('header', 'body')
    def __init__(self, header, body):
        self.header = header
        self.body = body


def parse_stmts(lines, i=0):
    """Parse indented lines from maxwell2glsl.py into a list of Stmt nodes."""
    stmts = []
    n = len(lines)
    while i < n:
        s = lines[i].strip()
        if not s:
            i += 1
            continue
        if s == '}':
            return stmts, i + 1
        # if (...) {
        m_if = re.match(r'^if \((.+)\) \{$', s)
        if m_if:
            then_body, i = parse_stmts(lines, i + 1)
            else_body = None
            if i < n and lines[i].strip() == 'else {':
                else_body, i = parse_stmts(lines, i + 1)
            stmts.append(If(m_if.group(1), then_body, else_body))
            continue
        # for (...) {
        if s.startswith('for (') and s.endswith('{'):
            body, i = parse_stmts(lines, i + 1)
            stmts.append(Loop(s[:-1].strip(), body))
            continue
        # Single-line `{ ... }`
        if s.startswith('{') and s.endswith('}') and s.count('{') == 1 and s.count('}') == 1:
            inner = s[1:-1].strip()
            stmts.append(Scope([Raw(inner)] if inner else []))
            i += 1
            continue
        # Multi-line `{ first_stmt` ... `}`
        if s.startswith('{'):
            first = s[1:].strip()
            body, i = parse_stmts(lines, i + 1)
            if first:
                body.insert(0, Raw(first))
            stmts.append(Scope(body))
            continue
        stmts.append(Raw(s))
        i += 1
    return stmts, i


def emit_stmts(stmts, indent='\t'):
    """Serialize Stmt list back to GLSL lines."""
    out = []
    for st in stmts:
        if isinstance(st, Raw):
            out.append(indent + st.text)
        elif isinstance(st, Scope):
            if not st.stmts:
                continue
            if len(st.stmts) == 1 and isinstance(st.stmts[0], Raw):
                out.append(indent + '{ ' + st.stmts[0].text + ' }')
            else:
                first = st.stmts[0]
                if isinstance(first, Raw):
                    out.append(indent + '{ ' + first.text)
                    out.extend(emit_stmts(st.stmts[1:], indent))
                    out.append(indent + '}')
                else:
                    out.append(indent + '{')
                    out.extend(emit_stmts(st.stmts, indent + '\t'))
                    out.append(indent + '}')
        elif isinstance(st, If):
            if not st.then_body and not st.else_body:
                continue
            if not st.then_body and st.else_body:
                out.append(indent + 'if (%s) {' % negate_cond(st.cond))
                out.extend(emit_stmts(st.else_body, indent + '\t'))
                out.append(indent + '}')
            else:
                out.append(indent + 'if (%s) {' % st.cond)
                out.extend(emit_stmts(st.then_body, indent + '\t'))
                if st.else_body:
                    out.append(indent + '} else {')
                    out.extend(emit_stmts(st.else_body, indent + '\t'))
                out.append(indent + '}')
        elif isinstance(st, Loop):
            out.append(indent + st.header + ' {')
            out.extend(emit_stmts(st.body, indent + '\t'))
            out.append(indent + '}')
    return out


# ---------------------------------------------------------------------------
# Pass 1: Scope & Expression Simplification
# ---------------------------------------------------------------------------

def simplify_ast(stmts):
    """Simplify `{ bool c_ = expr; pN = c_; }` and apply simplify_expr everywhere."""
    out = []
    for st in stmts:
        if isinstance(st, Scope):
            inner = simplify_ast(st.stmts)
            # Collapse `{ bool c_ = <expr>; pN = c_; }` -> `pN = <expr>;`
            if (len(inner) == 2 and isinstance(inner[0], Raw) and isinstance(inner[1], Raw)
                    and inner[0].text.startswith('bool c_ = ') and inner[0].text.endswith(';')):
                cexpr = strip_outer_parens(inner[0].text[len('bool c_ = '):-1])
                m_p = re.match(r'^(p\d+)\s*=\s*(!?)c_;$', inner[1].text)
                if m_p:
                    rhs = ('!(%s)' % cexpr) if m_p.group(2) else cexpr
                    out.append(Raw('%s = %s;' % (m_p.group(1), simplify_expr(rhs))))
                    continue
            if inner:
                out.append(Scope(inner))
        elif isinstance(st, If):
            cond = simplify_expr(st.cond)
            tb = simplify_ast(st.then_body)
            eb = simplify_ast(st.else_body) if st.else_body is not None else None
            if tb or eb:
                out.append(If(cond, tb, eb))
        elif isinstance(st, Loop):
            out.append(Loop(st.header, simplify_ast(st.body)))
        elif isinstance(st, Raw):
            txt = st.text
            # Simplify RHS of assignments: `lhs = rhs;`
            m_asgn = re.match(r'^([a-zA-Z_]\w*(?:\.[xyzw]+)?)\s*=\s*(.+);$', txt)
            if m_asgn:
                lhs, rhs = m_asgn.group(1), m_asgn.group(2)
                rhs = simplify_expr(rhs)
                if lhs.startswith('r') and lhs[1:].isdigit():
                    # Check `rN = U((expr));`
                    if rhs.startswith('U(') and _find_matching_paren(rhs, 1) == len(rhs) - 1:
                        inner = strip_outer_parens(rhs[2:-1])
                        rhs = 'U(%s)' % simplify_expr(inner)
                out.append(Raw('%s = %s;' % (lhs, rhs)))
            else:
                out.append(Raw(simplify_expr(txt)))
    return out


# ---------------------------------------------------------------------------
# Pass 2: Acyclic CFG Structuring & Single-Block Collapse
# ---------------------------------------------------------------------------

def structure_acyclic_cfg(stmts):
    """Replace acyclic `int pc = 0; if (pc == 0) ...` with structured if/else (zero duplication)."""
    # Find `int pc = 0;` at top level
    pc_idx = None
    for idx, st in enumerate(stmts):
        if isinstance(st, Raw) and st.text == 'int pc = 0;':
            pc_idx = idx
            break
    if pc_idx is None:
        return stmts

    prefix = stmts[:pc_idx]
    rest = stmts[pc_idx + 1:]

    # Bail if there's a dispatch loop, brx_, or runtime stacks
    for st in rest:
        if isinstance(st, Loop):
            return stmts
        if isinstance(st, Raw) and ('brx_' in st.text or 'ssy_' in st.text or 'pbk_' in st.text):
            return stmts

    # Separate `if (pc == N)` blocks and trailing finish statements (e.g., o_color0 = ...)
    blocks = {}
    block_order = []
    suffix = []
    seen_non_block = False
    for st in rest:
        if not seen_non_block and isinstance(st, If) and st.else_body is None:
            m = re.match(r'^pc == (\d+)$', st.cond)
            if m:
                bid = int(m.group(1))
                blocks[bid] = st.then_body
                block_order.append(bid)
                continue
        seen_non_block = True
        suffix.append(st)

    if not blocks or 0 not in blocks:
        return stmts

    # Verify no pc references in suffix
    for st in suffix:
        if _stmt_mentions(st, 'pc'):
            return stmts

    # Parse terminator of each block
    parsed = {}
    for bid in block_order:
        body = blocks[bid]
        if not body or not isinstance(body[-1], Raw):
            return stmts
        last = body[-1].text
        # Make sure no other statement in body touches pc
        for s in body[:-1]:
            if _stmt_mentions(s, 'pc'):
                return stmts
        m1 = re.match(r'^pc = (\d+);$', last)
        m2 = re.match(r'^pc = (.+) \? (\d+) : (\d+);$', last)
        if m1:
            parsed[bid] = (body[:-1], ('jmp', int(m1.group(1))))
        elif m2:
            parsed[bid] = (body[:-1], ('br', m2.group(1), int(m2.group(2)), int(m2.group(3))))
        else:
            return stmts

    all_nodes = sorted(parsed.keys())
    end = max(all_nodes) + 1

    # Single-block collapse!
    if len(all_nodes) == 1 and all_nodes[0] == 0:
        body0, term0 = parsed[0]
        if term0[0] == 'jmp' and term0[1] == end:
            return prefix + body0 + suffix

    # Verify strictly forward edges (acyclic)
    succs = {}
    for b in all_nodes:
        term = parsed[b][1]
        s = [term[1]] if term[0] == 'jmp' else [term[2], term[3]]
        for t in s:
            if t <= b:
                return stmts
        succs[b] = s

    # Compute post-dominators
    all_set = set(all_nodes) | {end}
    pdom = {end: {end}}
    for b in reversed(all_nodes):
        inter = set(all_set)
        for t in succs[b]:
            inter &= pdom.get(t, {t})
        pdom[b] = inter | {b}

    def ipdom(b):
        cand = pdom[b] - {b}
        return min(cand) if cand else end

    visited = set()

    def build_region(b, stop):
        region = []
        while b != stop:
            if b not in parsed:
                return (region, True) if (b == end and stop == end) else (None, False)
            if b in visited:
                return None, False
            visited.add(b)
            b_stmts, term = parsed[b]
            region.extend(b_stmts)
            if term[0] == 'jmp':
                b = term[1]
            else:
                _, cond, t, f = term
                m = ipdom(b)
                if m > stop:
                    return None, False
                then_b, else_b = [], []
                if t != m:
                    then_b, ok = build_region(t, m)
                    if not ok:
                        return None, False
                if f != m:
                    else_b, ok = build_region(f, m)
                    if not ok:
                        return None, False
                # Prefer non-negated condition when both branches exist
                if then_b and else_b and cond.startswith('!') and re.match(r'^!(?:p\d+|cc_[zsc])$', cond):
                    cond = cond[1:]
                    then_b, else_b = else_b, then_b
                if then_b or else_b:
                    if not then_b:
                        region.append(If(negate_cond(cond), else_b, None))
                    else:
                        region.append(If(cond, then_b, else_b if else_b else None))
                b = m
        return region, True

    structured, ok = build_region(0, end)
    if ok and visited == set(all_nodes):
        return prefix + structured + suffix

    return stmts


def _stmt_mentions(st, ident):
    pat = r'\b' + re.escape(ident) + r'\b'
    if isinstance(st, Raw):
        return bool(re.search(pat, st.text))
    if isinstance(st, Scope):
        return any(_stmt_mentions(s, ident) for s in st.stmts)
    if isinstance(st, If):
        return (bool(re.search(pat, st.cond))
                or any(_stmt_mentions(s, ident) for s in st.then_body)
                or (st.else_body is not None and any(_stmt_mentions(s, ident) for s in st.else_body)))
    if isinstance(st, Loop):
        return bool(re.search(pat, st.header)) or any(_stmt_mentions(s, ident) for s in st.body)
    return False


# ---------------------------------------------------------------------------
# Pass 3A: Whole-Shader Pure-Float Register Promotion (Fixpoint)
# ---------------------------------------------------------------------------

def _collect_all_raw_texts(stmts, out):
    for st in stmts:
        if isinstance(st, Raw):
            out.append(st.text)
        elif isinstance(st, Scope):
            _collect_all_raw_texts(st.stmts, out)
        elif isinstance(st, If):
            out.append(st.cond)
            _collect_all_raw_texts(st.then_body, out)
            if st.else_body:
                _collect_all_raw_texts(st.else_body, out)
        elif isinstance(st, Loop):
            out.append(st.header)
            _collect_all_raw_texts(st.body, out)


def promote_pure_float_regs(stmts):
    """Promote registers that are ONLY ever written as float/copy-of-float and ONLY read via F(rN)
    across the entire shader (including inside dispatch loops!)."""
    texts = []
    _collect_all_raw_texts(stmts, texts)

    # Identify candidate registers and their write dependencies
    all_regs = set()
    disqualified = set()
    copy_deps = {}  # rDst -> set of rSrc

    for txt in texts:
        # Check if this is a pure assignment `rN = ...;`
        m_asgn = re.match(r'^r(\d+)\s*=\s*(.+);$', txt)
        if m_asgn:
            dst = int(m_asgn.group(1))
            rhs = m_asgn.group(2).strip()
            all_regs.add(dst)
            # Check reads on RHS: any rM NOT inside F(rM) disqualifies rM
            # Special case: `rN = rM;` -> dst depends on M (if M is pure float, dst stays pure float)
            m_copy = re.match(r'^r(\d+)$', rhs)
            if m_copy:
                src = int(m_copy.group(1))
                all_regs.add(src)
                copy_deps.setdefault(dst, set()).add(src)
                continue
            # Special case: `rN = U(float_expr);`
            if rhs.startswith('U(') and _find_matching_paren(rhs, 1) == len(rhs) - 1:
                inner = rhs[2:-1]
                # Remove F(rM) occurrences from inner; any remaining rK is a raw uint read!
                stripped = _F_REG_READ_RE.sub('', inner)
                for r in _REG_RE.findall(stripped):
                    disqualified.add(int(r))
                for r in _REG_RE.findall(inner):
                    all_regs.add(int(r))
                continue
            # Special case: `rN = <uint_const>;` that represents a valid float literal
            if _UINT_CONST_RE.match(rhs):
                if uint_to_float_literal(parse_uint_literal(rhs)) is None:
                    disqualified.add(dst)
                continue
            # Any other write to rN disqualifies dst, and any non-F(rK) read disqualifies rK
            disqualified.add(dst)
            stripped = _F_REG_READ_RE.sub('', rhs)
            for r in _REG_RE.findall(stripped):
                disqualified.add(int(r))
            for r in _REG_RE.findall(rhs):
                all_regs.add(int(r))
        else:
            stripped = _F_REG_READ_RE.sub('', txt)
            for r in _REG_RE.findall(stripped):
                disqualified.add(int(r))
            for r in _REG_RE.findall(txt):
                all_regs.add(int(r))

    # Propagate disqualification across copy_deps:
    # If rDst = rSrc and rSrc is disqualified, then rDst is disqualified;
    # If rDst is disqualified and rDst = rSrc, then rSrc is read as raw uint -> rSrc is disqualified!
    changed = True
    while changed:
        changed = False
        for dst, srcs in copy_deps.items():
            if dst in disqualified:
                for s in srcs:
                    if s not in disqualified:
                        disqualified.add(s)
                        changed = True
            else:
                for s in srcs:
                    if s in disqualified:
                        disqualified.add(dst)
                        changed = True
                        break

    pure_floats = all_regs - disqualified
    if not pure_floats:
        return stmts

    def _rew_expr(s):
        return _F_REG_READ_RE.sub(
            lambda m: ('f%s' % m.group(1)) if int(m.group(1)) in pure_floats else m.group(0),
            s
        )

    def _rew_stmts(sl):
        out = []
        for st in sl:
            if isinstance(st, Raw):
                txt = st.text
                m_asgn = re.match(r'^r(\d+)\s*=\s*(.+);$', txt)
                if m_asgn and int(m_asgn.group(1)) in pure_floats:
                    dst = int(m_asgn.group(1))
                    rhs = m_asgn.group(2).strip()
                    m_copy = re.match(r'^r(\d+)$', rhs)
                    if m_copy:
                        out.append(Raw('f%d = f%s;' % (dst, m_copy.group(1))))
                    elif rhs.startswith('U(') and _find_matching_paren(rhs, 1) == len(rhs) - 1:
                        inner = strip_outer_parens(_rew_expr(rhs[2:-1]))
                        out.append(Raw('f%d = %s;' % (dst, simplify_expr(inner))))
                    elif _UINT_CONST_RE.match(rhs):
                        flit = uint_to_float_literal(parse_uint_literal(rhs))
                        out.append(Raw('f%d = %s;' % (dst, flit)))
                    else:
                        out.append(Raw(_rew_expr(txt)))
                else:
                    out.append(Raw(_rew_expr(txt)))
            elif isinstance(st, Scope):
                out.append(Scope(_rew_stmts(st.stmts)))
            elif isinstance(st, If):
                out.append(If(
                    _rew_expr(st.cond),
                    _rew_stmts(st.then_body),
                    _rew_stmts(st.else_body) if st.else_body is not None else None
                ))
            elif isinstance(st, Loop):
                out.append(Loop(_rew_expr(st.header), _rew_stmts(st.body)))
        return out

    return _rew_stmts(stmts)


# ---------------------------------------------------------------------------
# Pass 3B: Per-Block Float Shadow Propagation (Mixed Registers)
# ---------------------------------------------------------------------------

def _writes_in_stmt(st, out_r):
    """Collect all rN written anywhere inside st."""
    if isinstance(st, Raw):
        m = _R_WRITE_RE.match(st.text)
        if m:
            out_r.add(int(m.group(1)))
    elif isinstance(st, Scope):
        for s in st.stmts:
            _writes_in_stmt(s, out_r)
    elif isinstance(st, If):
        for s in st.then_body:
            _writes_in_stmt(s, out_r)
        if st.else_body:
            for s in st.else_body:
                _writes_in_stmt(s, out_r)
    elif isinstance(st, Loop):
        for s in st.body:
            _writes_in_stmt(s, out_r)


def _raw_uint_reads(expr):
    """Return set of rN read as raw uint (i.e. NOT inside F(rN)) in expr."""
    stripped = _F_REG_READ_RE.sub('', expr)
    return {int(r) for r in _REG_RE.findall(stripped)}


def _emit_materialize_into(target_list, shadow_map, r):
    st = shadow_map.get(r)
    if st == 'F':
        target_list.append(Raw('r%d = U(f%d);' % (r, r)))
        shadow_map[r] = 'BOTH'
    elif isinstance(st, tuple) and st[0] == 'CONST':
        target_list.append(Raw('r%d = %s;' % (r, st[1])))
        shadow_map[r] = ('BOTH_CONST', st[1], st[2])


def _propagate_float_shadows_inner(stmts, live_out_r, init_shadow=None):
    """Propagate float shadows through stmts, returning (new_stmts, final_shadow)."""
    live_after = _compute_block_live_after_r(stmts, live_out_r)
    shadow = dict(init_shadow) if init_shadow else {}
    out = []

    def materialize(r):
        _emit_materialize_into(out, shadow, r)

    def materialize_all(only_regs=None):
        for r in sorted(list(shadow.keys())):
            if only_regs is not None and r not in only_regs:
                continue
            materialize(r)

    def subst_f_reads(expr):
        if 'F(r' not in expr:
            return expr
        def _rep(m):
            r = int(m.group(1))
            st = shadow.get(r)
            if st in ('F', 'BOTH'):
                return 'f%d' % r
            if isinstance(st, tuple) and st[2] is not None:
                return st[2]
            return m.group(0)
        return _F_REG_READ_RE.sub(_rep, expr)

    for idx, st in enumerate(stmts):
        lo = live_after[idx]
        if isinstance(st, Raw):
            txt = st.text
            m_asgn = _R_ASSIGN_RE.match(txt)
            if m_asgn:
                dst = int(m_asgn.group(1))
                rhs = m_asgn.group(2).strip()

                # Case 1: rDst = U(float_expr);
                if rhs.startswith('U(') and _find_matching_paren(rhs, 1) == len(rhs) - 1:
                    inner = rhs[2:-1]
                    for rr in sorted(_raw_uint_reads(inner)):
                        materialize(rr)
                    new_inner = simplify_expr(strip_outer_parens(subst_f_reads(inner)))
                    out.append(Raw('f%d = %s;' % (dst, new_inner)))
                    shadow[dst] = 'F'
                    continue

                # Case 2: rDst = rSrc;
                m_copy = _R_COPY_RE.match(rhs)
                if m_copy:
                    src = int(m_copy.group(1))
                    sst = shadow.get(src)
                    if sst in ('F', 'BOTH'):
                        if dst != src:
                            out.append(Raw('f%d = f%d;' % (dst, src)))
                            shadow[dst] = 'F'
                        continue
                    if isinstance(sst, tuple):
                        shadow[dst] = ('CONST', sst[1], sst[2])
                        continue
                    out.append(Raw('r%d = r%d;' % (dst, src)))
                    shadow.pop(dst, None)
                    continue

                # Case 3: rDst = <uint_const>;
                if _UINT_CONST_RE.match(rhs):
                    flit = uint_to_float_literal(parse_uint_literal(rhs))
                    shadow[dst] = ('CONST', rhs, flit)
                    continue

                # Case 4: general uint write `rDst = expr;`
                for rr in sorted(_raw_uint_reads(rhs)):
                    materialize(rr)
                new_rhs = simplify_expr(subst_f_reads(rhs))
                out.append(Raw('r%d = %s;' % (dst, new_rhs)))
                shadow.pop(dst, None)
                continue

            # Non-rN-assignment Raw statement
            for rr in sorted(_raw_uint_reads(txt)):
                materialize(rr)
            out.append(Raw(simplify_expr(subst_f_reads(txt))))

        elif isinstance(st, Scope):
            if (st.stmts and isinstance(st.stmts[0], Raw)
                    and all(isinstance(s, Raw) and _R_T_ASSIGN_RE.match(s.text) for s in st.stmts[1:])):
                first_txt = st.stmts[0].text
                for rr in sorted(_raw_uint_reads(first_txt)):
                    materialize(rr)
                new_first = Raw(simplify_expr(subst_f_reads(first_txt)))
                for s in st.stmts[1:]:
                    m = _R_WRITE_RE.match(s.text)
                    if m:
                        shadow.pop(int(m.group(1)), None)
                out.append(Scope([new_first] + st.stmts[1:]))
            else:
                reads_r = set()
                _collect_r_uses(st, reads_r)
                materialize_all(reads_r)
                out.append(st)
                written = set()
                _writes_in_stmt(st, written)
                for w in written:
                    shadow.pop(w, None)

        elif isinstance(st, If):
            for rr in sorted(_raw_uint_reads(st.cond)):
                materialize(rr)
            new_cond = simplify_expr(subst_f_reads(st.cond))

            # If there is no else branch, any dirty shadow register written inside then_body
            # might be overwritten as uint on the then path while remaining dirty on fallthrough.
            # Materialize it beforehand only if it's dirty AND written in then_body AND live after.
            if st.else_body is None:
                written_then = set()
                _writes_in_stmt(If('1', st.then_body, None), written_then)
                for r in sorted(written_then & lo):
                    if r in shadow:
                        # Check if shadow[r] is dirty ('F' or 'CONST') — materialize before only if needed later;
                        # wait: if then_body ALSO leaves r as 'F', we don't even need to materialize!
                        # Let's check after recursing; if fallthrough needs materialization, we can add an else or materialize before.
                        pass

            init_sh = dict(shadow)
            new_then, sh_then = _propagate_float_shadows_inner(st.then_body, lo, init_sh)
            if st.else_body is not None:
                new_else, sh_else = _propagate_float_shadows_inner(st.else_body, lo, init_sh)
            else:
                new_else, sh_else = None, dict(init_sh)

            # Reconcile sh_then and sh_else for all registers live after this If
            merged = {}
            need_pre_materialize = []
            for r in sorted(lo):
                a = sh_then.get(r)
                b = sh_else.get(r)
                if a == b:
                    if a is not None:
                        merged[r] = a
                elif a in ('F', 'BOTH') and b in ('F', 'BOTH'):
                    merged[r] = 'F'
                elif isinstance(a, tuple) and isinstance(b, tuple) and a[1] == b[1]:
                    merged[r] = ('CONST', a[1], a[2])
                else:
                    # Incompatible states across branches: materialize both sides to r{r}
                    _emit_materialize_into(new_then, sh_then, r)
                    if new_else is not None:
                        _emit_materialize_into(new_else, sh_else, r)
                    else:
                        # Fallthrough path has init_sh[r] dirty -> materialize BEFORE the If!
                        if b == 'F' or (isinstance(b, tuple) and b[0] == 'CONST'):
                            need_pre_materialize.append(r)

            for r in need_pre_materialize:
                materialize(r)

            out.append(If(new_cond, new_then, new_else))
            shadow = merged

        elif isinstance(st, Loop):
            needed = set(lo)
            _collect_r_uses(st, needed)
            materialize_all(needed)
            loop_live = set(lo)
            _collect_r_uses(st, loop_live)
            new_body, sh_body = _propagate_float_shadows_inner(st.body, loop_live, None)
            for r in sorted(loop_live):
                _emit_materialize_into(new_body, sh_body, r)
            out.append(Loop(st.header, new_body))
            written = set()
            _writes_in_stmt(st, written)
            for w in written:
                shadow.pop(w, None)

    return out, shadow


def propagate_float_shadows(stmts, live_out_r=None):
    """Within each straight-line block and across If/Else branches, defer `rN = U(expr)` into
    `float fN = expr;` and substitute `F(rN)` -> `fN`, materializing `rN = U(fN);` only when
    `rN` is read as raw uint or needed at an incompatible join / loop boundary."""
    lo = live_out_r if live_out_r is not None else set()
    out, sh = _propagate_float_shadows_inner(stmts, lo, None)
    for r in sorted(lo):
        _emit_materialize_into(out, sh, r)
    return out


def _collect_r_uses(st, out_r):
    if isinstance(st, Raw):
        m = re.match(r'^r(\d+)\s*=\s*(.+);$', st.text)
        txt = m.group(2) if m else st.text
        for r in _REG_RE.findall(txt):
            out_r.add(int(r))
    elif isinstance(st, Scope):
        for s in st.stmts:
            _collect_r_uses(s, out_r)
    elif isinstance(st, If):
        for r in _REG_RE.findall(st.cond):
            out_r.add(int(r))
        for s in st.then_body:
            _collect_r_uses(s, out_r)
        if st.else_body:
            for s in st.else_body:
                _collect_r_uses(s, out_r)
    elif isinstance(st, Loop):
        for r in _REG_RE.findall(st.header):
            out_r.add(int(r))
        for s in st.body:
            _collect_r_uses(s, out_r)


def _compute_block_live_after_r(stmts, live_out):
    """Return list `live_after[i]` of `rN` live immediately after `stmts[i]`."""
    n = len(stmts)
    live_after = [set() for _ in range(n)]
    cur = set(live_out)
    for i in range(n - 1, -1, -1):
        live_after[i] = set(cur)
        cur = _stmt_liveness_r(stmts[i], cur)
    return live_after


def _stmt_liveness_r(st, live_out):
    if isinstance(st, Raw):
        m = re.match(r'^r(\d+)\s*=\s*(.+);$', st.text)
        if m:
            dst = int(m.group(1))
            uses = {int(r) for r in _REG_RE.findall(m.group(2))}
            return (live_out - {dst}) | uses
        uses = {int(r) for r in _REG_RE.findall(st.text)}
        return live_out | uses
    if isinstance(st, Scope):
        cur = set(live_out)
        for s in reversed(st.stmts):
            cur = _stmt_liveness_r(s, cur)
        return cur
    if isinstance(st, If):
        t_in = set(live_out)
        for s in reversed(st.then_body):
            t_in = _stmt_liveness_r(s, t_in)
        if st.else_body is not None:
            e_in = set(live_out)
            for s in reversed(st.else_body):
                e_in = _stmt_liveness_r(s, e_in)
        else:
            e_in = set(live_out)
        c_uses = {int(r) for r in _REG_RE.findall(st.cond)}
        return t_in | e_in | c_uses
    if isinstance(st, Loop):
        # Fixpoint over loop body
        cur = set(live_out)
        for _ in range(8):
            prev = set(cur)
            b_in = set(cur)
            for s in reversed(st.body):
                b_in = _stmt_liveness_r(s, b_in)
            cur = cur | b_in | {int(r) for r in _REG_RE.findall(st.header)}
            if cur == prev:
                break
        return cur
    return live_out


# ---------------------------------------------------------------------------
# Pass 4: Dead-Store Elimination (rN, fN, pN, cc_*)
# ---------------------------------------------------------------------------

_VAR_RE = re.compile(r'\b([rfp]\d+|cc_[zsc])\b')
_PURE_ASSIGN_RE = re.compile(r'^([rfp]\d+|cc_[zsc])\s*=\s*(.+);$')


def _vars_in(text):
    return set(_VAR_RE.findall(text))


def _dse_stmts(stmts, live_out):
    """Backward DSE over structured AST. Returns (new_stmts, live_in, changed)."""
    cur = set(live_out)
    rev_out = []
    changed = False
    for st in reversed(stmts):
        if isinstance(st, Raw):
            m = _PURE_ASSIGN_RE.match(st.text)
            if m and not _SIDE_EFFECT_RE.search(m.group(2)):
                dst, rhs = m.group(1), m.group(2)
                if dst not in cur:
                    changed = True
                    continue  # DEAD STORE!
                cur = (cur - {dst}) | _vars_in(rhs)
                rev_out.append(st)
            else:
                cur = cur | _vars_in(st.text)
                rev_out.append(st)
        elif isinstance(st, Scope):
            # Inside a scope like `{ uvec4 t_ = ...; r0 = t_.x; }`, never drop the first stmt if it has side effects/temp decl,
            # but we can drop dead `rN = t_.x;` lines if any!
            inner_out, cur, ch = _dse_scope(st.stmts, cur)
            changed = changed or ch
            if inner_out:
                rev_out.append(Scope(inner_out))
        elif isinstance(st, If):
            tb, t_in, ch1 = _dse_stmts(st.then_body, cur)
            if st.else_body is not None:
                eb, e_in, ch2 = _dse_stmts(st.else_body, cur)
            else:
                eb, e_in, ch2 = None, set(cur), False
            changed = changed or ch1 or ch2
            if not tb and not eb:
                changed = True
                continue
            cur = t_in | e_in | _vars_in(st.cond)
            rev_out.append(If(st.cond, tb, eb))
        elif isinstance(st, Loop):
            # Compute fixpoint liveness for loop
            loop_live = set(cur)
            for _ in range(12):
                prev = set(loop_live)
                _, b_in, _ = _dse_stmts(st.body, loop_live)
                loop_live = loop_live | b_in | _vars_in(st.header)
                if loop_live == prev:
                    break
            nb, _, ch = _dse_stmts(st.body, loop_live)
            changed = changed or ch
            cur = loop_live
            rev_out.append(Loop(st.header, nb))
    rev_out.reverse()
    return rev_out, cur, changed


def _dse_scope(stmts, live_out):
    """DSE inside `{ ... }` scopes (keep temp declarations if any later stmt uses them)."""
    cur = set(live_out)
    rev_out = []
    changed = False
    # Check if first line declares a local temp like `uvec4 t_` or `uint ...`
    for idx in range(len(stmts) - 1, -1, -1):
        st = stmts[idx]
        if isinstance(st, Raw):
            m = _PURE_ASSIGN_RE.match(st.text)
            if m and not _SIDE_EFFECT_RE.search(m.group(2)):
                dst, rhs = m.group(1), m.group(2)
                if dst not in cur:
                    changed = True
                    continue
                cur = (cur - {dst}) | _vars_in(rhs)
                rev_out.append(st)
            else:
                cur = cur | _vars_in(st.text)
                rev_out.append(st)
        else:
            # Conservative for nested non-Raw inside Scope
            sub, cur, ch = _dse_stmts([st], cur)
            changed = changed or ch
            rev_out.extend(reversed(sub))
    rev_out.reverse()
    return rev_out, cur, changed


def run_dse(stmts):
    for _ in range(5):
        stmts, _, changed = _dse_stmts(stmts, set())
        if not changed:
            break
    return stmts


# ---------------------------------------------------------------------------
# Top-level GLSL optimizer
# ---------------------------------------------------------------------------

def optimize_glsl(text):
    """Optimize a GLSL ES 3.20 shader string produced by maxwell2glsl.py."""
    m = re.search(r'(^void main\(\) \{\n)(.*?)(\n\}\s*$)', text, re.S | re.M)
    if not m:
        return text

    header = text[:m.start()]
    body_text = m.group(2)
    lines = body_text.splitlines()

    # Separate local variable declarations (`uint r...`, `bool p...`, `bool cc_z...`)
    # from executable statements (preserving start statements like VS_EXTRA_INIT / v_attr)
    exec_lines = []
    for l in lines:
        s = l.strip()
        if re.match(r'^uint r\d+ = 0u(?:, r\d+ = 0u)*;$', s):
            continue
        if re.match(r'^float f\d+ = 0\.0(?:, f\d+ = 0\.0)*;$', s):
            continue
        if re.match(r'^bool p\d+ = false(?:, p\d+ = false)*;$', s):
            continue
        if s == 'bool cc_z = false, cc_s = false, cc_c = false;':
            continue
        exec_lines.append(l)

    stmts, _ = parse_stmts(exec_lines, 0)

    # Pass 1: Constant folding & algebraic + `{ bool c_ }` simplification
    stmts = simplify_ast(stmts)

    # Pass 2: Acyclic CFG structuring & single-block collapse
    stmts = structure_acyclic_cfg(stmts)

    # Pass 3A: Whole-shader pure-float register promotion
    stmts = promote_pure_float_regs(stmts)

    # Pass 3B: Per-block float shadow propagation for mixed registers
    stmts = propagate_float_shadows(stmts, set())

    # Pass 4: Dead-store elimination (iterated to fixpoint)
    stmts = run_dse(stmts)

    # Pass 5: Final expression simplification pass
    stmts = simplify_ast(stmts)

    # Collect actually used variables to emit minimal declarations
    emitted = emit_stmts(stmts, '\t')
    joined = '\n'.join(emitted)

    used_r = sorted({int(x) for x in _REG_RE.findall(joined)})
    used_f = sorted({int(x) for x in _FREG_RE.findall(joined)})
    used_p = sorted({int(x) for x in _PRED_RE.findall(joined)})
    used_cc = sorted({x for x in _CC_RE.findall(joined)})

    decls = []
    if used_r:
        for at in range(0, len(used_r), 16):
            decls.append('\tuint %s;' % ', '.join('r%d = 0u' % n for n in used_r[at:at + 16]))
    if used_f:
        for at in range(0, len(used_f), 16):
            decls.append('\tfloat %s;' % ', '.join('f%d = 0.0' % n for n in used_f[at:at + 16]))
    if used_p:
        decls.append('\tbool %s;' % ', '.join('p%d = false' % n for n in used_p))
    if used_cc:
        decls.append('\tbool %s;' % ', '.join('cc_%s = false' % c for c in used_cc))

    # Place declarations right after VS_EXTRA_INIT / gl_Position / v_attr init if present,
    # or at the top of main() (declarations at top of main() are always valid in GLSL ES 3.20!)
    main_lines = decls + emitted
    if main_lines:
        return header + 'void main() {\n' + '\n'.join(main_lines) + '\n}\n'
    return header + 'void main() {\n}\n'


def main(argv):
    if len(argv) == 5 and argv[1] == '--dir' and argv[3] == '--out':
        os.makedirs(argv[4], exist_ok=True)
        count = 0
        for name in sorted(os.listdir(argv[2])):
            if not name.endswith('.glsl'):
                continue
            src = os.path.join(argv[2], name)
            dst = os.path.join(argv[4], name)
            with open(src, 'r') as f:
                text = f.read()
            opt = optimize_glsl(text)
            with open(dst, 'w') as f:
                f.write(opt)
            count += 1
        print('optimized %d shaders -> %s' % (count, argv[4]))
        return 0
    if len(argv) in (2, 4) and (len(argv) == 2 or argv[2] == '-o'):
        with open(argv[1], 'r') as f:
            text = f.read()
        opt = optimize_glsl(text)
        if len(argv) == 4:
            with open(argv[3], 'w') as f:
                f.write(opt)
        else:
            sys.stdout.write(opt)
        return 0
    sys.stderr.write(__doc__)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv))
