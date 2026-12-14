"""The fetch constant's mip range (MipMinLevel, MipMaxLevel in word 4) from
vertex shaders, including ranges with the minimum above the maximum: which
level each LOD reads.

'lvl' is texlod's 64x64 k_8_8_8_8 texture with levels 0-6, not packed (each
level from 1 on 2048 dwords apart under the mip address): every texel of
level k is (32 k, 255 - 32 k, 32 k, 255), so z is 32 (k + f) for the blend f
between levels k and k + 1 with mip filtering linear, 32 k with point.

Vertex v (1024): r1 = (0.3, 0.6, -1 + v / 128, 0): LODs -1 to 7 in steps
of 1/128. r2 = isotropic gradients (g, 0, 0, g), g = 2^(-1 + v / 128) / 64:
LOD log2 of g in base texels, the same sweep.
"""

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import gpugen  # noqa: E402
import xenos as x  # noqa: E402

SLOT = 1
VERTICES = 1024
SIDE = 64
MIP_SPACING = 2048
F8888 = 6
POINT, LINEAR = 0, 1
TRILINEAR_POINT = (POINT, POINT, LINEAR)
ALL_POINT = (POINT, POINT, POINT)
f2w = gpugen.f2w


def inputs():
    words = []
    for v in range(VERTICES):
        lod = -1 + v / 128
        g = 2.0 ** lod / SIDE
        words += [f2w(0.3), f2w(0.6), f2w(lod), 0, f2w(g), 0, 0, f2w(g)]
    return words


def tag(level):
    t = 32 * level
    return t | (255 - t) << 8 | t << 16 | 0xFF << 24


def build(suite):
    suite.set_inputs(inputs(), 8)
    suite.add_texture('lvl base', [tag(0)] * (SIDE * SIDE))
    suite.add_texture('lvl mips', [tag(1 + d // MIP_SPACING)
                                   for d in range(6 * MIP_SPACING)])
    vertex = gpugen.fetch_inputs(8)
    move = gpugen.export_copy(3)

    def test(name, mips, filters=TRILINEAR_POINT, gradients=False,
             vol_filters=0, **constant):
        words = gpugen.texture_constant(F8888, SIDE, SIDE, filters=filters,
                                        pitch=SIDE, mips=mips, **constant)
        words[4] |= vol_filters
        keywords = dict(use_reg_gradients=True) if gradients else dict(
            use_reg_lod=True, use_comp_lod=False)
        if gradients:
            sets = [x.set_texture_state(x.FETCH_SET_GRADIENTS_HORZ, 2,
                                        'xy').serialized(),
                    x.set_texture_state(x.FETCH_SET_GRADIENTS_VERT, 2, 'zw')]
        else:
            sets = [x.set_texture_state(x.FETCH_SET_LOD, 1, 'z').serialized()]
        fetches = vertex + sets + [x.tfetch(3, 1, 'xy', SLOT, **keywords)]
        suite.test(name, gpugen.memexport_shader(8, [], [[move]],
                                                 fetches=fetches),
                   fetch_constants={SLOT: (words, ('lvl base', 'lvl mips'))})

    # Ranges in order, as references.
    for mips in ((0, 6), (2, 4), (3, 3), (0, 0)):
        test(f'register lod {mips[0]}-{mips[1]}', mips)
    # The minimum above the maximum.
    for mips in ((7, 0), (6, 0), (5, 0), (3, 0), (1, 0), (4, 1), (5, 2),
                 (15, 0), (15, 3)):
        test(f'register lod {mips[0]}-{mips[1]}', mips)
    test('register lod 5-2 mip point', (5, 2), ALL_POINT)
    test('register lod 7-0 mip point', (7, 0), ALL_POINT)
    # Word 4 as 584107F5 sets it: 0xC1F (linear mips) and 0x1F (point mips).
    test('register lod 7-0 word 4 0xC1F', (7, 0), (LINEAR, LINEAR, LINEAR),
         vol_filters=3, aniso_walk=(1, 1))
    test('register lod 7-0 word 4 0x1F', (7, 0), (LINEAR, LINEAR, POINT),
         vol_filters=3)
    # Computed from gradients.
    for mips in ((0, 6), (7, 0), (5, 2)):
        test(f'gradients {mips[0]}-{mips[1]}', mips, gradients=True)
