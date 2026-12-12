"""Volatile register corpus: what file I/O and small exports leave in the
registers a call doesn't keep.

A routine calls the export with r0 seeded with a pattern and every argument
register the export doesn't take holding one of its own, then logs registers as
the export left them, each as a doubleword.

NtReadFile and NtWriteFile on a synchronous file under game:\\krnlgen log r0,
r4 and r5 and whether the low word of r6 is nonzero, at the current position
with no APC context, at the next position, with an APC context and at an
explicit offset. Exports that take no arguments log r0 and r4-r10.
"""

import importlib.util
import os
import struct

# This corpus's io.py would shadow the standard library's, so it's loaded by
# path.
_spec = importlib.util.spec_from_file_location(
    'xamgen_io', os.path.join(os.path.dirname(os.path.abspath(__file__)),
                              'io.py'))
fileio = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(fileio)

FILE = fileio.ROOT + '\\volatile'
FILE_SIZE = 0x400
CHUNK = 0x100
R0_SEED = 0x0E0E0E0E
APC_CONTEXT = 0x7E57C0DE
SMALL_EXPORTS = ('KeQueryPerformanceFrequency', 'KeGetCurrentProcessType')


def pattern(register):
    """The pattern a register gets when the export doesn't take it."""
    return 0x5E5E0000 | register


def logged(s, export, registers, nonzero=()):
    """A routine calling `export` that logs `registers`, then a 1 or 0 for
    whether the low word of each of `nonzero` is nonzero, and the log."""
    log = s.alloc(8 * (len(registers) + len(nonzero)), f'{export} registers')

    def emit(a, r, thunk):
        a.label(r.entry)
        a.mflr(12)
        a.stw(12, -8, 1)
        a.std(31, -0x10, 1)
        a.std(30, -0x18, 1)
        a.stwu(1, -0x80, 1)
        a.load32(31, log.address)
        a.load32(0, R0_SEED)
        a.call(thunk(export))
        a.mr(30, 3)
        offset = 0
        for register in registers:
            a.std(register, offset, 31)
            offset += 8
        for register in nonzero:
            zero = r.label(f'r{register} zero')
            a.li(0, 0)
            a.cmplwi(register, 0)
            a.beq(zero)
            a.li(0, 1)
            a.label(zero)
            a.std(0, offset, 31)
            offset += 8
        a.sync()
        a.mr(3, 30)
        a.addi(1, 1, 0x80)
        a.lwz(12, -8, 1)
        a.mtlr(12)
        a.ld(30, -0x18, 1)
        a.ld(31, -0x10, 1)
        a.blr()
    return s.routine(f'{export} logged', emit), log


def logged_call(s, export, *args, name, registers, nonzero=(), capture=()):
    """Calls `export` with `args`, the argument registers past them holding
    their patterns, and captures its log."""
    routine, log = logged(s, export, registers, nonzero)
    padded = list(args) + [pattern(3 + i) for i in range(len(args), 8)]
    s.call(routine, *padded, name=name, capture=[log, *capture])


def transfer(s, export, handle, name, apc_context=0, offset=None):
    iosb = s.alloc(8, f'{name} iosb')
    data = s.alloc(CHUNK, f'{name} data', fill=0x5A)
    offset_pointer = 0
    if offset is not None:
        offset_pointer = s.alloc(8, f'{name} offset',
                                 struct.pack('>Q', offset))
    logged_call(s, export, handle, 0, 0, apc_context, iosb, data, CHUNK,
                offset_pointer, name=name, registers=(0, 4, 5), nonzero=(6,),
                capture=[iosb])


def open_file(s, access):
    return fileio.create(s, FILE, access | fileio.SYNCHRONIZE, 0,
                         fileio.FILE_OPEN,
                         fileio.FILE_NON_DIRECTORY_FILE |
                         fileio.FILE_SYNCHRONOUS_IO_NONALERT)


def build(corpus):
    # Whether these exist from an earlier run shows only in what's not
    # captured.
    s = corpus.scenario('setup')
    handle = fileio.create(s, fileio.ROOT,
                           fileio.GENERIC_READ | fileio.SYNCHRONIZE,
                           fileio.FILE_ATTRIBUTE_DIRECTORY,
                           fileio.FILE_OPEN_IF,
                           fileio.FILE_DIRECTORY_FILE |
                           fileio.FILE_SYNCHRONOUS_IO_NONALERT,
                           capture_status=False)
    s.call('NtClose', handle)
    handle = fileio.create(s, FILE, fileio.GENERIC_WRITE | fileio.SYNCHRONIZE,
                           fileio.FILE_ATTRIBUTE_NORMAL,
                           fileio.FILE_OVERWRITE_IF,
                           fileio.FILE_NON_DIRECTORY_FILE |
                           fileio.FILE_SYNCHRONOUS_IO_NONALERT,
                           capture_status=False)
    iosb = s.alloc(8, 'fill iosb')
    data = s.alloc(FILE_SIZE, 'fill data', bytes(range(256)) * 4)
    offset = s.alloc(8, 'fill offset', fill=0)
    s.call('NtWriteFile', handle, 0, 0, 0, iosb, data, FILE_SIZE, offset,
           capture=[iosb])
    s.call('NtClose', handle)

    s = corpus.scenario('NtReadFile')
    handle = open_file(s, fileio.GENERIC_READ)
    transfer(s, 'NtReadFile', handle, 'read at position')
    transfer(s, 'NtReadFile', handle, 'read at next position')
    transfer(s, 'NtReadFile', handle, 'read with APC context',
             apc_context=APC_CONTEXT)
    transfer(s, 'NtReadFile', handle, 'read at offset', offset=CHUNK)
    s.call('NtClose', handle)

    s = corpus.scenario('NtWriteFile')
    handle = open_file(s, fileio.GENERIC_WRITE)
    transfer(s, 'NtWriteFile', handle, 'write at position')
    transfer(s, 'NtWriteFile', handle, 'write at offset', offset=CHUNK)
    s.call('NtClose', handle)

    s = corpus.scenario('small exports')
    for export in SMALL_EXPORTS:
        logged_call(s, export, name=export, registers=(0, *range(4, 11)))
