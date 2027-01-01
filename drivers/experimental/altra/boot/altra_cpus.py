# SPDX-License-Identifier: MIT
"""Room for 64 CPUs in the kernel of macOS 27.2.1 (26B131), which is built for 32.

Six of its arrays have one entry for each CPU. They move into the upper half of internal_call_storage, a pool of 768 thread calls, of
which the kernel then sets up only the lower half, and every instruction and pointer that names them is changed. 64 is the end of this:
the scheduler keeps a set of CPUs in one 64-bit word. altra_psets.py goes on from here. Everything is checked before it is changed.
"""
from __future__ import annotations

import struct

from altra_boot_data import KERNEL_BASE_VA
from altra_kernel import PatchError

STOCK_CPUS, CPUS = 32, 64
# Address, bytes for each CPU, alignment
ARRAYS = {
    "lck_mcs_array": (0xFFFFFE000ABB0000, 256, 0x1000),  # three places use its page without adding an offset
    "topology_cpu_array": (0xFFFFFE00079301C8, 136, 0x100),
    "zone_bool_gen": (0xFFFFFE000AC58350, 48, 0x100),
    "CpuDataEntries": (0xFFFFFE000ABE5A58, 16, 0x100),
    "processor_array": (0xFFFFFE0007931628, 8, 0x100),
    "kind_track_by_cpu": (0xFFFFFE000789C054, 4, 0x100),
}
POOL, POOL_BYTES = 0xFFFFFE000AC3E020, 0x18000  # internal_call_storage
TOPOLOGY_CPUS = 0xFFFFFE0007931340  # topology_info.cpus, a chained-fixup pointer to topology_cpu_array

