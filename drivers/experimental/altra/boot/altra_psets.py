# SPDX-License-Identifier: MIT
"""Room for 128 CPUs in the kernel of macOS 27.2.1 (26B131), with a second processor set for those from 64 on.

The scheduler keeps CPUs in 64-bit words and makes a CPU's bit with a shift by its number, so CPU n + 64 gets the bit of CPU n. The words
belong to a processor set, and the kernel is built with one. It gets a second one here, so that two CPUs with the same bit are never in
the same word, and the code that turns a set's bit back into a CPU's number adds 64 for it. Above 126
CPUs the kernel also needs altra_tickets.py.

CPUs must stay on: the words for the CPUs that are online and recommended are for both sets, so there CPUs n and n + 64 share a bit.
"""
from __future__ import annotations

import struct
import zlib

from altra_boot_data import KERNEL_BASE_VA
from altra_cpus import (ARRAYS, CDE, KIND, LIMITS, MCS, NUMBERS, POOL, POOL_BYTES, PROC, TOPO, WINDOWS, ZBG, adrp, low, move_arrays,
                        replace, word)
from altra_kernel import PatchError

CPUS = 128  # entries in each array
TICKET_CPUS = 126  # above that with altra_tickets.py; the kernel's own ticket locks end at 127
SET_CPUS = 64

# The kernel's message buffer (smsg_bufc, 128 KiB, zero in the image). Its size field is halved; the rest is ours.
MSGBUF = 0xFFFFFE000AB86FF8  # struct msgbuf: magic, size, ...
MSGBUF_HEAD = (0x63061, 0x20000)
MSG_DATA = 0xFFFFFE000AC0942C
MSG_FREE = MSG_DATA + 0x10000
MSG_END = MSG_DATA + 0x20000

PSET_SIZE = 0x3D00
PSETS_OLD = 0xFFFFFE000ABB2600  # pset_array_actual[1]
PSET_ARRAY_OLD = 0xFFFFFE000789C368  # pset_array[1]; another variable follows it
BOOT_NODE = 0xFFFFFE000ABB2018  # pset_nodes[0]
NUM_PSETS = 0xFFFFFE000789EBE4  # sched_num_psets, 0xff in the image until processor_bootstrap stores 1
# VA of each ADRP that names an array; the next instruction adds or uses the low 12 bits.
PSETS_SITES = (0xFFFFFE0009F51EE8, 0xFFFFFE0009F5AAAC, 0xFFFFFE0009F5EA10, 0xFFFFFE0009F6072C, 0xFFFFFE0009F73E04)
PSET_ARRAY_SITES = (0xFFFFFE0009F51FA0, 0xFFFFFE0009F5AC24, 0xFFFFFE0009F5C73C, 0xFFFFFE0009F5EC18, 0xFFFFFE0009F624A0,
                    0xFFFFFE0009F6262C, 0xFFFFFE0009F627FC, 0xFFFFFE0009F629C4)

