"""Run the linked standby-recovery wrappers through the SDK's real newlib.

Executes __wrap__read_r/_lseek_r/pread/_fstat_r from the built loader under
Unicorn. The SDK's own _read_r, _lseek_r, pread and _fstat_r run unchanged
against newlib's real descriptor table; only kernel imports are mocked, and
any other import call fails the check. This verifies the descriptor layout
fd_resume.c assumes against the libc actually linked. No device or game data.
"""
from pathlib import Path
import argparse, struct
from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm_const import *

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--loader-elf', type=Path, required=True)
a = p.parse_args()

u = Uc(UC_ARCH_ARM, UC_MODE_ARM)
u.mem_map(0x81000000, 0x800000)
u.mem_map(0x83000000, 0x40000)
u.reg_write(UC_ARM_REG_C1_C0_2, 0xf00000); u.reg_write(UC_ARM_REG_FPEXC, 0x40000000)   # NEON memset
stubs = []
with a.loader_elf.open('rb') as f:
    elf = ELFFile(f)
    for seg in elf.iter_segments():
        if seg['p_type'] == 'PT_LOAD':
            assert seg['p_vaddr'] + seg['p_memsz'] <= 0x81800000
            u.mem_write(seg['p_vaddr'], seg.data())
    for sec in elf.iter_sections():
        if sec.name.startswith('.vitalink.fstubs'):
            stubs.append((sec['sh_addr'], sec['sh_addr'] + sec['sh_size']))
    table = elf.get_section_by_name('.symtab')
    syms = {s.name: s['st_value'] for s in table.iter_symbols()}
    sizes = {s.name: s['st_size'] for s in table.iter_symbols()}

# newlib/libc/sys/vita: DescriptorTranslation *__vita_fdmap[256] over a pool of
# 256 twenty-byte entries {sce_uid, type(u8), ref_count, filename, flags}.
assert sizes['__vita_fdmap'] == 256 * 4 and sizes['__vita_fdmap_pool'] == 256 * 20
assert sizes['_newlib_fd_mutex'] == 0x20
FDMAP, POOL = syms['__vita_fdmap'], syms['__vita_fdmap_pool']

SP, STOP = 0x83030000, 0x8303f000
REENT, TLS, BUF, PATH, STAT, SCRATCH = 0x83000000, 0x83000800, 0x83001000, 0x83002000, 0x83002800, 0x83003000
u.mem_write(TLS, struct.pack('<I', REENT))   # newlib's per-thread reent pointer
u.mem_write(PATH, b'ux0:data/pvz2/main.obb\0')

FILE_SIZE = 1 << 20
def byte_at(off): return (off * 7 + (off >> 8)) & 0xff
handles = {}          # uid -> {'pos': int, 'live': bool}
calls, lock_depth, fail_open = [], [0], [False]
next_uid = [0x40010001]
def open_handle():
    uid = next_uid[0]; next_uid[0] += 2
    handles[uid] = {'pos': 0, 'live': True}
    return uid
def standby():
    for h in handles.values(): h['live'] = False
SCE_EBADF = 0x80010009

def word(at): return struct.unpack('<I', u.mem_read(at, 4))[0]
def sword(v): return v - (1 << 32) if v & 0x80000000 else v
def stack_words(n): return struct.unpack('<%dI' % n, u.mem_read(u.reg_read(UC_ARM_REG_SP), 4 * n))

def import_call(name, r):
    if not name.startswith('sceClib'): calls.append((name, r[:4]))
    if name == 'sceKernelLockLwMutex':
        assert r[0] == syms['_newlib_fd_mutex'] and r[1] == 1
        lock_depth[0] += 1; return 0
    if name == 'sceKernelUnlockLwMutex':
        assert r[0] == syms['_newlib_fd_mutex'] and r[1] == 1 and lock_depth[0] > 0
        lock_depth[0] -= 1; return 0
    if name == 'sceKernelGetTLSAddr': return TLS
    if name == 'sceIoOpen':
        if fail_open[0]: return 0x80010002   # card removed / file gone
        path = bytes(u.mem_read(r[0], 64)).split(b'\0')[0]
        assert path == b'ux0:data/pvz2/main.obb' and r[1] == 1, (path, r[1])   # SCE_O_RDONLY
        assert lock_depth[0] == 0, 'storage calls must run outside newlib lock'
        return open_handle()
    if name == 'sceIoClose':
        assert r[0] in handles; del handles[r[0]]; return 0
    h = handles.get(r[0])
    if name == 'sceIoLseek32':
        if not h or not h['live']: return SCE_EBADF
        base = {0: 0, 1: h['pos'], 2: FILE_SIZE}[r[2]]
        if base + sword(r[1]) < 0: return 0x80010016   # SCE_ERROR_ERRNO_EINVAL
        h['pos'] = base + sword(r[1]); return h['pos']
    if name == 'sceIoRead':
        if not h or not h['live']: return SCE_EBADF
        n = min(r[2], FILE_SIZE - h['pos'])
        u.mem_write(r[1], bytes(byte_at(h['pos'] + i) for i in range(n)))
        h['pos'] += n; return n
    if name == 'sceIoPread':
        if not h or not h['live']: return SCE_EBADF
        lo, hi = stack_words(2); off = lo | hi << 32
        u.mem_write(r[1], bytes(byte_at(off + i) for i in range(r[2])))
        return r[2]
    if name == 'sceIoGetstatByFd':
        if not h or not h['live']: return SCE_EBADF
        u.mem_write(r[1], b'\0' * 0x58); return 0
    if name == 'sceRtcGetTime_t': return 0
    if name in ('sceClibMemcpy', 'sceClibMemmove'):
        u.mem_write(r[0], bytes(u.mem_read(r[1], r[2]))); return r[0]
    if name == 'sceClibMemset':
        u.mem_write(r[0], bytes([r[1] & 0xff]) * r[2]); return r[0]
    raise AssertionError('unexpected import ' + name)

