"""Reading back what the GPU just wrote to memory, in the next draw.

- resolve: the rb suite's draw of the 'ramp' texture into a 64x32
  32_32_FLOAT render target, resolved raw to the test's output.
- vfetch after resolve: a vertex shader per texel vfetches the resolve
  output (32_32_FLOAT, 2 dwords per vertex) and exports it.
- tfetch after resolve: the same through a point sampled texture fetch of
  the resolve output as the tiled 64x32 texture it is, at texel centers.
- resolve 128bpp: the same draw into a 16_16_16_16_FLOAT render target,
  resolved converted to a 32_32_32_32_FLOAT texture, and 'vfetch after
  resolve 128bpp' reading it as 4 dwords per vertex.
- export: a vertex shader exports (v, 2v, -v, 1 / (v + 1)) per vertex.
- vfetch after export: vfetches the export output as above.
Nothing touches the memory with the CPU in between, so a reader sees the
writer's data only if the emulator moved it there on its own.
"""

import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gpugen  # noqa: E402
import rb  # noqa: E402
import xenos as x  # noqa: E402

TEXELS = rb.WIDTH * rb.HEIGHT
READ_SLOT = 2
F32_32_32_32_TEXTURE = 38
f2w = gpugen.f2w


def vertex_fetch_constant(dwords):
    """Vertex fetch constant words for a buffer of `dwords`, the address
    added by the executor, 8in32 like the export and resolve wrote it."""
    return [3, 2 | (dwords << 2), 0, 0, 0, 0]


def build(suite):
    rng = random.Random(0x5EAD)
    suite.set_inputs(rb.RECT, 2)
    suite.export_slots = TEXELS
    suite.add_texture('ramp', rb.ramp_texture(rng))
    k = gpugen.C_FIRST_FREE

    # The rb suite's render target draw, resolved raw.
    _, rt_format, texel_bytes, dest_format, number = {
        f[0]: f for f in rb.FORMATS}['32_32_FLOAT']
    resolve = gpugen.resolve_registers(rb.WIDTH, rb.HEIGHT, dest_format,
                                       texel_bytes, number, command=0)
    rb.test(suite, 'resolve', 'ramp', rb.registers(rt_format), resolve)

    draw = (gpugen.pm4.PRIM_POINT_LIST, 0, TEXELS)
    move = gpugen.export_copy(1)

    # vfetch r1 = buffer[r0.x], the missing components as constants.
    vfetch = x.vfetch(1, 0, 'x', READ_SLOT, 0, x.VF_32_32_FLOAT, 2,
                      dst_swizzle='xy01')
    suite.test('vfetch after resolve', gpugen.memexport_shader(
        0, [], [[move]], fetches=[vfetch]), draw=draw,
        fetch_constants={READ_SLOT: (vertex_fetch_constant(2 * TEXELS),
                                     ('vertex', 'resolve'))})

    # A float16 render target resolved to 128bpp.
    rt_format_16, _, _, _ = {f[0]: f for f in rb.FORMATS}[
        '16_16_16_16_FLOAT'][1:]
    resolve_128 = gpugen.resolve_registers(rb.WIDTH, rb.HEIGHT,
                                           F32_32_32_32_TEXTURE, 16, 7)
    rb.test(suite, 'resolve 128bpp', 'ramp', rb.registers(rt_format_16),
            resolve_128)
    vfetch_128 = x.vfetch(1, 0, 'x', READ_SLOT, 0, x.VF_32_32_32_32_FLOAT, 4)
    suite.test('vfetch after resolve 128bpp', gpugen.memexport_shader(
        0, [], [[move]], fetches=[vfetch_128]), draw=draw,
        fetch_constants={READ_SLOT: (vertex_fetch_constant(4 * TEXELS),
                                     ('vertex', 'resolve 128bpp'))})

    # tfetch r1 at ((v % 64) + 0.5, (v // 64) + 0.5) unnormalized:
    # r2 = v * (1, 1/64) floored for y, x = v - 64 y.
    prologue = [
        x.alu(vector_op=x.V_MUL, vector_dest=2, vector_mask=0x3,
              src1=x.r(0, 'xxxx'), src2=x.c(k)),
        x.alu(vector_op=x.V_FLOOR, vector_dest=2, vector_mask=0x2,
              src1=x.r(2), src2=x.r(2)),
        x.alu(vector_op=x.V_MAD, vector_dest=2, vector_mask=0x1,
              src1=x.r(2, 'yyyy'), src2=x.c(k + 1), src3=x.r(0, 'xxxx')),
        x.alu(vector_op=x.V_ADD, vector_dest=2, vector_mask=0x3,
              src1=x.r(2), src2=x.c(k + 2)),
    ]
    constants = {k: [f2w(1.0), f2w(1.0 / rb.WIDTH), 0, 0],
                 k + 1: [f2w(-rb.WIDTH), 0, 0, 0],
                 k + 2: [f2w(0.5), f2w(0.5), 0, 0]}
    tfetch = x.tfetch(1, 2, 'xy', READ_SLOT, dst_swizzle='xy01',
                      denormalized=True, mag_filter=0, min_filter=0,
                      mip_filter=0, aniso_filter=0)
    texture = gpugen.texture_constant(dest_format, rb.WIDTH, rb.HEIGHT,
                                      pitch=rb.WIDTH)
    texture[0] |= 1 << 31  # tiled, as the resolve wrote it
    suite.test('tfetch after resolve', gpugen.memexport_shader(
        0, [], [[move]], fetches=[tfetch.serialized()], prologue=prologue),
        constants=constants, draw=draw,
        fetch_constants={READ_SLOT: (texture, ('texture', 'resolve'))})

    # export r1 = (v, 2v, -v, 1 / (v + 1)).
    body = [
        x.alu(vector_op=x.V_MUL, vector_dest=1, vector_mask=0x7,
              src1=x.r(0, 'xxxx'), src2=x.c(k + 3)),
        x.alu(vector_op=x.V_ADD, vector_dest=3, vector_mask=0x1,
              src1=x.r(0, 'xxxx'), src2=x.c(k + 4)),
        x.alu(scalar_op=x.S_RCP, scalar_dest=1, scalar_mask=0x8,
              src3=x.r(3, 'xxxx')),
    ]
    suite.test('export', gpugen.memexport_shader(0, body, [[move]],
                                                 fetches=[]),
               constants={k + 3: [f2w(1.0), f2w(2.0), f2w(-1.0), 0],
                          k + 4: [f2w(1.0), 0, 0, 0]}, draw=draw)
    vfetch4 = x.vfetch(1, 0, 'x', READ_SLOT, 0, x.VF_32_32_32_32_FLOAT, 4)
    suite.test('vfetch after export', gpugen.memexport_shader(
        0, [], [[move]], fetches=[vfetch4]), draw=draw,
        fetch_constants={READ_SLOT: (vertex_fetch_constant(4 * TEXELS),
                                     ('vertex', 'export'))})