MCS, TOPO, ZBG, CDE, PROC, KIND = ARRAYS
# An ADRP's offset in the image, the distance to the instruction that adds the low 12 bits (0: none does), the array, and the offset in it
SITES = (
    (0x2ed782c, 4, CDE, 0x8), (0x2ed782c, 16, CDE, 0x8), (0x2f26198, 4, PROC, 0x0), (0x2f26310, 4, CDE, 0x0),
    (0x2f26430, 4, CDE, 0x0), (0x2f26770, 4, PROC, 0x0), (0x2f26894, 4, PROC, 0x0), (0x2f27e20, 4, PROC, 0x0),
    (0x2f37bbc, 4, CDE, 0x0), (0x2f3baf8, 4, MCS, 0x0), (0x2f3bcb0, 4, MCS, 0x0), (0x2f3bd88, 4, MCS, 0x0),
    (0x2f3cd9c, 0, MCS, 0x0), (0x2f3cd9c, 4, MCS, 0x0), (0x2f40c78, 4, MCS, 0x0), (0x2f40cf4, 4, MCS, 0x0),
    (0x2f40e70, 4, MCS, 0x0), (0x2f40f84, 4, MCS, 0x0), (0x2f410a4, 0, MCS, 0x0), (0x2f410a4, 4, MCS, 0x0),
    (0x2f42db8, 4, CDE, 0x0), (0x2f430bc, 4, MCS, 0x0), (0x2f43388, 4, MCS, 0x0), (0x2f4e378, 4, PROC, 0x0),
    (0x2f4e5dc, 4, CDE, 0x0), (0x2f4ffb0, 4, KIND, 0x0), (0x2f569c4, 4, PROC, 0x0), (0x2f59d84, 4, PROC, 0x0),
    (0x2f5a99c, 4, PROC, 0x0), (0x2f5aa78, 4, PROC, 0x0), (0x2f5ac54, 4, PROC, 0x0), (0x2f5b044, 4, PROC, 0x0),
    (0x2f5c51c, 4, PROC, 0x0), (0x2f5e43c, 4, PROC, 0x0), (0x2f5ee68, 4, PROC, 0x0), (0x2f5f238, 4, PROC, 0x0),
    (0x2f60480, 4, PROC, 0x0), (0x2f61a8c, 4, PROC, 0x0), (0x2f61aec, 4, PROC, 0x0), (0x2f61b6c, 4, PROC, 0x0),
    (0x2f61c28, 4, PROC, 0x0), (0x2f61cd0, 4, PROC, 0x0), (0x2f6228c, 4, PROC, 0x0), (0x2f622ec, 4, PROC, 0x0),
    (0x2f6235c, 4, PROC, 0x0), (0x2f62ddc, 4, PROC, 0x0), (0x2f646c0, 4, CDE, 0x0), (0x2f92474, 4, CDE, 0x0),
    (0x2f92aac, 4, CDE, 0x0), (0x2f945d0, 4, CDE, 0x0), (0x2f94748, 4, CDE, 0x0), (0x2fa4468, 4, ZBG, 0x0),
    (0x306d1dc, 4, CDE, 0x0), (0x3086030, 4, CDE, 0x0), (0x309668c, 4, CDE, 0x0), (0x3096ad8, 4, CDE, 0x0),
    (0x3096bc4, 4, CDE, 0x0), (0x3096c94, 4, CDE, 0x0), (0x3096f94, 4, CDE, 0x0), (0x3097488, 4, CDE, 0x0),
    (0x309784c, 4, CDE, 0x0), (0x30978e4, 4, CDE, 0x0), (0x3097974, 4, CDE, 0x0), (0x3097a10, 4, CDE, 0x0),
    (0x3098998, 4, CDE, 0x0), (0x3098a94, 4, CDE, 0x0), (0x3098bfc, 4, CDE, 0x0), (0x30998a4, 4, CDE, 0x0),
    (0x30a5ba0, 4, CDE, 0x0), (0x30a73e4, 4, CDE, 0x0), (0x30a7720, 4, CDE, 0x0), (0x30a9bb8, 4, CDE, 0x0),
    (0x30aac44, 4, CDE, 0x0), (0x30aad38, 4, CDE, 0x0), (0x30aae68, 4, CDE, 0x0), (0x30aaed0, 4, PROC, 0x0),
    (0x30b3b00, 4, CDE, 0x0), (0x30b3ff8, 4, CDE, 0x0), (0x34fe964, 4, CDE, 0x0), (0x364fbac, 4, CDE, 0x0),
    (0x383a340, 0, MCS, 0x0), (0x383a340, 4, MCS, 0x0), (0x383a8a0, 4, KIND, 0x0), (0x383cd60, 4, ZBG, 0x0),
    (0x3842e04, 4, MCS, 0x0), (0x3843004, 4, MCS, 0x0), (0x3844744, 4, CDE, 0x0), (0x3845770, 4, PROC, 0x0),
    (0x38457e0, 4, CDE, 0x0),
)
# Address, instruction, new instruction
LIMITS = (
    (0xFFFFFE0009ED041C, 0x91080023, 0x91100023),  # reset handler: add x3, x1, #0x200 -> #0x400, the end of CpuDataEntries
    (0xFFFFFE000A8404F8, 0x110C016A, 0x1106016A),  # thread_call_initialize: add w10, w11, #768 -> #384 thread calls
    (0xFFFFFE000A84051C, 0x52805FCD, 0x52802FCD),  # and its loop: mov w13, #766 -> #382
    (0xFFFFFE000A847D80, 0x52800401, 0x52800801),  # register_and_init_prng: mov w1, #32 -> #64
    # recount_startup reads the kind of each CPU from a local array of 32. All are 0 here.
    (0xFFFFFE000A83E824, 0xB86A796E, 0x5280000E),  # ldr w14, [x11, x10, lsl #2] -> mov w14, #0
    (0xFFFFFE000A83E8A8, 0xB869796D, 0x5280000D),  # ldr w13, [x11, x9, lsl #2] -> mov w13, #0
)
# Each CPU has 4 windows of 16 KiB for physical memory, at window << 14 | cpu << 16 in 3 MiB: enough for 48 CPUs. With 3 windows each,
# at window << 20 | cpu << 14, it is enough for 64. A copy takes two at most, and an interrupt during one a third.
WINDOWS = (
    (0xFFFFFE000A08F300, 0x53103D08, 0x53124508),  # pmap_map_cpu_windows_copy_internal: lsl w8, w8, #16 -> #14
    (0xFFFFFE000A08F528, 0x91401294, 0x91440294),  # next window: add x20, x20, #0x4000 -> #0x100000
    (0xFFFFFE000A08F52C, 0xF100127F, 0xF1000E7F),  # cmp x19, #4 -> #3
    (0xFFFFFE000A08F550, 0xF100127F, 0xF1000E7F),  # cmp x19, #4 -> #3
    (0xFFFFFE000A08F704, 0x7100101F, 0x71000C1F),  # pmap_unmap_cpu_windows_copy_internal: cmp w0, #4 -> #3
    (0xFFFFFE000A08F714, 0x53103D08, 0x53124508),  # lsl w8, w8, #16 -> #14
    (0xFFFFFE000A08F718, 0x2A133908, 0x2A135108),  # orr w8, w8, w19, lsl #14 -> #20
    (0xFFFFFE000A0A3044, 0x7100101F, 0x71000C1F),  # bcopy_phys_internal: cmp w0, #4 -> #3
    (0xFFFFFE000A0A3050, 0x53124408, 0x530C2C08),  # lsl w8, w0, #14 -> #20
    (0xFFFFFE000A0A3054, 0x2A194108, 0x2A193908),  # orr w8, w8, w25, lsl #16 -> #14
    (0xFFFFFE000A0A30AC, 0x7100101F, 0x71000C1F),  # cmp w0, #4 -> #3
    (0xFFFFFE000A0A30B4, 0x53124748, 0x530C2F48),  # lsl w8, w26, #14 -> #20
    (0xFFFFFE000A0A30B8, 0x2A194108, 0x2A193908),  # orr w8, w8, w25, lsl #16 -> #14
    (0xFFFFFE000A0A3350, 0x7100101F, 0x71000C1F),  # bzero_phys_internal: cmp w0, #4 -> #3
    (0xFFFFFE000A0A3358, 0x531246A8, 0x530C2EA8),  # lsl w8, w21, #14 -> #20
    (0xFFFFFE000A0A335C, 0x2A1B4108, 0x2A1B3908),  # orr w8, w8, w27, lsl #16 -> #14
    (0xFFFFFE000A0A3834, 0x7100101F, 0x71000C1F),  # ml_phys_read_data: cmp w0, #4 -> #3
    (0xFFFFFE000A0A3840, 0x53124409, 0x530C2C09),  # lsl w9, w0, #14 -> #20
    (0xFFFFFE000A0A3844, 0x2A084128, 0x2A083928),  # orr w8, w9, w8, lsl #16 -> #14
    (0xFFFFFE000A0A3CD8, 0x7100101F, 0x71000C1F),  # ml_phys_write_data: cmp w0, #4 -> #3
    (0xFFFFFE000A0A3CE4, 0x53124409, 0x530C2C09),  # lsl w9, w0, #14 -> #20
    (0xFFFFFE000A0A3CE8, 0x2A084128, 0x2A083928),  # orr w8, w9, w8, lsl #16 -> #14
)
# Programs get the CPU's number from TPIDR_EL0. malloc keeps it plus 1 in 6 bits, so memory that CPU 63 frees would never be used again.
# They get the number modulo 32 instead; the kernel doesn't read it back.
NUMBERS = (
    (0xFFFFFE000A0AAA94, 0x12002D29, 0x12001129),  # ml_parse_cpu_topology: and w9, w9, #0xfff -> #0x1f
    (0xFFFFFE000A0AB55C, 0x12002D4B, 0x1200114B),  # ml_processor_register: and w11, w10, #0xfff -> #0x1f
)


