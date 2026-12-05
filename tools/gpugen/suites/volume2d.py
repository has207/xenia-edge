"""A 3D texture fetched with a 2D fetch instruction. A pixel shader fetches
texel (x, y) unnormalized at its pixel position into the 64x32 k_8_8_8_8
render target, resolved converted to k_8_8_8_8, so each texel comes back
exact. The 'volume' texture is a tiled 64x32x4 k_8_8_8_8 3D texture of random
texels, point sampled, and 'stack' a tiled 64x32 k_8_8_8_8 texture stacked 4
deep. Tests, in this order, the texture cache carrying over between them:
- 'stacked as 3D z 2.5', 'stacked as 2D z 2.5': 'stack' through a 3D and a
  2D fetch with all three source components, z 2.5.
- 'as 3D': a 3D fetch at z 0.5, slice 0.
- 'as 2D': the rb suite's 2D fetch of the same fetch constant, its source
  swizzle xy encoded as xyx, so the third component is x + 0.5.
- 'as 2D z 2.5': a 2D fetch with all three source components, z 2.5.
- 'as 2D zyxw': as 'as 2D', through a fetch constant that differs only in its
  ZYXW swizzle.
- 'rewrite': the 'pattern' texture drawn into the render target and resolved
  into the first 8 KB of 'volume' instead of the test's output.
- The four fetches again, 'after rewrite', of what the Resolve left there.
"""

import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gpugen  # noqa: E402
import rb  # noqa: E402
import xenos as x  # noqa: E402

K_8_8_8_8 = 6
DEPTH = 4
DIMENSION_3D = 2 << 9
SWIZZLE_ZYXW = 0x60A
RESOLVE = gpugen.resolve_registers(rb.WIDTH, rb.HEIGHT, K_8_8_8_8, 4)


def volume_constant(swizzle=gpugen.SWIZZLE_XYZW):
    """The tiled 64x32x4 k_8_8_8_8 3D texture, point sampled."""
    words = gpugen.texture_constant(K_8_8_8_8, rb.WIDTH, rb.HEIGHT,
                                    swizzle=swizzle)
    words[0] |= 1 << 31
    words[2] = (rb.WIDTH - 1) | ((rb.HEIGHT - 1) << 11) | ((DEPTH - 1) << 22)
    words[5] = (words[5] & ~(3 << 9)) | DIMENSION_3D
    return words


def stacked_constant():
    """The tiled 64x32 k_8_8_8_8 texture stacked 4 deep, point sampled."""
    words = gpugen.texture_constant(K_8_8_8_8, rb.WIDTH, rb.HEIGHT)
    words[0] |= 1 << 31
    words[1] |= 1 << 10
    words[2] |= (DEPTH - 1) << 26
    return words


CONSTANTS = {256 + rb.K: [gpugen.f2w(0.5), gpugen.f2w(2.5), 0, 0]}


def pixel_shader_xyz(dimension, z):
    """oC0 = texel (|PsParamGen.xy| + 0.5, `z`) through a fetch of
    `dimension` (1 2D, 2 3D) with all three source components, unnormalized,
    `z` 'x' for c8.x (0.5) or 'y' for c8.y (2.5)."""
    s = x.Shader()
    s.exec_([x.alu(vector_op=x.V_ADD, vector_dest=1, vector_mask=0x3,
                   src1=x.r(0, absolute=True), src2=x.c(rb.K, 'xxxx')),
             x.alu(vector_op=x.V_MAX, vector_dest=1, vector_mask=0x4,
                   src1=x.c(rb.K, z * 4), src2=x.c(rb.K, z * 4))])
    s.exec_([x.tfetch(2, 1, 'xyz', rb.SLOT, dimension=dimension,
                      denormalized=True).serialized()])
    s.alloc(x.ALLOC_COLORS, 0)
    s.exec_([x.alu(vector_op=x.V_MAX, vector_dest=0, vector_mask=0xF,
                   export=True, src1=x.r(2), src2=x.r(2))], end=True)
    return s


def build(suite):
    rng = random.Random(0x3D2D)
    suite.set_inputs(rb.RECT, 2)
    # A tiled 64x32x4 32bpp volume is 32 KB.
    suite.add_texture('volume', [rng.getrandbits(32)
                                 for _ in range(rb.WIDTH * rb.HEIGHT * DEPTH)])
    suite.add_texture('pattern', [gpugen.f2w(rng.random())
                                  for _ in range(rb.WIDTH * rb.HEIGHT * 4)])
    suite.add_texture('stack', [rng.getrandbits(32)
                                for _ in range(rb.WIDTH * rb.HEIGHT * DEPTH)])
    state = rb.registers(0)

    def fetch_test(name, pixel, swizzle=gpugen.SWIZZLE_XYZW, stacked=False):
        constant = (stacked_constant(), 'stack') if stacked else (
            volume_constant(swizzle), 'volume')
        suite.test(name, gpugen.resolve_vertex_shader(), constants=CONSTANTS,
                   pixel_shader=pixel, program_cntl=rb.PROGRAM_CNTL,
                   registers=state, fetch_constants={rb.SLOT: constant},
                   draw=rb.RECT_DRAW, resolve=RESOLVE)

    fetch_test('stacked as 3D z 2.5', pixel_shader_xyz(2, 'y'), stacked=True)
    fetch_test('stacked as 2D z 2.5', pixel_shader_xyz(1, 'y'), stacked=True)

    for suffix in ('', ' after rewrite'):
        if suffix:
            suite.test('rewrite', gpugen.resolve_vertex_shader(),
                       constants=CONSTANTS, pixel_shader=rb.pixel_shader(),
                       program_cntl=rb.PROGRAM_CNTL, registers=state,
                       fetch_constants=rb.fetch('pattern'), draw=rb.RECT_DRAW,
                       resolve=RESOLVE, resolve_to='volume')
        fetch_test(f'as 3D{suffix}', pixel_shader_xyz(2, 'x'))
        fetch_test(f'as 2D{suffix}', rb.pixel_shader())
        fetch_test(f'as 2D z 2.5{suffix}', pixel_shader_xyz(1, 'y'))
        fetch_test(f'as 2D zyxw{suffix}', rb.pixel_shader(), SWIZZLE_ZYXW)
