"""Depth moved through memory to another EDRAM base, then tested against the
same geometry, as titles reload depth for a later pass. Each source runs
these tests in order, the EDRAM carrying over between them:
- 'depth': the geometry into a D24FS8 buffer at the depth suite's base,
  depth test ALWAYS with writes, resolved raw like the depth suite.
- 'equal in place': the same geometry with depth test EQUAL, no writes,
  against that buffer.
- 'raw': with a 1x color target at the depth buffer's base, color mask 0 and
  no depth test, a Resolve of color raw: the depth buffer's EDRAM bits as
  color, as titles copy depth out. A depth Resolve would order the pixels of
  each tile's halves as depth, not as color. At 2x the samples take twice the
  rows, so 'raw 0' and 'raw 1' copy them in two halves of two tiles each.
- 'reload': the rb suite's pixel shader point samples 'raw' (a tiled
  k_8_8_8_8 texture) into a 1x k_8_8_8_8 color target at RELOAD_BASE,
  resolved raw (the same bits again), at 2x 'reload 0' and 'reload 1'.
- 'equal after reload', 'greater equal after reload': the same geometry with
  depth test EQUAL or GREATER_EQUAL, no writes, against a D24FS8 buffer at
  RELOAD_BASE, which holds those bits now.
The equal tests first draw the 'zero' texture over the whole target with the
depth test off, then the 'one' texture (the 'depth' one for oDepth) with the
test, so a pixel that passes resolves to ones (in Y, Z and W for oDepth), at
2x the average of its samples.

Everything covers whole 80 pixel tiles, so no EDRAM is left from before the
suite: 80x32 pixels, resolved into textures of pitch 96.

Sources:
- 'plane': interpolated Z, the zdepth suite's 'plane' counterclockwise.
- 'reversed range': 'plane' through the viewport Z transform, scale -0.98
  offset 1, a depth range of [0.02, 1] whose near end float24 can't hold.
- 'plane 2x': 'plane' at 2x MSAA.
- 'oDepth': the rb suite's pixel shader exporting oDepth = X of the 'depth'
  texture (random depths in (0, 1), Y = Z = W = 1), PS export mode 3.
"""

import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import depth  # noqa: E402
import gpugen  # noqa: E402
import pm4  # noqa: E402
import rb  # noqa: E402
import zdepth  # noqa: E402

WIDTH, HEIGHT, PITCH = 80, 32, 96
RELOAD_BASE = 0x20
K_8_8_8_8 = 6
EQUAL, GREATER_EQUAL = 2, 6
SCISSOR = ('PA_SC_WINDOW_SCISSOR_BR', [(HEIGHT << 16) | WIDTH])
f2w = gpugen.f2w


def resolve(command=1, sample_select=0, source=0):
    """A Resolve of the 80x32 rectangle to k_8_8_8_8 of pitch 96."""
    registers = gpugen.resolve_registers(
        WIDTH, HEIGHT, K_8_8_8_8, 4, command=command,
        sample_select=sample_select, source=source)
    registers['pitch'] = PITCH | (HEIGHT << 16)
    registers['coherency'] = (PITCH * HEIGHT * 4 + 0x1FFF) & ~0xFFF
    registers['bytes'] = PITCH * HEIGHT * 4
    return registers


def quad(plane):
    """zdepth.quad over the 80x32 target, counterclockwise."""
    z0, a, b = plane
    x0, y0, x1, y1 = -0.5, -0.5, WIDTH - 0.5, HEIGHT - 0.5
    corners = [(x0, y1), (x1, y0), (x0, y0), (x0, y1), (x1, y1), (x1, y0)]
    return [[f2w(v) for v in (x, y, z0 + a * x + b * y, 1.0, 0, 0, 0, 1.0)]
            for x, y in corners]


def depth_texture(rng):
    return [w for _ in range(rb.WIDTH * rb.HEIGHT)
            for w in (f2w(rng.random()), f2w(1.0), f2w(1.0), f2w(1.0))]


def depth_state(base, depthcontrol, source):
    """rb.registers() at the source's sample count with the D24FS8 buffer at
    `base`, RB_DEPTHCONTROL `depthcontrol` and the source's registers."""
    state = []
    for register, values in rb.registers(
            samples=source['samples'], depth_format=depth.D24FS8,
            mode_cntl=source['mode_cntl']):
        if register == 'RB_DEPTH_INFO':
            values = [base | (depth.D24FS8 << 16)]
        elif register == 'RB_DEPTHCONTROL':
            values = [depthcontrol]
        elif register == 'PA_SC_WINDOW_SCISSOR_BR':
            continue
        state.append((register, values))
    return state + [SCISSOR] + source['extra']


