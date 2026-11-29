"""XamTaskSchedule corpus: the thread a task's callback runs on and its
priority, for the task types and flags titles pass.

The callback is common.probe. A type 2 task gets a thread of its own. Type 4,
which NULL args stand for, and type 8 go to XAM's worker pool, whose worker
that takes it, and so its CPU, varies from run to run, so a pooled task's CPU
isn't recorded. XAM keeps 0x00080000 only for a title with the
ForegroundTasks privilege, which this XEX lacks, or with 0x20000000 also set.

The spin scenarios schedule a task and then spin on the executor's CPU,
without waiting or yielding, until the probe runs or a second passes. A task
that runs where the executor does starves behind it.
"""

import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from common import PENDING, message, probe, without_cpu  # noqa: E402

DEDICATED = 2
NO_ARGS = None
# A second of the 49.875 MHz timebase.
SPIN_TICKS = 49875000
SPIN_FRAME = 0x80

TASKS = (
    ('type 2, foreground without the privilege', 0x02080002, 0),
    ('type 2, foreground kept by 0x20000000', 0x22080002, 0),
    ('type 2, no other flags', 0x00000002, 0),
    ('type 2, CPU from value2', 0x80000002, 3),
    ('type 8', 0x00000008, 0),
    ('type 8, 0x00402008', 0x00402008, 0),
    ('NULL args', NO_ARGS, 0),
    ('type 4', 0x00000004, 0),
    ('type 4, foreground without the privilege', 0x02080004, 0),
)

SPINS = (
    ('spin, NULL args', NO_ARGS),
    ('spin, type 2', 0x00000002),
)


def schedule_and_spin(s):
    """XamTaskSchedule with r3-r6, then a spin until the message r4 stops
    pending. Returns 1 if it did within SPIN_TICKS, 0 if not, or
    XamTaskSchedule's failure."""
    def emit(a, r, thunk):
        a.label(r.entry)
        a.mflr(12)
        a.stw(12, -8, 1)
        a.std(30, -0x18, 1)
        a.std(31, -0x10, 1)
        a.stwu(1, -SPIN_FRAME, 1)
        a.mr(31, 4)
        a.call(thunk('XamTaskSchedule'))
        a.cmpwi(3, 0)
        a.blt(r.label('out'))
        a.mftb(30)
        a.label(r.label('spin'))
        a.lwz(3, 0, 31)
        a.cmplwi(3, PENDING)
        a.bne(r.label('ran'))
        a.mftb(0)
        a.subf(0, 30, 0)
        a.load32(11, SPIN_TICKS)
        a.cmplw(0, 11)
        a.blt(r.label('spin'))
        a.li(3, 0)
        a.b(r.label('out'))
        a.label(r.label('ran'))
        a.li(3, 1)
        a.label(r.label('out'))
        a.addi(1, 1, SPIN_FRAME)
        a.lwz(12, -8, 1)
        a.mtlr(12)
        a.ld(30, -0x18, 1)
        a.ld(31, -0x10, 1)
        a.blr()
    return s.routine('schedule and spin', emit)


def task_args(s, flags, value2):
    if flags is NO_ARGS:
        return 0
    return s.alloc(8, 'args', struct.pack('>II', flags, value2))


def build(corpus):
    for name, flags, value2 in TASKS:
        s = corpus.scenario(name)
        callback = probe(s)
        msg = message(s)
        args = task_args(s, flags, value2)
        handle_out = s.alloc(4, 'task handle')
        task = s.variable('task')
        dedicated = flags is not NO_ARGS and flags & 0x1F == DEDICATED
        capture = [msg] if dedicated else without_cpu(msg)
        s.call('XamTaskSchedule', callback, msg, args, handle_out, wait=msg,
               capture=capture, store=[(task, handle_out)], name='schedule')
        s.call('XamTaskCloseHandle', task, name='close')
    for name, flags in SPINS:
        s = corpus.scenario(name)
        callback = probe(s)
        msg = message(s)
        args = task_args(s, flags, 0)
        handle_out = s.alloc(4, 'task handle')
        task = s.variable('task')
        # The wait lets a task that starved run before the next scenario
        # reuses the arena.
        s.call(schedule_and_spin(s), callback, msg, args, handle_out,
               wait=msg, store=[(task, handle_out)], name='schedule')
        s.call('XamTaskCloseHandle', task, name='close')
