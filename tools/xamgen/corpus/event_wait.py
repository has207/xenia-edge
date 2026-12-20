"""Event wait corpus: which waits a set, pulse or clear satisfies while other
threads are blocked on the event.

Each worker thread makes a number of waits on the same objects and records
every status. It runs on the executor's processor and the executor sleeps
after creating it, so it is blocked by the time the next step signals. A
routine makes the signals that have to follow each other with nothing in
between.

A worker waits with NtWaitForSingleObjectEx on one event and with
NtWaitForMultipleObjectsEx for any of two, where its status is the index of
the event that ended the wait.
"""

import struct

NOTIFICATION = 0
SYNCHRONIZATION = 1
USER_MODE = 1
WAIT_ANY = 1
AFFINITY_CPU0 = 0x01000000
PENDING = 0x3E5
SETTLE_MS = 20
# Outlasts every step a worker has to stay blocked for.
WAIT_MS = 500
SHORT_WAIT_MS = 100
EXIT_TIMEOUT_MS = 3000
# 50 MHz timebase ticks that outlast SHORT_WAIT_MS.
SPIN_TICKS = 10_000_000
FRAME = 0x80


def relative(s, milliseconds, name):
    return s.alloc(8, name, struct.pack('>q', -milliseconds * 10000))


def prolog(a, r):
    a.label(r.entry)
    a.mflr(12)
    a.stw(12, -8, 1)
    for n in (28, 29, 30, 31):
        a.std(n, -0x10 - 8 * (31 - n), 1)
    a.stwu(1, -FRAME, 1)


def epilog(a):
    a.addi(1, 1, FRAME)
    a.lwz(12, -8, 1)
    a.mtlr(12)
    for n in (28, 29, 30, 31):
        a.ld(n, -0x10 - 8 * (31 - n), 1)
    a.blr()


def worker_routine(s):
    """A thread start taking a worker's parameters at r3: its record, its
    handles, how many there are, its timeout and how many waits to make. The
    record is a word that stops pending once the waits are done, then their
    statuses."""
    def emit(a, r, thunk):
        prolog(a, r)
        a.mr(31, 3)
        a.lwz(30, 0x10, 31)
        a.lwz(29, 0, 31)
        a.label(r.label('next'))
        a.addi(29, 29, 4)
        a.lwz(3, 8, 31)
        a.cmpwi(3, 1)
        a.bne(r.label('any'))
        a.lwz(3, 4, 31)
        a.lwz(3, 0, 3)
        a.li(4, USER_MODE)
        a.li(5, 0)
        a.lwz(6, 0xC, 31)
        a.call(thunk('NtWaitForSingleObjectEx'))
        a.b(r.label('record'))
        a.label(r.label('any'))
        a.lwz(4, 4, 31)
        a.li(5, WAIT_ANY)
        a.li(6, USER_MODE)
        a.li(7, 0)
        a.lwz(8, 0xC, 31)
        a.call(thunk('NtWaitForMultipleObjectsEx'))
        a.label(r.label('record'))
        a.stw(3, 0, 29)
        a.addi(30, 30, -1)
        a.cmpwi(30, 0)
        a.bne(r.label('next'))
        a.sync()
        a.lwz(29, 0, 31)
        a.li(3, 0)
        a.stw(3, 0, 29)
        epilog(a)
    return s.routine('worker', emit)


def sequence(s, name, *exports, spin=0):
    """Calls each of `exports` with one of the handles the routine is given
    and no second argument, then spins for `spin` timebase ticks."""
    def emit(a, r, thunk):
        prolog(a, r)
        a.mr(29, 3)
        a.mr(30, 4)
        a.mr(31, 5)
        for register, export in zip((29, 30, 31), exports):
            a.mr(3, register)
            a.li(4, 0)
            a.call(thunk(export))
        if spin:
            a.mftb(30)
            a.load32(31, spin)
            a.label(r.label('spin'))
            a.mftb(3)
            a.subf(3, 30, 3)
            a.cmplw(3, 31)
            a.blt(r.label('spin'))
        a.li(3, 0)
        epilog(a)
    return s.routine(name, emit)