names = ['sceKernelLockLwMutex', 'sceKernelUnlockLwMutex', 'sceKernelGetTLSAddr', 'sceIoOpen',
         'sceIoClose', 'sceIoLseek32', 'sceIoRead', 'sceIoPread', 'sceIoGetstatByFd', 'sceRtcGetTime_t',
         'sceClibMemcpy', 'sceClibMemmove', 'sceClibMemset']
hooks = {syms[n] & ~1: n for n in names}
port = {syms[n] & ~1: n for n in ['pvz2_stall_native_wait', 'pvz2_stall_native_done', 'telemetry_log']}
def hook(uc, at, size, ctx):
    name = hooks.get(at) or port.get(at)
    if name is None:
        assert not any(lo <= at < hi for lo, hi in stubs), 'unmocked import at 0x%x from 0x%x' % (at, uc.reg_read(UC_ARM_REG_LR))
        return
    r = [uc.reg_read(x) for x in [UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3]]
    if name == 'telemetry_log':
        calls.append((name, r)); ret = 0
    elif name.startswith('pvz2_stall'): ret = 0
    else: ret = import_call(name, r)
    uc.reg_write(UC_ARM_REG_R0, ret & 0xffffffff)
    uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_LR))
u.hook_add(UC_HOOK_CODE, hook)

def call(name, args, stack=b''):
    calls.clear()
    u.reg_write(UC_ARM_REG_SP, SP); u.reg_write(UC_ARM_REG_LR, STOP)
    for reg, value in zip([UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3], args):
        u.reg_write(reg, value & 0xffffffff)
    if stack: u.mem_write(SP, stack)
    u.emu_start(syms[name], STOP, count=200000)
    assert u.reg_read(UC_ARM_REG_PC) == STOP and lock_depth[0] == 0
    return sword(u.reg_read(UC_ARM_REG_R0))

def install(fd, slot, flags, uid):
    entry = POOL + slot * 20
    u.mem_write(entry, struct.pack('<iB3xiIi', uid, 0, 1, PATH, flags))
    u.mem_write(FDMAP + fd * 4, struct.pack('<I', entry))
    return entry
def errno(): return struct.unpack('<i', u.mem_read(REENT, 4))[0]
def opened(): return [c for c in calls if c[0] == 'sceIoOpen']

FD, SLOT = 5, 7
uid0 = open_handle()
entry = install(FD, SLOT, 0, uid0)   # O_RDONLY

# Normal reads never reopen; positions are tracked.
assert call('__wrap__read_r', [REENT, FD, BUF, 100]) == 100 and not opened()
assert bytes(u.mem_read(BUF, 100)) == bytes(byte_at(i) for i in range(100))
assert call('__wrap__lseek_r', [REENT, FD, 1000, 0]) == 1000 and not opened()

# A dead handle is replaced at the tracked position, inside newlib's table.
standby()
assert call('__wrap__read_r', [REENT, FD, BUF, 64]) == 64
assert len(opened()) == 1, calls
fresh = word(entry)
assert fresh != uid0 and fresh in handles and uid0 not in handles   # dead one closed
assert bytes(u.mem_read(BUF, 64)) == bytes(byte_at(1000 + i) for i in range(64))
assert any(c[0] == 'telemetry_log' for c in calls)

standby()   # ftell-style query
assert call('__wrap__lseek_r', [REENT, FD, 0, 1]) == 1064 and len(opened()) == 1
standby()   # positioned read: 64-bit offset reaches the kernel intact
assert call('__wrap_pread', [FD, BUF, 32, 0x9000]) == 32 and len(opened()) == 1
assert bytes(u.mem_read(BUF, 32)) == bytes(byte_at(0x9000 + i) for i in range(32))
assert call('__wrap__lseek_r', [REENT, FD, 0, 1]) == 1064 and not opened()
standby()
assert call('__wrap__fstat_r', [REENT, FD, STAT]) == 0 and len(opened()) == 1

# Argument errors do not reopen.
assert call('__wrap__lseek_r', [REENT, FD, -5, 0]) == -1 and errno() == 22 and not opened()
assert list(handles) == [word(entry)], (handles, hex(word(entry)))

# Writable descriptors are left failing (save_guard reports those).
uid_w = open_handle()
install(6, 8, 1, uid_w)              # O_WRONLY
standby()
assert call('__wrap__read_r', [REENT, 6, BUF, 8]) == -1 and errno() != 0 and not opened()
assert call('__wrap__lseek_r', [REENT, 6, 0, 1]) == -1 and not opened()

# A file that cannot be reopened fails as before, without leaking anything.
standby()
handles_before, current = set(handles), word(entry)
fail_open[0] = True
assert call('__wrap__read_r', [REENT, FD, BUF, 8]) == -1 and len(opened()) == 1
assert set(handles) == handles_before and word(entry) == current
fail_open[0] = False
assert call('__wrap__read_r', [REENT, FD, BUF, 8]) == 8 and len(opened()) == 1
assert bytes(u.mem_read(BUF, 8)) == bytes(byte_at(1064 + i) for i in range(8))
assert set(handles) == {word(entry), uid_w}   # every replaced handle closed
print('PASS: linked wrappers reopen dead read-only handles through the SDK newlib table')
