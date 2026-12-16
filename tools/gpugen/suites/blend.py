"""Blending: per render target format and blend mode, a first draw writes the
'dst' texture unblended, a second the 'src' texture with RB_BLENDCONTROL0 set,
then the 64x32 render target is resolved converted as in the rb suite.

Textures (64x32 float4, texel i = x + 64y): 'src'/'dst' channels in [0, 1],
over the first 100 texels every pair of the edge values 0, 1, 0.5 and k/255
in each channel, the rest random 24-bit fractions; 'src wide'/'dst wide' in
[-4, 40) for the float formats.

The 7e3 formats also blend 'src' over 'dst' LAYERS times in a row, which
shows their 2-bit alpha being rounded after each blend, and 'alpha ramp',
the source alpha i / 1024 or (i - 1023) / 1024 from texel 1024 up, over
'dst alpha 0 1' and 'dst alpha 2 3', the alpha (i // 1024) / 3 and
(2 + i // 1024) / 3, which shows every source alpha the fixed point holds
over every destination alpha.
"""

import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gpugen  # noqa: E402
import rb  # noqa: E402

ZERO, ONE, SRC_COLOR, INV_SRC_COLOR = 0, 1, 4, 5
SRC_ALPHA, INV_SRC_ALPHA = 6, 7
DST_COLOR, DST_ALPHA = 8, 10
CONSTANT_COLOR, INV_CONSTANT_COLOR, SRC_ALPHA_SATURATE = 12, 13, 16
CONSTANT_ALPHA, INV_CONSTANT_ALPHA = 14, 15
ADD, SUBTRACT, MIN, MAX, REV_SUBTRACT = 0, 1, 2, 3, 4
NO_BLEND = 0x00010001
CONSTANT = (0.3, 0.6, 0.9, 0.1)
f2w = gpugen.f2w


def blend(src, op, dst, alpha=None):
    a_src, a_op, a_dst = alpha or (src, op, dst)
    return (src | (op << 5) | (dst << 8) | (a_src << 16) | (a_op << 21) |
            (a_dst << 24))


MODES = [('alpha', blend(SRC_ALPHA, ADD, INV_SRC_ALPHA)),
         ('add', blend(ONE, ADD, ONE)),
         ('multiply', blend(DST_COLOR, ADD, ZERO, (DST_ALPHA, ADD, ZERO))),
         ('subtract', blend(ONE, SUBTRACT, ONE)),
         ('reverse subtract', blend(ONE, REV_SUBTRACT, ONE)),
         ('min', blend(ONE, MIN, ONE)), ('max', blend(ONE, MAX, ONE)),
         ('constant', blend(CONSTANT_COLOR, ADD, INV_CONSTANT_COLOR)),
         ('saturate', blend(SRC_ALPHA_SATURATE, ADD, ONE, (ONE, ADD, ONE)))]