NOP = 0xD503201F
# New instructions of altra_cpus.LIMITS and WINDOWS that are different for 128 entries
WIDER = {
    0xFFFFFE0009ED041C: 0x91200023,  # reset handler: add x3, x1, #128 * 16
    0xFFFFFE000A847D80: 0x52801001,  # register_and_init_prng: mov w1, #128
}
# 3 windows for each of 128 CPUs take 6 MiB: (index << 21) | (cpu << 14) from 0xfffffecfff600000. The 3 MiB they had stay
# with the early boot mappings that share them. The kernel's page table for the last 32 MiB holds both.
WIDER_WINDOWS = {
    0xFFFFFE000A08F528: 0x91480294,  # pmap_map_cpu_windows_copy_internal, next window: add x20, x20, #0x200000
    0xFFFFFE000A08F718: 0x2A135508,  # pmap_unmap_cpu_windows_copy_internal: orr w8, w8, w19, lsl #21
    0xFFFFFE000A0A3050: 0x530B2808,  # bcopy_phys_internal: lsl w8, w0, #21
    0xFFFFFE000A0A30B4: 0x530B2B48,  # lsl w8, w26, #21
    0xFFFFFE000A0A3358: 0x530B2AA8,  # bzero_phys_internal: lsl w8, w21, #21
    0xFFFFFE000A0A3840: 0x530B2809,  # ml_phys_read_data: lsl w9, w0, #21
    0xFFFFFE000A0A3CE4: 0x530B2809,  # ml_phys_write_data: lsl w9, w0, #21
}
PATCHES = (
    # The windows' base: mov x9, #0xffd00000 -> #0xff600000
    (0xFFFFFE000A082D4C, 0xD2BFFA09, 0xD2BFEC09),  # pmap_enter_options_internal, which refuses to map over them
    (0xFFFFFE000A08F304, 0xD2BFFA09, 0xD2BFEC09),
    (0xFFFFFE000A08F71C, 0xD2BFFA09, 0xD2BFEC09),
    (0xFFFFFE000A0A3058, 0xD2BFFA09, 0xD2BFEC09),
    (0xFFFFFE000A0A30BC, 0xD2BFFA09, 0xD2BFEC09),
    (0xFFFFFE000A0A3360, 0xD2BFFA09, 0xD2BFEC09),
    (0xFFFFFE000A0A384C, 0xD2BFFA09, 0xD2BFEC09),
    (0xFFFFFE000A0A3CF0, 0xD2BFFA09, 0xD2BFEC09),
    (0xFFFFFE000A082D64, 0xB26CAFEA, 0xB26AA7EA),  # and their end there: mov x10, #-0x100000 -> #-0x400000
    # kmem_init keeps the kernel map out of the region: start 7 MiB lower, same end
    (0xFFFFFE000A843F5C, 0xAA1303E1, 0xD15C0261),  # mov x1, x19 -> sub x1, x19, #0x700000
    (0xFFFFFE000A843F60, 0x52A00608, 0x52A01408),  # mov w8, #0x300000 -> #0xa00000, ORed into the start
    # ml_parse_cpu_topology takes a CPU for each bit of a one-word mask (cpumask=, all ones by default) and shifts it
    # right, so it stopped at 64. Shift in copies of the top bit.
    (0xFFFFFE000A0AA09C, 0xD341FED4, 0x9341FED4),  # lsr x20, x22, #1 -> asr
    # ledger_tab_settle waits for the CPUs in a one-word bitmap; wait for each CPU's entry instead
    (0xFFFFFE0009F3BC28, 0xDAC012C8, 0x5100070B),  # clz x8, x22 -> sub w11, w24, #1
    (0xFFFFFE0009F3BC2C, 0x5200150B, NOP),
    (0xFFFFFE0009F3BC70, 0x5100056C, 0x5100056B),  # sub w12, w11, #1 -> sub w11, w11, #1
    (0xFFFFFE0009F3BC74, 0x9ACB212D, 0x17FFFFF6),  # b to the loop's head
    # pmap_tte_remove waits for pmap_disconnect on every CPU, also through one word: for (cpu = max; cpu >= 0; --cpu)
    (0xFFFFFE000A08A038, 0x92800000, 0x8B285229),  # add x9, x17, w8, uxtw #4: the CPU's CpuDataEntries entry
    (0xFFFFFE000A08A03C, 0x52800021, 0xF940052A),  # ldr x10, [x9, #8]
    (0xFFFFFE000A08A040, 0xAA0A03F0, 0xB40000EA),  # cbz x10, next
    (0xFFFFFE000A08A044, 0x710301BF, 0x910A414A),  # add x10, x10, #0x290: inflight_disconnect
    (0xFFFFFE000A08A048, 0x54000100, 0x085F7D4B),  # ldxrb w11, [x10]
    (0xFFFFFE000A08A04C, 0xAA0C03F0, 0x3600006B),  # tbz w11, #0, clear
    (0xFFFFFE000A08A050, 0xB5000189, 0xD503205F),  # wfe
    (0xFFFFFE000A08A054, 0x71000610, 0x17FFFFFD),  # b to the ldxrb
    (0xFFFFFE000A08A058, 0x54FFFFC1, 0xD5033F5F),  # clear: clrex
    (0xFFFFFE000A08A05C, 0xAA0E03F0, 0xD1004129),  # next: sub x9, x9, #16
    (0xFFFFFE000A08A060, 0x7103011F, 0x71000508),  # subs w8, w8, #1
    (0xFFFFFE000A08A064, 0x540009A3, 0x54FFFEC5),  # b.pl to the ldr
    (0xFFFFFE000A08A068, 0x11001210, 0x1400004C),  # b past the old loop
    # Ticket locks that ask the hypervisor to wait keep one global mask. Our stub offers no such call; never try.
    (0xFFFFFE000A849298, 0x39052100, 0x3905211F),  # has_lock_pv = w0 -> 0
    # thread_select, with two sets, would try to steal a thread. Clutch's stub returns with the set still locked and
    # thread_select locks it again. Take the path of a single set.
    (0xFFFFFE0009F5C65C, 0x54000E20, 0x14000071),  # b.eq -> b
    (0xFFFFFE0009F51EE4, 0x392F9109, NOP),  # processor_bootstrap: sched_num_psets = 1; the image holds 2
)