def color_state(base, mask):
    return [('SQ_CONTEXT_MISC', [gpugen.SCREEN_XY]),
            ('RB_SURFACE_INFO', [WIDTH]),
            ('RB_COLOR_INFO', [base]),
            ('RB_COLOR_MASK', [mask]),
            SCISSOR,
            ('PA_SC_AA_CONFIG', [gpugen.AA_CONFIG[0]])]


def build(suite):
    rng = random.Random(0x2E10)
    words = [f2w(v) for v in (-0.5, -0.5, WIDTH - 0.5, -0.5, WIDTH - 0.5,
                              HEIGHT - 0.5)] + [0, 0]
    plane_draw = (pm4.PRIM_TRIANGLE_LIST, len(words) // 8, 6)
    words += [w for v in quad(zdepth.PLANES['plane']) for w in v]
    suite.set_inputs(words, 8)
    suite.add_texture('zero', rb.fill((0.0, 0.0, 0.0, 0.0)))
    suite.add_texture('one', rb.fill((1.0, 1.0, 1.0, 1.0)))
    suite.add_texture('depth', depth_texture(rng))
    plane = dict(shader=gpugen.interpolating_vertex_shader(8),
                 pixel=rb.pixel_shader(), program_cntl=zdepth.PROGRAM_CNTL,
                 draw=plane_draw, texture='one', mode_cntl=gpugen.MODE_CNTL,
                 samples=0, extra=[])
    # Screen space XY as Direct3D's draws, with the Z scale and offset.
    reversed_range = [('PA_CL_VTE_CNTL', [0x330]),
                      ('PA_CL_VPORT_ZSCALE', [f2w(-0.98), f2w(1.0)])]
    sources = {
        'plane': plane,
        'reversed range': dict(plane, extra=reversed_range),
        'plane 2x': dict(plane, samples=1),
        'oDepth': dict(plane, shader=gpugen.resolve_vertex_shader(),
                       pixel=rb.pixel_shader(depth=True),
                       program_cntl=((rb.PROGRAM_CNTL & ~(0xF << 27)) |
                                     (3 << 27)),
                       draw=rb.RECT_DRAW, texture='depth', mode_cntl=None),
    }
    for name, source in sources.items():
        shader = dict(shader=source['shader'], pixel=source['pixel'],
                      program_cntl=source['program_cntl'],
                      draw=source['draw'])
        # The average of the samples at 2x.
        color_resolve = resolve(sample_select=4 if source['samples'] else 0)

        def equal_test(test_name, base, func):
            passes = [([('RB_DEPTHCONTROL', [0]), SCISSOR],
                       rb.fetch('zero'))]
            after = [('RB_DEPTHCONTROL', [0x2 | (func << 4)])]
            rb.test(suite, test_name, source['texture'],
                    depth_state(base, 0x2 | (func << 4), source),
                    color_resolve, passes=passes, after_passes=after,
                    **shader)

        rb.test(suite, f'{name} depth', source['texture'],
                depth_state(rb.DEPTH_BASE, rb.DEPTHCONTROL, source),
                resolve(command=0, source=4), **shader)
        equal_test(f'{name} equal in place', rb.DEPTH_BASE, EQUAL)
        # Two tiles of 1x rows each.
        halves = [''] if not source['samples'] else [' 0', ' 1']
        for i, half in enumerate(halves):
            rb.test(suite, f'{name} raw{half}', 'zero',
                    color_state(rb.DEPTH_BASE + 2 * i, 0), resolve(command=0))
        # The raw bits through a point sampled tiled texture.
        texture = gpugen.texture_constant(K_8_8_8_8, WIDTH, HEIGHT,
                                          pitch=PITCH)
        texture[0] |= 1 << 31
        for i, half in enumerate(halves):
            suite.test(f'{name} reload{half}', gpugen.resolve_vertex_shader(),
                       constants=rb.CONSTANTS, pixel_shader=rb.pixel_shader(),
                       program_cntl=rb.PROGRAM_CNTL,
                       registers=color_state(RELOAD_BASE + 2 * i, 0xF),
                       fetch_constants={rb.SLOT: (
                           texture, ('texture', f'{name} raw{half}'))},
                       draw=rb.RECT_DRAW, resolve=resolve(command=0))

        equal_test(f'{name} equal after reload', RELOAD_BASE, EQUAL)
        equal_test(f'{name} greater equal after reload', RELOAD_BASE,
                   GREATER_EQUAL)
