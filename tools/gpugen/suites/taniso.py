"""Anisotropic filtering with register gradients, from vertex shaders.

Per vertex v (512): r1 = (start + v / 8 texels, 0.5) normalized, the
gradients set with setGradientH/V from constants, then a tfetch2D with
UseRegisterGradients and computed LOD. Single mip level, linear mag/min.
- impulse *: 256x16 k_8_8_8_8, zeros except column 128 = 1.0, swept from
  texel 96.5 to 160.5, so the result is the sum of the taps' bilinear
  weights on column 128 over the tap count: where the taps sit along the
  major axis and how many there are.
  - aniso a: AnisoFilter a, major 16 texels along x, minor 1/4 texel.
  - g n: 4:1, major n texels.
  - m n: 4:1, major 16, minor n texels along y (ratio 16 / n).
  - g n m n: 4:1, both axes.
  - vmajor: 4:1, the major axis given as the vertical gradient.
  - diagonal: 4:1, major (16, 8) texels.
  Each with the fetch constant's aniso walk bits (mag, min) 00 and 11, more
  majors and minors with 11 only, and g 1, 2, 4 and 16 with 10 and 01.
  - exp adjust h v: 4:1, walk 11, the fetch constant's horizontal and
    vertical gradient exponent biases.
- border / edge: 256x16 all 1.0, center swept from texel -24 to 40 with
  ClampToBorder (black) or ClampToEdge: how far toward the inside the
  footprint reaches.
"""

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import gpugen  # noqa: E402
import xenos as x  # noqa: E402

SLOT = 1
VERTICES = 512
WIDTH = 256
HEIGHT = 16
STEP = 1.0 / 8
f2w = gpugen.f2w


def build(suite):
    suite.set_generated(VERTICES)
    # 32bpp, so no 8in32 texel order is involved.
    impulse = bytearray(4 * WIDTH)
    impulse[4 * 128:4 * 129] = b'\xFF' * 4
    suite.add_texture('impulse', gpugen.texture_words(
        *([bytes(impulse)] * HEIGHT)))
    suite.add_texture('white', gpugen.texture_words(
        *([b'\xFF' * (4 * WIDTH)] * HEIGHT)))

    k = gpugen.C_FIRST_FREE
    # r1 = v * c[k] + c[k + 1], r4 = c[k + 2] (H), r5 = c[k + 3] (V).
    prologue = [
        x.alu(vector_op=x.V_MAD, vector_dest=1, vector_mask=0xF,
              src1=x.r(0, 'x'), src2=x.c(k), src3=x.c(k + 1)),
        x.alu(vector_op=x.V_MAX, vector_dest=4, vector_mask=0xF,
              src1=x.c(k + 2), src2=x.c(k + 2)),
        x.alu(vector_op=x.V_MAX, vector_dest=5, vector_mask=0xF,
              src1=x.c(k + 3), src2=x.c(k + 3)),
    ]
    fetches = [
        x.set_texture_state(x.FETCH_SET_GRADIENTS_HORZ, 4, 'xy').serialized(),
        x.set_texture_state(x.FETCH_SET_GRADIENTS_VERT, 5, 'xy').serialized(),
        x.tfetch(3, 1, 'xy', SLOT, use_reg_gradients=True).serialized(),
    ]
    move = gpugen.export_copy(3)

    def test(name, texture, start, h, v, aniso=3, clamp=2, walk=(0, 0),
             grad_exp_adjust=(0, 0)):
        """`start` texels along x, `h` and `v` gradients in texels."""
        constants = {
            k: [f2w(STEP / WIDTH), 0, 0, 0],
            k + 1: [f2w(start / WIDTH), f2w(0.5), 0, 0],
            k + 2: [f2w(h[0] / WIDTH), f2w(h[1] / HEIGHT), 0, 0],
            k + 3: [f2w(v[0] / WIDTH), f2w(v[1] / HEIGHT), 0, 0],
        }
        constant = gpugen.texture_constant(
            6, WIDTH, HEIGHT, filters=(1, 1, 0), clamp=(clamp, 2, 2),
            aniso=aniso, aniso_walk=walk, grad_exp_adjust=grad_exp_adjust)
        suite.test(name, gpugen.memexport_shader(
            0, [], [[move]], fetches=fetches, prologue=prologue),
            constants=constants,
            fetch_constants={SLOT: (constant, texture)})

    center = 128.5 - 32
    minor = (0, 0.25)
    for walk in ((0, 0), (1, 1)):
        w = f' walk {walk[0]}{walk[1]}'
        for aniso in range(6):
            test(f'impulse aniso {aniso}{w}', 'impulse', center, (16, 0),
                 minor, aniso=aniso, walk=walk)
        for major in (1, 2, 4, 8, 32, 64):
            test(f'impulse g {major}{w}', 'impulse', center, (major, 0),
                 minor, walk=walk)
        for minor_texels in (16, 12, 8, 6, 5, 4, 3):
            test(f'impulse m {minor_texels}{w}', 'impulse', center, (16, 0),
                 (0, minor_texels), walk=walk)
        test(f'impulse vmajor{w}', 'impulse', center, minor, (16, 0),
             walk=walk)
        test(f'impulse diagonal{w}', 'impulse', center, (16, 8), minor,
             walk=walk)
        test(f'border{w}', 'white', -24.0, (16, 0), minor, clamp=6, walk=walk)
        test(f'edge{w}', 'white', -24.0, (16, 0), minor, clamp=2, walk=walk)
    w = ' walk 11'
    for minor_texels in (15, 14, 13, 11, 10, 9, 7):
        test(f'impulse m {minor_texels}{w}', 'impulse', center, (16, 0),
             (0, minor_texels), walk=(1, 1))
    for major in (3, 5, 6, 12, 24):
        test(f'impulse g {major}{w}', 'impulse', center, (major, 0), minor,
             walk=(1, 1))
    for major, minor_texels in ((8, 6), (32, 24), (32, 20)):
        test(f'impulse g {major} m {minor_texels}{w}', 'impulse', center,
             (major, 0), (0, minor_texels), walk=(1, 1))
    for walk in ((1, 0), (0, 1)):
        w = f' walk {walk[0]}{walk[1]}'
        for major in (1, 2, 4, 16):
            test(f'impulse g {major}{w}', 'impulse', center, (major, 0),
                 minor, walk=walk)
    for adjust in ((-1, 0), (1, 0), (0, 5), (0, -1)):
        test(f'impulse exp adjust {adjust[0]} {adjust[1]}', 'impulse', center,
             (16, 0), minor, walk=(1, 1), grad_exp_adjust=adjust)