# Our code goes into the last page of FairPlayIOKit's code before our kexts. Nothing there runs: core/kernel/malum_xlate.py
# makes the driver's start return at once.
CODE = 0xFFFFFE0008CFF000
CODE_SIZE = 0x1000
CODE_CRC = 0x548CEC17
SCHED_CLUTCH_PSET_INIT = 0xFFFFFE0009F58F48
MACHINE_SIGNAL_IDLE = 0xFFFFFE000A0A9CA4

# Places that load processor_array[bit]. First those that keep the array's address in a register: the add of its low 12
# bits, that register, and one that holds the set.
BASE_SITES = (
    (0xFFFFFE0009F60520, 0x9118A294, 20, 0),  # choose_processor, first set
    (0xFFFFFE0009F65A90, 0x9118A16B, 11, 0),  # sched_rt_choose_processor
    (0xFFFFFE0009F65AF0, 0x9118A16B, 11, 0),
    (0xFFFFFE0009F65B70, 0x9118A129, 9, 20),
    (0xFFFFFE0009F65C2C, 0x9118A18C, 12, 8),  # pset_choose_furthest_deadline_processor_for_realtime_thread
    (0xFFFFFE0009F66290, 0x9118A1CE, 14, 0),  # rt_choose_next_processor_for_followup_IPI
    (0xFFFFFE0009F662F0, 0x9118A1CE, 14, 0),
    (0xFFFFFE0009F66360, 0x9118A16B, 11, 0),
    (0xFFFFFE0009F5DD88, 0x9118A2F7, 23, 20),  # thread_dispatch
)
# Then sched_update_recommended_cores_locked: a load of [x26, bit, lsl #3], its result, the bit, the set's register.
LOAD_SITES = (
    (0xFFFFFE0009F5EA84, 0xF87B7B5A, 26, 27, 25),
    (0xFFFFFE0009F5EB58, 0xF8737B48, 8, 19, None),  # the set's register is reused; its number is at [sp, #0x38]
    (0xFFFFFE0009F5EC7C, 0xF8757B57, 23, 21, 27),
)
CHOOSE_NEXT_PSET = (0xFFFFFE0009F6057C, 0xF9402728)  # choose_processor, each later set: ldr x8, [x25, #0x48]
DEADLINE_RECOMMENDED = (0xFFFFFE0009F65CB4, 0xF9403908)  # ldr x8, [x8, #0x70], which overwrites the set
DEADLINE_ARRAY = (0xFFFFFE0009F65CD4, 0x9118A14A)
SIGNAL_IDLE = (0xFFFFFE0009F5ED90, 0xF8747B40)  # ldr x0, [x26, x20, lsl #3] and a call, for each bit of a global mask
SCHED_INIT = (0xFFFFFE000A83EA28, 0x97DC6948)  # bl sched_clutch_pset_init for the boot set
PICK_PSET = (0xFFFFFE000A8497FC, 0xF942AF42)  # ml_bootstrap_processors: ldr x2, [x26, #0x558], the boot set


