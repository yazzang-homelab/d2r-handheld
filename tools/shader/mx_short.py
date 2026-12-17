#!/usr/bin/env python3
"""Short ways through translated shaders: mx_short.py NAME.glsl [-o OUT]

A translated shader does what the console's machine code does, and that code computes both sides of a choice
before it chooses. Where a setting of the game decides the choice for whole pictures and the side not taken
is most of the work, the shader gets a guarded short way that leaves the same values. Each one is written
for one shader (by its id) and refuses a text that is not what it was written for.
"""
import os
import sys

# The last full-screen pass of every picture: the interface over the world, with the colour-blindness filter
# and the HDR curve computed for every pixel whether they are on or not.
PRESENT_COMPOSITE = '32b04d578f7020f4'
PRESENT_SHORT = '''	if (int(fs_c13[47].x) <= 0 && fs_c13[51].w == 0u) {
		// Neither a colour-blindness filter nor an HDR screen: what is left of the code below.
		uvec4 w_ = TW_fs_t12_2(texture(fs_t12_2, vec2((F(fs_c7[0].z) - F(fs_c7[0].y)) * v_attr2.x + F(fs_c7[0].y), v_attr2.y)));
		uvec4 u_ = TW_fs_t11_1(texture(fs_t11_1, vec2(v_attr2.x, v_attr2.y)));
		o_color0 = OW0(uvec4(U(F(u_.w) * (F(w_.x) - F(u_.x)) + F(u_.x)), U(F(u_.w) * (F(w_.y) - F(u_.y)) + F(u_.y)),
			U(F(u_.w) * (F(w_.z) - F(u_.z)) + F(u_.z)), 0x3f800000u));
		return;
	}
'''


def present_composite(text):
    start = '\tbool p0 = false, p1 = false;\n'
    expected = (start, '\tp0 = int(0u) < int(fs_c13[47].x);\n', '\tp1 = int(0u) != int(fs_c13[51].w);\n', '\n\tif (p1) {\n',
                '\tr3 = 0x3f800000u;\n\to_color0 = OW0(uvec4(r0, r1, r2, r3));\n}')
    for piece in expected:
        if text.count(piece) != 1:
            raise ValueError('the present composite is not the shader the short way was written for: %r' % piece)
    # Nothing but the two switches may branch outside the HDR part.
    head = text[text.index(start):text.index('\n\tif (p1) {\n')]
    if head.count('if (') != head.count('if (!p0) {') + head.count('if (p0) {') or 'texture(' not in head or head.count('texture(') != 2:
        raise ValueError('the present composite branches or samples in an unexpected way')
    return text.replace(start, start + PRESENT_SHORT)


LEGACY_PALETTE = 'ea174bf076745882'
LEGACY_PALETTE_SHORT = '''	if (fs_c3[1].w == 0u && F(fs_c3[1].x) == 0.0) {
		float g_ = F(fs_c3[1].y), c_ = F(fs_c3[1].z);
		bool is_def_ = abs(g_ - 2.41569) < 0.01 && abs(c_ - 1.25) < 0.005;
		bool is_id_ = abs(c_ - 1.0) < 1e-4 && g_ > 0.0;
		if (is_def_ || is_id_) {
			ivec2 sz_ = textureSize(fs_t10_n, 0);
			ivec2 tc_ = ivec2(clamp(trunc(vec2(sz_) * v_attr1.xy - 0.0005), -2147483648.0, 2147483520.0));
			uint idx_ = TW_fs_t10_n(texelFetch(fs_t10_n, tc_, 0)).x;
			uvec4 pal_ = TW_fs_t11_n(TF_fs_t11_n(int(idx_), 0));
			float a_ = v_attr2.w * F(pal_.w);
			if (a_ == 0.0) discard;
			vec3 rgb_ = abs(v_attr2.xyz * vec3(F(pal_.x), F(pal_.y), F(pal_.z)));
			if (is_def_) {
				// Endpoint-exact sqrt-cubic fit for pow(clamp((pow(x,1/2.41569)-0.5)*1.25+0.5,0,1),2.41569): max_err=0.00059 (0.15/255)
				vec3 u_ = clamp((sqrt(rgb_) - 0.06196622) * 1.22168856, 0.0, 1.0);
				vec3 p_ = (0.068772924 * u_ - 0.132076391) * u_ - 1.025893281;
				rgb_ = u_ + u_ * (1.0 - u_) * p_;
			} else {
				rgb_ = clamp(rgb_, 0.0, 1.0);
			}
			o_color0 = OW0(uvec4(U(rgb_.x), U(rgb_.y), U(rgb_.z), U(a_)));
			return;
		}
	}
'''

UI_SPRITE = '83ea7d9818ff29b7'
UI_SPRITE_ORIG_SAMPLE = '''\tf0 = v_attr1.x;
\tf1 = v_attr1.y;
\t{ uvec4 t_ = TW_fs_t10_0(texture(fs_t10_0, vec2(f0, f1)));
\tr0 = t_.x;
\tr1 = t_.y;
\tr2 = t_.z;
\tr3 = t_.w;
\t}'''
UI_SPRITE_SHORT = '''\t{ uvec4 t_ = TW_fs_t10_0(texture(fs_t10_0, v_attr1.xy));
\tr0 = t_.x; r1 = t_.y; r2 = t_.z; r3 = t_.w;
\tfloat a_ = F(r3) * F(fs_c3[1].w);
\tif (a_ == 0.0) { o_color0 = OW0(uvec4(0u)); return; }
\tbool std_srgb_ = abs(F(fs_c13[52].z) - 2.4) < 0.01 && abs(F(fs_c13[49].w) - 12.92) < 0.02;
\tif (std_srgb_ && (F(fs_c3[0].w) == 0.0 || (F(fs_c3[0].x) == 1.0 && F(fs_c3[0].y) == 1.0 && F(fs_c3[0].z) == 1.0))) {
\t\to_color0 = OW0(uvec4(r0, r1, r2, U(a_)));
\t\treturn;
\t}
\t}'''

