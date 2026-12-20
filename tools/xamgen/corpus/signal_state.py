"""Signal state corpus: what the handle functions see after the title stores
an object's signal state itself, the way code with an inlined KeResetEvent
does.

Each event function runs twice, once on a set event the title stored 0 in and
once on a cleared event it stored 1 in, so none of them relies on an earlier
one having read the store. A semaphore gets a count below and above the one it
had. The store returns the state it replaced, which shows what the kernel left
there.

A mutant is only waited on and released through its handle. Storing 1 in one
its thread owns makes the next wait link it into the thread's list of owned
mutants twice. Nothing here releases past a limit or without owning, since the
kernel raises an exception for those.
"""

NOTIFICATION = 0
SYNCHRONIZATION = 1
USER_MODE = 1
WAIT_ALL = 0
WAIT_ANY = 1
SIGNAL_STATE = 4


def store_state(s):
    """Stores r4 in the signal state of the object at r3 and returns the state
    it replaced."""
    def emit(a, r, thunk):
        a.label(r.entry)
        a.mr(5, 3)
        a.lwz(3, SIGNAL_STATE, 5)
        a.stw(4, SIGNAL_STATE, 5)
        a.blr()
    return s.routine('store signal state', emit)


def reference(s, handle):
    out = s.alloc(4, 'object out')
    obj = s.variable('object')
    s.call('ObReferenceObjectByHandle', handle, 0, out, name='reference',
           store=[(obj, out)])
    return obj


def close(s, obj, *handles):
    s.call('ObDereferenceObject', obj, name='dereference', void=True)
    for handle in handles:
        s.call('NtClose', handle, name='close')


def event_scenario(corpus, label, event_type):
    s = corpus.scenario(f'{label} event')
    # 16 bytes, since a store from an 8-byte range saves a doubleword.
    handles = s.alloc(16, 'handles')
    event = s.variable('event')
    other = s.variable('other')
    s.call('NtCreateEvent', handles, 0, event_type, 0, name='create',
           store=[(event, handles)])
    s.call('NtCreateEvent', handles + 4, 0, event_type, 0,
           name='create the other', store=[(other, handles + 4)])
    obj = reference(s, event)
    store = store_state(s)
    zero = s.alloc(8, 'zero timeout', fill=0)
    info = s.alloc(8, 'event info')
    previous = s.alloc(4, 'previous')

    def query(when):
        s.write(info, b'\xcd' * info.size)
        s.call('NtQueryEvent', event, info, name=f'query, {when}',
               capture=[info])

    def set_again(when):
        s.write(previous, b'\xcd' * previous.size)
        s.call('NtSetEvent', event, previous, name=f'set, {when}',
               capture=[previous])

    def poll(when):
        for name in ('poll', 'poll again'):
            s.call('NtWaitForSingleObjectEx', event, USER_MODE, 0, zero,
                   name=f'{name}, {when}')

    def poll_both(when, wait_type, name):
        s.call('NtSetEvent', other, 0, name='set the other')
        s.call('NtWaitForMultipleObjectsEx', 2, handles, wait_type, USER_MODE,
               0, zero, name=f'{name}, {when}')

    def poll_any(when):
        poll_both(when, WAIT_ANY, 'poll either')

    def poll_all(when):
        poll_both(when, WAIT_ALL, 'poll both')

    def signal_and_poll(when):
        s.call('NtSignalAndWaitForSingleObjectEx', other, event, USER_MODE, 0,
               zero, name=f'set the other and poll, {when}')

    for check in (query, set_again, poll, poll_any, poll_all,
                  signal_and_poll):
        s.call('NtSetEvent', event, 0, name='set')
        s.call(store, obj, 0, name='store 0')
        check('0 stored')
        s.call('NtClearEvent', event, name='clear')
        s.call(store, obj, 1, name='store 1')
        check('1 stored')
    close(s, obj, event, other)


def build(corpus):
    event_scenario(corpus, 'notification', NOTIFICATION)
    event_scenario(corpus, 'synchronization', SYNCHRONIZATION)

    s = corpus.scenario('semaphore')
    slot = s.alloc(4, 'semaphore handle')
    semaphore = s.variable('semaphore')
    s.call('NtCreateSemaphore', slot, 0, 2, 4, name='create',
           store=[(semaphore, slot)])
    obj = reference(s, semaphore)
    store = store_state(s)
    zero = s.alloc(8, 'zero timeout', fill=0)
    previous = s.alloc(4, 'previous')

    def poll(name):
        s.call('NtWaitForSingleObjectEx', semaphore, USER_MODE, 0, zero,
               name=name)

    s.call(store, obj, 0, name='store 0')
    poll('poll, 0 stored')
    s.call(store, obj, 1, name='store 1')
    poll('poll, 1 stored')
    poll('poll again, 1 stored')
    s.call(store, obj, 2, name='store 2')
    s.call('NtReleaseSemaphore', semaphore, 1, previous,
           name='release, 2 stored', capture=[previous])
    s.call(store, obj, 0, name='store 0 after the release')
    close(s, obj, semaphore)

    s = corpus.scenario('mutant')
    slot = s.alloc(4, 'mutant handle')
    mutant = s.variable('mutant')
    s.call('NtCreateMutant', slot, 0, 1, name='create owned',
           store=[(mutant, slot)])
    zero = s.alloc(8, 'zero timeout', fill=0)
    for name in ('acquire again', 'release inner', 'release outer', 'acquire',
                 'release'):
        if name.startswith('acquire'):
            s.call('NtWaitForSingleObjectEx', mutant, USER_MODE, 0, zero,
                   name=name)
        else:
            s.call('NtReleaseMutant', mutant, 0, name=name)
    s.call('NtClose', mutant, name='close')