def _imm(value: int, bits: int, scale: int = 0) -> int:
    if value & ((1 << scale) - 1) or not -(1 << (bits - 1)) <= value >> scale < 1 << (bits - 1):
        raise PatchError(f"{value:#x} does not fit in {bits} signed bits")
    return (value >> scale) & ((1 << bits) - 1)


def branch(at: int, to: int, link: bool = False) -> int:
    return (0x94000000 if link else 0x14000000) | _imm(to - at, 26, 2)


def add_imm(rd: int, rn: int, imm: int) -> int:
    if not 0 <= imm < 0x1000:
        raise PatchError("add immediate")
    return 0x91000000 | imm << 10 | rn << 5 | rd


def add_lsl(rd: int, rn: int, rm: int, shift: int) -> int:
    return 0x8B000000 | rm << 16 | shift << 10 | rn << 5 | rd


def ldrb(rt: int, rn: int) -> int:
    return 0x39400000 | rn << 5 | rt


def ldr_index(rt: int, rn: int, rm: int) -> int:
    return 0xF8607800 | rm << 16 | rn << 5 | rt


def store(rt: int, rn: int, off: int, scale: int = 3) -> int:
    """str of 1 << scale bytes at an unsigned offset"""
    if off & ((1 << scale) - 1) or not 0 <= off >> scale < 0x1000:
        raise PatchError("store offset")
    return scale << 30 | 0x39000000 | (off >> scale) << 10 | rn << 5 | rt


class Code:
    """Instructions added one after another from CODE."""

    def __init__(self) -> None:
        self.words: list[int] = []

    @property
    def here(self) -> int:
        return CODE + 4 * len(self.words)

    def add(self, *words: int) -> None:
        self.words += words

    def address(self, rd: int, va: int) -> None:
        """adrp + add"""
        pages = _imm((va & ~0xFFF) - (self.here & ~0xFFF), 21, 12)
        self.add(0x90000000 | (pages & 3) << 29 | (pages >> 2) << 5 | rd, add_imm(rd, rd, va & 0xFFF))

    def jump(self, to: int, link: bool = False) -> None:
        self.add(branch(self.here, to, link))