def places() -> dict[str, int]:
    """The new address of each array"""
    out, at = {}, POOL + POOL_BYTES // 2
    for name, (_, size, alignment) in ARRAYS.items():
        out[name] = at = -(-at // alignment) * alignment
        at += size * CPUS
    if at > POOL + POOL_BYTES:
        raise PatchError("the arrays don't fit into the half of the pool")
    return out


def word(out: bytearray, va: int) -> int:
    return struct.unpack_from("<I", out, va - KERNEL_BASE_VA)[0]


def _put(out: bytearray, va: int, value: int) -> None:
    struct.pack_into("<I", out, va - KERNEL_BASE_VA, value)


def adrp(out: bytearray, va: int, old: int, new: int) -> None:
    x = word(out, va)
    if x & 0x9F000000 != 0x90000000:
        raise PatchError(f"no adrp at {va:#x}")
    imm = ((x >> 29) & 3) | (((x >> 5) & 0x7FFFF) << 2)
    imm -= (1 << 21) if imm & (1 << 20) else 0
    if (va & ~0xFFF) + (imm << 12) != old & ~0xFFF:
        raise PatchError(f"adrp at {va:#x} does not name {old:#x}")
    imm = ((new & ~0xFFF) - (va & ~0xFFF)) >> 12
    _put(out, va, (x & 0x9F00001F) | ((imm & 3) << 29) | (((imm >> 2) & 0x7FFFF) << 5))


def low(out: bytearray, va: int, old: int, new: int) -> None:
    """Rewrite the low 12 bits of an add or an unsigned-offset load or store."""
    x = word(out, va)
    if x & 0xFFC00000 == 0x91000000:  # add, 64-bit, unshifted
        scale = 0
    elif x & 0x3B000000 == 0x39000000:
        scale = x >> 30
        if (x >> 26) & 1 and scale == 0 and (x >> 23) & 1:
            scale = 4
    else:
        raise PatchError(f"no add, load or store at {va:#x}")
    if ((x >> 10) & 0xFFF) << scale != old & 0xFFF or new & ((1 << scale) - 1):
        raise PatchError(f"instruction at {va:#x} does not name {old:#x}")
    _put(out, va, (x & ~(0xFFF << 10)) | (((new & 0xFFF) >> scale) << 10))


def move_arrays(out: bytearray, new: dict[str, int], cpus: int) -> None:
    """Change every place that names one of ARRAYS to the array's address in new, where it has an entry for each of cpus."""
    for name, (old, size, _) in ARRAYS.items():
        for start, count in ((old, STOCK_CPUS), (new[name], cpus)):
            if any(out[start - KERNEL_BASE_VA:start - KERNEL_BASE_VA + size * count]):
                raise PatchError(f"{name} or its new place is not empty")
    for at, distance, name, offset in SITES:
        if distance:
            low(out, KERNEL_BASE_VA + at + distance, ARRAYS[name][0] + offset, new[name] + offset)
        elif (new[name] + offset) & 0xFFF:
            raise PatchError(f"{name} has to start a page")
    for at, name, offset in sorted({(at, name, offset) for at, _, name, offset in SITES}):  # some have two users
        adrp(out, KERNEL_BASE_VA + at, ARRAYS[name][0] + offset, new[name] + offset)
    (pointer,) = struct.unpack_from("<Q", out, TOPOLOGY_CPUS - KERNEL_BASE_VA)
    if pointer & 0x3FFFFFFF != ARRAYS[TOPO][0] - KERNEL_BASE_VA:
        raise PatchError("topology_info.cpus doesn't point at topology_cpu_array")
    struct.pack_into("<Q", out, TOPOLOGY_CPUS - KERNEL_BASE_VA, pointer & ~0x3FFFFFFF | new[TOPO] - KERNEL_BASE_VA)


def replace(out: bytearray, patches: tuple[tuple[int, int, int], ...]) -> None:
    for va, old, new in patches:
        if word(out, va) != old:
            raise PatchError(f"{va:#x} has {word(out, va):#x} and not {old:#x}: another kernel, or patched already")
        _put(out, va, new)


def make_room(kernel: bytes) -> bytes:
    """The kernel with room for 64 CPUs"""
    if len(kernel) < POOL + POOL_BYTES - KERNEL_BASE_VA:
        raise PatchError("the kernel is cut off")
    out = bytearray(kernel)
    move_arrays(out, places(), CPUS)
    replace(out, LIMITS + WINDOWS + NUMBERS)
    return bytes(out)