# Source factor blends on the 16-bit fixed formats with RB_COLOR_MASK.
SOURCE_FACTOR_MODES = [
    ('alpha rgb only', blend(SRC_ALPHA, ADD, INV_SRC_ALPHA), 0x7),
    ('alpha add rgb only', blend(SRC_ALPHA, ADD, ONE), 0x7),
    ('alpha separate', blend(SRC_ALPHA, ADD, INV_SRC_ALPHA,
                             (ONE, ADD, INV_SRC_ALPHA)), 0xF),
    ('source color', blend(SRC_COLOR, ADD, INV_SRC_COLOR), 0xF),
]
# Blends layered on the 7e3 formats, the alpha and the destination alpha as a
# color factor.
LAYERS = 8
LAYERED_MODES = [
    ('alpha', blend(SRC_ALPHA, ADD, INV_SRC_ALPHA)),
    ('destination alpha', blend(DST_ALPHA, ADD, INV_SRC_ALPHA)),
]
# Destination factors on the source, which a host render target remapping
# the format has to take without the remap.
DESTINATION_FACTOR_MODES = [
    ('destination alpha', blend(DST_ALPHA, ADD, SRC_ALPHA,
                                (DST_ALPHA, ADD, ZERO)), 0xF),
    ('destination color plus', blend(DST_COLOR, ADD, ONE), 0xF),
    ('destination alpha rgb only', blend(DST_ALPHA, ADD, INV_SRC_ALPHA),
     0x7),
]
# Alpha blends of 'alpha ramp' on the 7e3 formats. The last has the blend
# constant in the color.
ALPHA_RAMP_MODES = [
    ('alpha', blend(SRC_ALPHA, ADD, INV_SRC_ALPHA)),
    ('premultiplied', blend(ONE, ADD, INV_SRC_ALPHA)),
    ('min', blend(ONE, MIN, ONE)), ('max', blend(ONE, MAX, ONE)),
    ('source alpha', blend(SRC_ALPHA, ADD, ZERO)),
    ('alpha add', blend(SRC_ALPHA, ADD, ONE)),
    ('add', blend(ONE, ADD, ONE)),
    ('constant alpha', blend(CONSTANT_ALPHA, ADD, INV_CONSTANT_ALPHA,
                             (SRC_ALPHA, ADD, INV_SRC_ALPHA))),
]
ALPHA_RAMP_DESTINATIONS = ['dst alpha 0 1', 'dst alpha 2 3']
# rb.FORMATS entries blending 'src' over 'dst', and the float ones blending
# the wide textures.
UNIT_FORMATS = ['8_8_8_8', '8_8_8_8_GAMMA', '2_10_10_10', '16_16_16_16',
                '2_10_10_10_AS_10_10_10_10']
WIDE_FORMATS = ['2_10_10_10_FLOAT', '16_16_16_16_FLOAT',
                '2_10_10_10_FLOAT_AS_16_16_16_16', '32_FLOAT']
EDGES = [0.0, 1.0, 0.5] + [k / 255 for k in (1, 2, 127, 128, 129, 253, 254)]


