#!/usr/bin/env python3
"""Unit tests for tools/shader/mx_opt.py."""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mx_opt


def _wrap(body):
    return (
        "//! stage fragment\n"
        "#version 320 es\n"
        "precision highp float;\n"
        "precision highp int;\n"
        "#define F(x) uintBitsToFloat(x)\n"
        "#define U(x) floatBitsToUint(x)\n"
        "layout(location=0) out vec4 o_color0;\n"
        "void main() {\n"
        + body
        + "}\n"
    )


def test_single_block_cfg_collapse():
    src = _wrap(
        "\tuint r0 = 0u, r1 = 0u, r2 = 0u;\n"
        "\tint pc = 0;\n"
        "\tif (pc == 0) {\n"
        "\t\tr0 = U(F(0x3f800000u));\n"
        "\t\tpc = 1;\n"
        "\t}\n"
        "\to_color0 = vec4(F(r0), 0.0, 0.0, 1.0);\n"
    )
    out = mx_opt.optimize_glsl(src)
    assert "int pc = 0;" not in out, out
    assert "if (pc == 0)" not in out, out
    assert "r1" not in out and "r2" not in out, out
    assert "1.0" in out, out


def test_acyclic_diamond_structuring():
    src = _wrap(
        "\tuint r0 = 0u, r1 = 0u;\n"
        "\tbool p0 = false, p1 = false;\n"
        "\tint pc = 0;\n"
        "\tif (pc == 0) {\n"
        "\t\tr0 = U(gl_FragCoord.x);\n"
        "\t\t{ bool c_ = (F(r0) < F(0x3f800000u));\n"
        "\t\tp0 = c_;\n"
        "\t\t}\n"
        "\t\tpc = !p0 ? 2 : 1;\n"
        "\t}\n"
        "\tif (pc == 1) {\n"
        "\t\tr1 = U(F(r0) * F(0x40000000u));\n"
        "\t\tpc = 3;\n"
        "\t}\n"
        "\tif (pc == 2) {\n"
        "\t\tr1 = U(F(r0) + F(0x3f000000u));\n"
        "\t\tpc = 3;\n"
        "\t}\n"
        "\tif (pc == 3) {\n"
        "\t\tpc = 4;\n"
        "\t}\n"
        "\to_color0 = vec4(F(r1), 0.0, 0.0, 1.0);\n"
    )
    out = mx_opt.optimize_glsl(src)
    assert "int pc = 0;" not in out, out
    assert "if (pc ==" not in out, out
    assert "if (p0) {" in out and "} else {" in out, out
    assert "p1" not in out, out  # unused predicate pruned
    assert "U(" not in out.split("void main()")[1], out  # pure-float promoted!
    assert "F(" not in out.split("void main()")[1], out
    assert "uint r" not in out, out  # all regs promoted to float!


def test_constant_folding_and_special_floats():
    assert mx_opt.uint_to_float_literal(0x3f800000) == "1.0"
    assert mx_opt.uint_to_float_literal(0x00000000) == "0.0"
    assert mx_opt.uint_to_float_literal(0x40000000) == "2.0"
    assert mx_opt.uint_to_float_literal(0xbf800000) == "(-1.0)"
    # NaN, Inf, subnormal MUST return None so F(0x...u) is preserved bit-exact
    assert mx_opt.uint_to_float_literal(0x7f800000) is None  # +Inf
    assert mx_opt.uint_to_float_literal(0xff800000) is None  # -Inf
    assert mx_opt.uint_to_float_literal(0x7fc00000) is None  # NaN
    assert mx_opt.uint_to_float_literal(0x00000001) is None  # subnormal
    # Verify bit-exact roundtrip for arbitrary normal float
    val = 0x3eaaaaab
    lit = mx_opt.uint_to_float_literal(val)
    assert lit is not None
    assert struct.unpack("<I", struct.pack("<f", float(lit)))[0] == val


def test_algebraic_and_ldg_paren_safety():
    assert mx_opt.simplify_expr("(-a) + b") == "b - a"
    assert mx_opt.simplify_expr("f0 * 1.0") == "f0"
    assert mx_opt.simplify_expr("f0 + 0.0") == "f0"
    assert mx_opt.simplify_expr("ldg(r0 + 0u)") == "ldg(r0)"
    assert mx_opt.simplify_expr("U(F(r3))") == "r3"
    assert mx_opt.simplify_expr("F(U(f3))") == "f3"


def test_mixed_register_shadow_preserves_raw_uint():
    src = _wrap(
        "\tuint r0 = 0u, r1 = 0u;\n"
        "\tr0 = U(gl_FragCoord.x);\n"
        "\tr1 = U(F(r0) * F(0x40000000u));\n"
        "\tr0 = r1 >> 16;\n"
        "\to_color0 = vec4(F(r1), float(r0), 0.0, 1.0);\n"
    )
    out = mx_opt.optimize_glsl(src)
    main = out.split("void main()")[1]
    # r1 is read as raw uint in `r0 = r1 >> 16;`, so r1 MUST be materialized via U(f1) before shift!
    assert "r1 = U(f1);" in main, out
    assert "r0 = r1 >> 16;" in main, out
    # F(r0) in r1 = U(F(r0) * 2.0) was eliminated via f0 shadow
    assert "f0 = gl_FragCoord.x;" in main, out
    assert "f1 = f0 * 2.0;" in main, out


def test_dse_and_side_effect_preservation():
    src = _wrap(
        "\tuint r0 = 0u, r1 = 0u, r2 = 0u;\n"
        "\tr1 = U(gl_FragCoord.x);\n"
        "\tr2 = U(F(r1) + 1.0);\n"
        "\tr0 = U(gl_FragCoord.y);\n"
        "\tdiscard;\n"
        "\to_color0 = vec4(F(r0), 0.0, 0.0, 1.0);\n"
    )
    out = mx_opt.optimize_glsl(src)
    main = out.split("void main()")[1]
    # r1 and r2 are dead stores -> completely eliminated!
    assert "r1" not in main and "f1" not in main, out
    assert "r2" not in main and "f2" not in main, out
    assert "discard;" in main, out
    assert "o_color0" in main, out


def test_dispatch_loop_preserved():
    src = _wrap(
        "\tuint r0 = 0u;\n"
        "\tint pc = 0;\n"
        "\tfor (int n_ = 0; n_ < 65536 && pc != 1; n_++) {\n"
        "\t\tif (pc == 0) {\n"
        "\t\t\tr0 = U(F(r0) + F(0x3f800000u));\n"
        "\t\t\tpc = F(r0) < F(0x41200000u) ? 0 : 1;\n"
        "\t\t}\n"
        "\t}\n"
        "\to_color0 = vec4(F(r0), 0.0, 0.0, 1.0);\n"
    )
    out = mx_opt.optimize_glsl(src)
    main = out.split("void main()")[1]
    assert "for (int n_ = 0;" in main, out
    # r0 is pure-float even across the dispatch loop!
    assert "f0 = f0 + 1.0;" in main, out
    assert "pc = f0 < 10.0 ? 0 : 1;" in main, out


if __name__ == "__main__":
    tests = [
        test_single_block_cfg_collapse,
        test_acyclic_diamond_structuring,
        test_constant_folding_and_special_floats,
        test_algebraic_and_ldg_paren_safety,
        test_mixed_register_shadow_preserves_raw_uint,
        test_dse_and_side_effect_preservation,
        test_dispatch_loop_preserved,
    ]
    for fn in tests:
        fn()
        print("ok  ", fn.__name__)
    print("ALL %d mx_opt unit tests PASSED" % len(tests))
