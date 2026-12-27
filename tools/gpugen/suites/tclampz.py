"""The clamp mode of the third texture coordinate. A pixel shader fetches texel
(x, y) into the 64x32 k_8_8_8_8 render target, resolved converted to
k_8_8_8_8, with z = -2 + y / 4, so each row reads one z from -2 to 5.75. The
textures are tiled 64x32 k_8_8_8_8 ones of random texels, point sampled:
'stack' stacked 4 deep and 'volume' 3D with a depth of 4. x and y are clamped
to the edge. Tests, for each ClampMode of z:
- 'stacked 2D MODE': 'stack' through a 2D fetch with all three source
  components, 'stacked 3D MODE' through a 3D one, 'volume MODE': 'volume'
  through a 3D fetch, all with normalized coordinates.
- The same with ' unnormalized' coordinates, z being the same values.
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
CLAMP_MODES = ('repeat', 'mirror', 'edge', 'mirror edge', 'halfway',
               'mirror halfway', 'border', 'mirror border')
RESOLVE = gpugen.resolve_registers(rb.WIDTH, rb.HEIGHT, K_8_8_8_8, 4)


def constant(stacked, clamp_z):
    words = gpugen.texture_constant(K_8_8_8_8, rb.WIDTH, rb.HEIGHT,
                                    clamp=(2, 2, clamp_z))
    words[0] |= 1 << 31
    if stacked:
        words[1] |= 1 << 10
        words[2] |= (DEPTH - 1) << 26
    else:
        words[2] = ((rb.WIDTH - 1) | ((rb.HEIGHT - 1) << 11) |
                    ((DEPTH - 1) << 22))
        words[5] = (words[5] & ~(3 << 9)) | DIMENSION_3D
    return words


def constants(unnormalized):
    """c8: the bias and c9: the scale of (x, y, z) from (x, y, y)."""
    size = (1, 1) if unnormalized else (rb.WIDTH, rb.HEIGHT)
    f2w = gpugen.f2w
    return {256 + rb.K: [f2w(0.5 / size[0]), f2w(0.5 / size[1]), f2w(-2), 0],
            256 + rb.K + 1: [f2w(1 / size[0]), f2w(1 / size[1]), f2w(0.25),
                             0]}


def pixel_shader(dimension, unnormalized):
    s = x.Shader()
    s.exec_([x.alu(vector_op=x.V_MAD, vector_dest=1, vector_mask=0x7,
                   src1=x.r(0, 'xyyy', absolute=True), src2=x.c(rb.K + 1),
                   src3=x.c(rb.K))])
    s.exec_([x.tfetch(2, 1, 'xyz', rb.SLOT, dimension=dimension,
                      denormalized=unnormalized).serialized()])
    s.alloc(x.ALLOC_COLORS, 0)
    s.exec_([x.alu(vector_op=x.V_MAX, vector_dest=0, vector_mask=0xF,
                   export=True, src1=x.r(2), src2=x.r(2))], end=True)
    return s


def build(suite):
    rng = random.Random(0xC1A2)
    suite.set_inputs(rb.RECT, 2)
    for texture in ('stack', 'volume'):
        suite.add_texture(texture, [
            rng.getrandbits(32) for _ in range(rb.WIDTH * rb.HEIGHT * DEPTH)])
    state = rb.registers(0)
    for unnormalized in (False, True):
        for name, texture, dimension in (('stacked 2D', 'stack', 1),
                                         ('stacked 3D', 'stack', 2),
                                         ('volume', 'volume', 2)):
            for mode, mode_name in enumerate(CLAMP_MODES):
                suite.test(
                    f'{name} {mode_name}' +
                    (' unnormalized' if unnormalized else ''),
                    gpugen.resolve_vertex_shader(),
                    constants=constants(unnormalized),
                    pixel_shader=pixel_shader(dimension, unnormalized),
                    program_cntl=rb.PROGRAM_CNTL, registers=state,
                    fetch_constants={
                        rb.SLOT: (constant(texture == 'stack', mode),
                                  texture)},
                    draw=rb.RECT_DRAW, resolve=RESOLVE)