def unit_texture(rng, dst):
    """Texel i < len(EDGES)^2 takes edge i % len(EDGES) in 'src' and
    i // len(EDGES) in 'dst', rotated per channel."""
    n = len(EDGES)
    words = []
    for i in range(rb.WIDTH * rb.HEIGHT):
        for c in range(4):
            if i < n * n:
                v = EDGES[((i // n if dst else i) + 3 * c) % n]
            else:
                v = rng.getrandbits(24) / 2 ** 24
            words.append(f2w(v))
    return words


def wide_texture(rng):
    return [f2w(rng.uniform(-4, 40)) for _ in range(4 * rb.WIDTH * rb.HEIGHT)]


def alpha_texture(rgb, alpha):
    """`rgb` in the color, alpha(i) in the alpha of texel i."""
    words = []
    for i in range(rb.WIDTH * rb.HEIGHT):
        words += [f2w(rgb)] * 3 + [f2w(alpha(i))]
    return words


def build(suite):
    rng = random.Random(0xB1E)
    suite.set_inputs(rb.RECT, 2)
    suite.add_texture('src', unit_texture(rng, False))
    suite.add_texture('dst', unit_texture(rng, True))
    for name in ('src wide', 'dst wide'):
        suite.add_texture(name, wide_texture(rng))
    formats = {f[0]: f for f in rb.FORMATS}
    for names, src, dst in ((UNIT_FORMATS, 'src', 'dst'),
                            (WIDE_FORMATS, 'src wide', 'dst wide')):
        for fname in names:
            _, rt_format, _, dest_format, number = formats[fname]
            state = rb.registers(rt_format) + [
                ('RB_BLEND_RED', [f2w(v) for v in CONSTANT])]
            resolve = gpugen.resolve_registers(
                rb.WIDTH, rb.HEIGHT, dest_format, rb.TEXEL_BYTES[dest_format],
                number)
            for mode, control in MODES:
                rb.test(suite, f'{fname} {mode}', src, state, resolve,
                        passes=[([('RB_BLENDCONTROL0', [NO_BLEND])],
                                 rb.fetch(dst))],
                        after_passes=[('RB_BLENDCONTROL0', [control])])
    # Source factors on the 16-bit fixed formats, which a host render target
    # may remap: the alpha not written, the alpha blended apart, color
    # factors. Appended so the tests above keep their results.
    for fname in ('16_16_16_16', '16_16'):
        _, rt_format, _, dest_format, number = formats[fname]
        state = rb.registers(rt_format) + [
            ('RB_BLEND_RED', [f2w(v) for v in CONSTANT])]
        resolve = gpugen.resolve_registers(
            rb.WIDTH, rb.HEIGHT, dest_format, rb.TEXEL_BYTES[dest_format],
            number)
        for mode, control, mask in SOURCE_FACTOR_MODES:
            rb.test(suite, f'{fname} {mode}', 'src', state, resolve,
                    passes=[([('RB_BLENDCONTROL0', [NO_BLEND])],
                             rb.fetch('dst'))],
                    after_passes=[('RB_BLENDCONTROL0', [control]),
                                  ('RB_COLOR_MASK', [mask])])
    _, rt_format, _, dest_format, number = formats['16_16_16_16']
    state = rb.registers(rt_format) + [
        ('RB_BLEND_RED', [f2w(v) for v in CONSTANT])]
    resolve = gpugen.resolve_registers(
        rb.WIDTH, rb.HEIGHT, dest_format, rb.TEXEL_BYTES[dest_format], number)
    for mode, control, mask in DESTINATION_FACTOR_MODES:
        rb.test(suite, f'16_16_16_16 {mode}', 'src', state, resolve,
                passes=[([('RB_BLENDCONTROL0', [NO_BLEND])],
                         rb.fetch('dst'))],
                after_passes=[('RB_BLENDCONTROL0', [control]),
                              ('RB_COLOR_MASK', [mask])])
    # Alpha blends one after another on the 7e3 formats, whose 2-bit alpha is
    # rounded after each: 'dst' unblended, then 'src' LAYERS times.
    for fname in ('2_10_10_10_FLOAT', '2_10_10_10_FLOAT_AS_16_16_16_16'):
        _, rt_format, _, dest_format, number = formats[fname]
        state = rb.registers(rt_format)
        resolve = gpugen.resolve_registers(
            rb.WIDTH, rb.HEIGHT, dest_format, rb.TEXEL_BYTES[dest_format],
            number)
        for mode, control in LAYERED_MODES:
            layers = [([('RB_BLENDCONTROL0', [NO_BLEND])], rb.fetch('dst'))]
            layers += [([('RB_BLENDCONTROL0', [control])],
                        rb.fetch('src'))] * (LAYERS - 1)
            rb.test(suite, f'{fname} {mode} x{LAYERS}', 'src', state, resolve,
                    passes=layers,
                    after_passes=[('RB_BLENDCONTROL0', [control])])
    # The 2-bit alpha of the 7e3 formats, which truncates what the blend
    # gives: every source alpha of the fixed point over each destination
    # alpha.
    suite.add_texture('alpha ramp', alpha_texture(
        0.75, lambda i: (i % 1024 + i // 1024) / 1024))
    for first, name in enumerate(ALPHA_RAMP_DESTINATIONS):
        suite.add_texture(name, alpha_texture(
            0.25, lambda i, first=first: (2 * first + i // 1024) / 3))
    for fname in ('2_10_10_10_FLOAT', '2_10_10_10_FLOAT_AS_16_16_16_16'):
        _, rt_format, _, dest_format, number = formats[fname]
        state = rb.registers(rt_format) + [
            ('RB_BLEND_RED', [f2w(v) for v in CONSTANT])]
        resolve = gpugen.resolve_registers(
            rb.WIDTH, rb.HEIGHT, dest_format, rb.TEXEL_BYTES[dest_format],
            number)
        for mode, control in ALPHA_RAMP_MODES:
            for dst in ALPHA_RAMP_DESTINATIONS:
                rb.test(suite, f'{fname} ramp {mode} over {dst[10:]}',
                        'alpha ramp', state, resolve,
                        passes=[([('RB_BLENDCONTROL0', [NO_BLEND])],
                                 rb.fetch(dst))],
                        after_passes=[('RB_BLENDCONTROL0', [control])])