def places() -> dict[str, int]:
    """The new address of each array and of the two sets"""
    out: dict[str, int] = {}
    sizes = {name: (size * CPUS, alignment) for name, (_, size, alignment) in ARRAYS.items()}
    sizes |= {"pset_array": (16, 16), "psets": (2 * PSET_SIZE, 0x100)}
    for at, end, names in ((POOL + POOL_BYTES // 2, POOL + POOL_BYTES, (MCS, ZBG, CDE, PROC, KIND, "pset_array")),
                           (MSG_FREE, MSG_END, ("psets", TOPO))):
        for name in names:
            size, alignment = sizes[name]
            out[name] = at = -(-at // alignment) * alignment
            at += size
        if at > end:
            raise PatchError("the arrays don't fit")
    return out


def second_pset(code: Code, new: dict[str, int]) -> int:
    """Emit the set-up of set 1, called in place of sched_clutch_pset_init(boot set). Returns its address.

    It repeats what processor_bootstrap and sched_init do to set 0, for fields that are not zero, and links the set in.
    """
    start, pset0, pset1 = code.here, new["psets"], new["psets"] + PSET_SIZE
    x0, x9, x10, x11, x12, x13, x14 = 0, 9, 10, 11, 12, 13, 14
    code.add(0xA9BF7BFD, 0x910003FD)  # stp x29, x30, [sp, #-16]!; mov x29, sp
    code.jump(SCHED_CLUTCH_PSET_INIT, link=True)
    code.address(x0, pset1)
    code.jump(SCHED_CLUTCH_PSET_INIT, link=True)
    code.address(x9, pset0)
    code.address(x10, pset1)
    code.add(0x52800020 | x11,  # mov w11, #1
             0x92800000 | x12,  # mov x12, #-1
             0xD3607D8D,  # lsl x13, x12, #32: a priority queue's empty tag
             store(x11, x10, 0, 0),  # pset_id
             store(x11, x10, 0x7DE, 0),  # pset_clutch_root.scr_pset_id, which sched_clutch_pset_init sets to 0
             store(x12, x10, 0x14, 2),  # last_chosen
             add_imm(x14, x10, 0xCB8), 0x9140 << 16 | 3 << 10 | x14 << 5 | x14,  # + 0x3000
             store(x12, x14, 0, 2),  # cpu_preferred_last_chosen
             0xA9400000 | 0x80 // 8 << 15 | 16 << 10 | x9 << 5 | 15,  # ldp x15, x16, [x9, #0x80]: the idle lock
             0xA9000000 | 0x80 // 8 << 15 | 16 << 10 | x10 << 5 | 15)  # stp x15, x16, [x10, #0x80]
    # rt_runq: 31 empty queues, then the counters
    code.add(add_imm(x14, x10, 0x3E0), 0x528003E0 | 15)  # mov w15, #31
    code.add(0xA9000000 | x14 << 10 | x14 << 5 | x14,  # stp x14, x14, [x14]
             0xA9000000 | 2 << 15 | x13 << 10 | x14 << 5 | x12,  # stp x12, x13, [x14, #16]
             add_imm(x14, x14, 0x20), 0x710005EF)  # subs w15, w15, #1
    code.add(0x54000001 | _imm(-16, 19, 2) << 5,  # b.ne to the stp
             store(x12, x10, 0x3C0), store(x13, x10, 0x3C8), store(x12, x10, 0x3D0, 2), store(x12, x10, 0x7D0))
    code.address(x14, BOOT_NODE)
    code.add(store(x14, x10, 0x3C98),  # pset1->node
             store(x10, x9, 0x3C90),  # pset0->pset_list = pset1
             0xF9400C00 | x14 << 5 | 15, 0xB27F01EF, store(15, x14, 0x18))  # node->pset_map |= 2
    code.address(x14, new["pset_array"])
    code.add(store(x10, x14, 8), 0xA8C17BFD, 0xD65F03C0)  # pset_array[1]; ldp x29, x30, [sp], #16; ret
    return start


def make_room(kernel: bytes) -> bytes:
    """The kernel with room for 128 CPUs, those from 64 on in the second set"""
    if len(kernel) < POOL + POOL_BYTES - KERNEL_BASE_VA:
        raise PatchError("the kernel is cut off")
    out, new = bytearray(kernel), places()
    empty = {"the place of the sets": (new["psets"], 2 * PSET_SIZE), "the place of pset_array": (new["pset_array"], 16),
             "the set": (PSETS_OLD, PSET_SIZE), "pset_array": (PSET_ARRAY_OLD, 8), "the message buffer": (MSG_DATA, MSG_END - MSG_DATA)}
    for name, (va, size) in empty.items():
        if any(out[va - KERNEL_BASE_VA:va - KERNEL_BASE_VA + size]):
            raise PatchError(f"{name} at {va:#x} is not empty")
    if struct.unpack_from("<2I", out, MSGBUF - KERNEL_BASE_VA) != MSGBUF_HEAD or out[NUM_PSETS - KERNEL_BASE_VA] != 0xFF:
        raise PatchError("msgbuf or sched_num_psets is not as expected")
    if zlib.crc32(out[CODE - KERNEL_BASE_VA:CODE - KERNEL_BASE_VA + CODE_SIZE]) != CODE_CRC:
        raise PatchError("the page for our code is not as expected")

    move_arrays(out, new, CPUS)
    for sites, old, moved in ((PSETS_SITES, PSETS_OLD, new["psets"]), (PSET_ARRAY_SITES, PSET_ARRAY_OLD, new["pset_array"])):
        for va in sites:
            adrp(out, va, old, moved)
            low(out, va + 4, old, moved)
    struct.pack_into("<I", out, MSGBUF + 4 - KERNEL_BASE_VA, MSG_FREE - MSG_DATA)
    out[NUM_PSETS - KERNEL_BASE_VA] = 2
    wider = WIDER | WIDER_WINDOWS
    replace(out, tuple((va, old, wider.get(va, now)) for va, old, now in LIMITS + WINDOWS) + PATCHES + NUMBERS)
    code = _detours(out, new)
    if 4 * len(code.words) > CODE_SIZE:
        raise PatchError("our code doesn't fit")
    struct.pack_into(f"<{len(code.words)}I", out, CODE - KERNEL_BASE_VA, *code.words)
    return bytes(out)


def _detours(out: bytearray, new: dict[str, int]) -> Code:
    """Send each place that turns a bit into a CPU through code of ours, which adds 64 for each set. x16 and x17 are free at all of them."""
    code, x16, x17 = Code(), 16, 17

    def detour(va: int, old: int) -> None:
        replace(out, ((va, old, branch(va, code.here)),))

    def moved_add(va: int, old: int) -> int:
        """The add at va, whose low 12 bits move_arrays has changed"""
        now = word(out, va)
        if (now ^ old) & ~(0xFFF << 10) or (old >> 10) & 0xFFF != ARRAYS[PROC][0] & 0xFFF:
            raise PatchError(f"unexpected instruction at {va:#x}")
        return now

    for va, old, base, pset in BASE_SITES:
        now = moved_add(va, old)
        detour(va, now)
        code.add(now, ldrb(x16, pset), add_lsl(base, base, x16, 9))
        code.jump(va + 4)
    for va, old, result, bit, pset in LOAD_SITES:
        detour(va, old)
        code.add(ldrb(x16, pset) if pset is not None else 0xF9401FF0,  # ldr x16, [sp, #0x38]
                 add_lsl(x16, bit, x16, 6), ldr_index(result, 26, x16))
        code.jump(va + 4)

    va, old = CHOOSE_NEXT_PSET
    detour(va, old)
    code.address(20, new[PROC])
    code.add(ldrb(x16, 25), add_lsl(20, 20, x16, 9), old)
    code.jump(va + 4)

    va, old = DEADLINE_RECOMMENDED
    detour(va, old)
    code.add(ldrb(x17, 8), old)
    code.jump(va + 4)
    va, old = DEADLINE_ARRAY
    now = moved_add(va, old)
    detour(va, now)
    code.add(now, add_lsl(10, 10, x17, 9))
    code.jump(va + 4)

    # The word is for both sets: signal the two CPUs of the bit, if they exist. A signal to a busy CPU does nothing.
    va, old = SIGNAL_IDLE
    detour(va, old)
    for first in (True, False):
        code.add(*(() if first else (add_imm(x16, 26, 8 * SET_CPUS),)), ldr_index(0, 26 if first else x16, 20), 0xB4000040)
        code.jump(MACHINE_SIGNAL_IDLE, link=True)  # the cbz x0, +8 skips it
    code.jump(va + 8)

    va, old = PICK_PSET
    detour(va, old)
    code.add(old, 0x7100001F | SET_CPUS << 10 | 19 << 5, 0x54000003 | 3 << 5)  # cmp w19, #64; b.lo past the address
    code.address(2, new["psets"] + PSET_SIZE)
    code.jump(va + 4)

    va, old = SCHED_INIT
    replace(out, ((va, old, branch(va, second_pset(code, new), link=True)),))
    return code
