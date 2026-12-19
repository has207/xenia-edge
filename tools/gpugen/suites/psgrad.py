"""Texture fetches with the computed LOD (gradients from the pixel quad, no
register gradients) under divergent control flow: the level a pixel fetches
when its quad neighbours skipped computing the coordinates or the fetch.

psflow1's rectangle, prologue, textures and predicate patterns P: checker
(two pixels of each quad), half (x >= 32), single (four pixels) and lane0
(quad lane 0), setp_gt setting the predicate in P (where the pattern is
+1). 'lvl' is texlod's 64x64 k_8_8_8_8 texture with levels 0-6, every
texel of level k (32 k, 255 - 32 k, 32 k, 255), fetched with point min,
mag and mip filtering, so the fetched x * 255 / 32 is the level. The
coordinates are r2.xy = (x, y) / 16, four texels a pixel: level 2.

Every test starts r2 at c8 and r3 at c9, writes r2.zw = (x, y), and exports
r3 and r2 = (u, v, x, y) as elements 2p and 2p + 1. A pixel that didn't
fetch keeps r3 = (-1010, -1011, -1012, -1013), one that didn't compute its
coordinates keeps r2.xy = (-1000, -1001). Gradients between computed and
kept coordinates are about 64000 texels (level 6, the last); a quad keeping
them in all four pixels has none (level 0).

- 'baseline': coordinates and fetch unconditional: level 2 everywhere.
- 'jmp pred 0 over fetch P': a jmp on 0 over an exec computing the
  coordinates and fetching, taken only where all of a vector is out of P:
  level 2 in each vector with a pixel in P, r3 kept in the others.
- 'fetch in exec pred P': the coordinates and the fetch in a cond_exec_pred
  on 1, which a vector runs if any of its pixels is in P: as the jmp.
- 'tfetch predicated P': the coordinates unconditional, the tfetch
  predicated on 1: level 2 in P, r3 kept out of it.
- 'coords predicated P': the coordinates predicated on 1, the fetch
  unconditional: level 2 in quads all in P, 0 in quads all out of it, 6
  where a quad mixes them. Which pixels of a lane0 quad read 6 shows
  whether the gradients are per quad or per row and column.
- 'exp adjust h v': the baseline with the fetch constant's horizontal and
  vertical gradient exponent biases: level 2 + max(h, v), clamped to 0-6,
  where they apply, 2 where they don't.
- 'register exp adjust h v': the same four texels a pixel as register
  gradients.
"""

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gpugen  # noqa: E402
import psflow1  # noqa: E402
import texlod  # noqa: E402
import xenos as x  # noqa: E402

TEX_LVL = 4
C_SCALE = 80
C_GRADIENTS = 81
PATTERNS = ('checker', 'half', 'single', 'lane0')
EXP_ADJUSTS = [(n, n) for n in (-16, -15, -8, -2, -1, 1, 2, 15)] + [
    (1, 0), (0, 1)]
on, mov, NOP = psflow1.on, psflow1.mov, psflow1.NOP


def coords(predicate=None):
    """r2.xy = (x, y) / 16."""
    return x.alu(vector_op=x.V_MUL, vector_dest=2, vector_mask=0x3,
                 src1=x.r(1), src2=x.c(C_SCALE), predicate=predicate)


def fetch(predicate=None):
    """r3 = 'lvl' at r2.xy, the computed LOD, after the instructions before
    it."""
    return x.tfetch(3, 2, 'xy', TEX_LVL, predicate=predicate).serialized()


def build(suite):
    psflow1.setup(suite)
    side = texlod.SIDE
    suite.add_texture('lvl base', [texlod.tag(0)] * (side * side))
    suite.add_texture('lvl mips', [texlod.tag(1 + d // texlod.MIP_SPACING)
                                   for d in range(6 * texlod.MIP_SPACING)])
    constants = psflow1.constants()
    constants[256 + C_SCALE] = [gpugen.f2w(1 / 16)] * 2 + [0, 0]
    constants[256 + C_GRADIENTS] = [gpugen.f2w(1 / 16), 0, 0,
                                    gpugen.f2w(1 / 16)]

    def fetch_constants(**constant):
        out = psflow1.fetch_constants()
        out[TEX_LVL] = (gpugen.texture_constant(
            texlod.F8888, side, side, pitch=side, mips=texlod.LEVELS,
            **constant), ('lvl base', 'lvl mips'))
        return out

    exports = [[gpugen.export_copy(3)], [gpugen.export_copy(2)]]

    def test(name, flow, **constant):
        def body(s):
            s.exec_([mov(2, x.r(1, 'xyxy'), mask=0xC)])
            flow(s)
        suite.test(name, gpugen.resolve_vertex_shader(), constants=constants,
                   elements=2,
                   pixel_shader=psflow1.export_shader(body, exports,
                                                      serialize=True),
                   program_cntl=psflow1.PROGRAM_CNTL,
                   registers=psflow1.registers(), draw=psflow1.RECT_DRAW,
                   fetch_constants=fetch_constants(**constant))

    test('baseline', lambda s: s.exec_([coords(), fetch()]))

    def jump(name):
        def flow(s):
            s.exec_([on(name)], predicate_clean=False)
            s.jmp('skip', ('pred', False))
            s.exec_([coords(), fetch()])
            s.label('skip')
            s.exec_([NOP])
        return flow

    def in_exec(name):
        def flow(s):
            s.exec_([on(name)], predicate_clean=False)
            s.exec_([coords(), fetch()], condition=('pred', True))
        return flow

    for name in PATTERNS:
        test(f'jmp pred 0 over fetch {name}', jump(name))
    for name in PATTERNS:
        test(f'fetch in exec pred {name}', in_exec(name))
    for name in PATTERNS:
        test(f'tfetch predicated {name}', lambda s, name=name: s.exec_(
            [coords(), on(name), fetch(True)]))
    for name in PATTERNS:
        test(f'coords predicated {name}', lambda s, name=name: s.exec_(
            [on(name), coords(True), fetch()]))

    def register_gradients(s):
        s.exec_([coords(), mov(4, x.c(C_GRADIENTS))])
        s.exec_([x.set_texture_state(x.FETCH_SET_GRADIENTS_HORZ, 4,
                                     'xy').serialized(),
                 x.set_texture_state(x.FETCH_SET_GRADIENTS_VERT, 4, 'zw'),
                 x.tfetch(3, 2, 'xy', TEX_LVL,
                          use_reg_gradients=True).serialized()])

    for h, v in EXP_ADJUSTS:
        test(f'exp adjust {h} {v}', lambda s: s.exec_([coords(), fetch()]),
             grad_exp_adjust=(h, v))
    test('register baseline', register_gradients)
    for h, v in EXP_ADJUSTS:
        test(f'register exp adjust {h} {v}', register_gradients,
             grad_exp_adjust=(h, v))