UI_GLYPH = 'd898ed46968ffb0b'
UI_GLYPH_ORIG_SAMPLE = '''\tf6 = v_attr1.x;
\tf7 = v_attr1.y;
\t{ uvec4 t_ = TW_fs_t10_0(texture(fs_t10_0, vec2(f6, f7)));
\tr3 = t_.x;
\t}'''
UI_GLYPH_SHORT = '''\t{ uvec4 t_ = TW_fs_t10_0(texture(fs_t10_0, v_attr1.xy));
\tr3 = t_.x;
\tfloat g_ = F(r3);
\tfloat a_ = g_ * F(fs_c3[1].w);
\tif (g_ <= 0.0) { o_color0 = OW0(uvec4(0u)); return; }
\tbool std_srgb_ = abs(F(fs_c13[52].z) - 2.4) < 0.01 && abs(F(fs_c13[49].w) - 12.92) < 0.02;
\tvec3 tint_ = vec3(F(fs_c3[0].x), F(fs_c3[0].y), F(fs_c3[0].z));
\tfloat tw_ = F(fs_c3[0].w);
\tif (std_srgb_) {
\t\tif (tw_ == 0.0 || all(equal(tint_, vec3(1.0)))) {
\t\t\to_color0 = OW0(uvec4(r3, r3, r3, U(a_)));
\t\t\treturn;
\t\t}
\t\tif (tw_ == 1.0) {
\t\t\tfloat gly_ = g_ < 0.04045 ? g_ * 0.0773993805 : max(0.0, g_ * (g_ * (1.300783925 * sqrt(g_) - 0.357918118 * g_ - 0.013632871) + 0.065221815));
\t\t\tvec3 tl_ = mix(max(vec3(0.0), tint_ * (tint_ * (1.300783925 * sqrt(max(tint_, 0.0)) - 0.357918118 * tint_ - 0.013632871) + 0.065221815)), tint_ * 0.0773993805, lessThan(tint_, vec3(0.04045)));
\t\t\tvec3 lin_ = tl_ * gly_;
\t\t\tvec3 s1_ = sqrt(max(lin_, 0.0));
\t\t\tvec3 s2_ = sqrt(s1_);
\t\t\tvec3 s3_ = sqrt(s2_);
\t\t\tvec3 srgb_ = clamp(-0.003715530 - 0.319292849 * s3_ + 0.688855584 * s2_ + 0.654680739 * s1_ - 0.020598067 * lin_, 0.0, 1.0);
\t\t\tvec3 out_ = mix(srgb_, lin_ * 12.92, lessThan(lin_, vec3(0.0031308)));
\t\t\to_color0 = OW0(uvec4(U(out_.x), U(out_.y), U(out_.z), U(a_)));
\t\t\treturn;
\t\t}
\t}
\t}'''


def legacy_palette(text):
    start = '\tbool p0 = false, p1 = false, p2 = false, p3 = false;\n'
    expected = (start, '\tp0 = int(0u) != int(fs_c3[1].w);\n', '\t\tdiscard;\n',
                '\to_color0 = OW0(uvec4(r0, r1, r2, r3));\n}')
    for piece in expected:
        if text.count(piece) != 1:
            raise ValueError('legacy_palette mismatch: %r' % piece)
    return text.replace(start, start + LEGACY_PALETTE_SHORT)


def ui_sprite(text):
    expected = (UI_SPRITE_ORIG_SAMPLE, '\tr11 = fs_c13[52].z;\n', '\to_color0 = OW0(uvec4(r0, r1, r2, r3));\n}')
    for piece in expected:
        if text.count(piece) != 1:
            raise ValueError('ui_sprite mismatch: %r' % piece)
    return text.replace(UI_SPRITE_ORIG_SAMPLE, UI_SPRITE_SHORT)


def ui_glyph(text):
    expected = (UI_GLYPH_ORIG_SAMPLE, '\tr12 = fs_c13[52].z;\n', '\to_color0 = OW0(uvec4(r0, r1, r2, r3));\n}')
    for piece in expected:
        if text.count(piece) != 1:
            raise ValueError('ui_glyph mismatch: %r' % piece)
    return text.replace(UI_GLYPH_ORIG_SAMPLE, UI_GLYPH_SHORT)


SHORT = {
    PRESENT_COMPOSITE: present_composite,
    LEGACY_PALETTE: legacy_palette,
    UI_SPRITE: ui_sprite,
    UI_GLYPH: ui_glyph,
}


def shorten(name, text):
    """The text of shader `name` (its id, as in NAME.glsl), with its short way if it has one."""
    rewrite = SHORT.get(os.path.basename(name).split('.')[0])
    return rewrite(text) if rewrite else text


def main(argv):
    if len(argv) not in (2, 4) or (len(argv) == 4 and argv[2] != '-o'):
        sys.stderr.write(__doc__)
        return 2
    with open(argv[1]) as f:
        text = shorten(argv[1], f.read())
    if len(argv) == 4:
        with open(argv[3], 'w') as f:
            f.write(text)
    else:
        sys.stdout.write(text)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