class Test:
    """A scenario with two events and the workers blocked on them."""

    def __init__(self, corpus, name, types=(SYNCHRONIZATION,) * 2):
        self.s = s = corpus.scenario(name)
        self.handles = s.alloc(16, 'handles')
        self.events = []
        for i, event_type in enumerate(types):
            event = s.variable(f'event {i}')
            s.call('NtCreateEvent', self.handles + 4 * i, 0, event_type, 0,
                   name=f'create event {i}',
                   store=[(event, self.handles + 4 * i)])
            self.events.append(event)
        self.settle_time = relative(s, SETTLE_MS, 'settle time')
        self.exit_timeout = relative(s, EXIT_TIMEOUT_MS, 'exit timeout')
        self.start = worker_routine(s)
        self.workers = []

    def worker(self, name, events, waits=1, wait_ms=WAIT_MS):
        """Starts a worker on `events`, a slice of the scenario's, and lets it
        block."""
        s = self.s
        first, count = events
        record = s.alloc(4 + 4 * waits, f'{name} record',
                         struct.pack('>I', PENDING))
        timeout = relative(s, wait_ms, f'{name} timeout')
        parameters = s.alloc(0x14, f'{name} parameters', struct.pack(
            '>5I', record.address, (self.handles + 4 * first).address, count,
            timeout.address, waits))
        slot = s.alloc(4, f'{name} handle')
        thread = s.variable(f'worker {len(self.workers)}')
        s.call('ExCreateThread', slot, 0, 0, 0, self.start, parameters,
               AFFINITY_CPU0, store=[(thread, slot)], name=f'create {name}')
        self.workers.append((name, record, thread))
        self.settle(f'let {name} block')
        return thread

    def settle(self, name):
        self.s.call('KeDelayExecutionThread', USER_MODE, 0, self.settle_time,
                    name=name,
                    capture=[record for _, record, _ in self.workers])

    def query(self, i):
        info = self.s.alloc(8, f'event {i} info')
        self.s.call('NtQueryEvent', self.events[i], info,
                    name=f'query event {i}', capture=[info])

    def finish(self):
        for name, record, thread in self.workers:
            self.s.call('NtWaitForSingleObjectEx', thread, USER_MODE, 0,
                        self.exit_timeout, name=f'wait for {name} to exit',
                        capture=[record])
            self.s.call('NtClose', thread, name=f'close {name}')
        for i, event in enumerate(self.events):
            self.s.call('NtClose', event, name=f'close event {i}')


SINGLE = (0, 1)
ANY = (0, 2)
SECOND = (1, 1)


def repeated(corpus, name, events, first, second):
    """Two signals in a row against one worker making three waits."""
    t = Test(corpus, f'{name}, {first} then {second}')
    t.worker('worker', events, waits=3)
    t.s.call(sequence(t.s, 'signal twice', first, second), t.events[0],
             t.events[0], name='signal twice')
    t.settle('after the signals')
    t.query(0)
    t.finish()


def setter_polls(corpus, name, events):
    """The setter waits right after its set, with the worker still to run."""
    t = Test(corpus, f'setter polls, {name}')
    t.worker('worker', events)
    zero = t.s.alloc(8, 'zero timeout', fill=0)

    def emit(a, r, thunk):
        prolog(a, r)
        a.mr(31, 4)
        a.li(4, 0)
        a.call(thunk('NtSetEvent'))
        a.li(3, 2)
        a.mr(4, 31)
        a.li(5, WAIT_ANY)
        a.li(6, USER_MODE)
        a.li(7, 0)
        a.load32(8, zero.address)
        a.call(thunk('NtWaitForMultipleObjectsEx'))
        epilog(a)
    t.s.call(t.s.routine('set and poll', emit), t.events[0], t.handles,
             name='set and poll')
    t.finish()


def build(corpus):
    for name, events in (('single wait', SINGLE), ('wait any', ANY)):
        repeated(corpus, name, events, 'NtSetEvent', 'NtSetEvent')
        repeated(corpus, name, events, 'NtPulseEvent', 'NtSetEvent')
        repeated(corpus, name, events, 'NtSetEvent', 'NtClearEvent')
        setter_polls(corpus, name, events)

        t = Test(corpus, f'{name}, set before the timeout')
        t.worker('worker', events, wait_ms=SHORT_WAIT_MS)
        t.s.call(sequence(t.s, 'set, clear and spin', 'NtSetEvent',
                          'NtClearEvent', spin=SPIN_TICKS),
                 t.events[0], t.events[0], name='set, clear and spin')
        t.finish()

        t = Test(corpus, f'{name}, set before a suspend')
        thread = t.worker('worker', events)
        t.s.call(sequence(t.s, 'set, clear and suspend', 'NtSetEvent',
                          'NtClearEvent', 'NtSuspendThread'),
                 t.events[0], t.events[0], thread,
                 name='set, clear and suspend')
        t.s.call('NtResumeThread', thread, 0, name='resume', void=True)
        t.finish()

    # The second event is set first, so it is what ends the first wait.
    t = Test(corpus, 'wait any, both events set')
    t.worker('worker', ANY, waits=3)
    t.s.call(sequence(t.s, 'set both', 'NtSetEvent', 'NtSetEvent'),
             t.events[1], t.events[0], name='set event 1 then event 0')
    t.finish()

    for signal in ('NtSetEvent', 'NtPulseEvent'):
        t = Test(corpus, f'wait any, notification {signal} then a set',
                 (NOTIFICATION, SYNCHRONIZATION))
        t.worker('worker', ANY)
        t.s.call(sequence(t.s, 'signal both', signal, 'NtSetEvent'),
                 t.events[0], t.events[1], name='signal both')
        t.settle('after the signals')
        t.query(1)
        t.finish()

    for signal in ('NtSetEvent', 'NtPulseEvent'):
        for first, second in ((SECOND, ANY), (ANY, SECOND),
                              (SECOND, SECOND)):
            names = [('any' if events == ANY else 'single') + f' {i}'
                     for i, events in enumerate((first, second))]
            t = Test(corpus, f'{names[0]} blocks before {names[1]}, {signal}')
            t.worker(names[0], first)
            t.worker(names[1], second)
            for count in ('once', 'twice'):
                t.s.call(signal, t.events[1], 0, name=f'signal {count}')
                t.settle(f'signaled {count}')
            t.query(1)
            t.finish()
