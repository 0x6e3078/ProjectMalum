# SPDX-License-Identifier: MIT
"""Ticket locks for 128 CPUs in the kernel of macOS 27.2.1 (26B131).

A ticket lock holds the ticket that is being served and the next one, a byte each. This kernel can run under a hypervisor that puts those
who wait to sleep, so bit 0 of the first byte is a flag, and tickets go up by 2: there are 128. With one CPU that holds a lock and 127
that wait, the two numbers are the same again, and the lock looks free. altra_psets.py keeps the flag from being used, so tickets can go
up by 1, which makes 256.

The places were found by YeetTeamYT: https://github.com/geerlingguy/macos-on-ampere/pull/150 (MIT)
"""
from __future__ import annotations

from altra_cpus import replace, word
from altra_kernel import PatchError

FLAG_IS_OFF = (0xFFFFFE000A849298, 0x3905211F)  # has_lock_pv = 0, from altra_psets.PATCHES
# Address, instruction, new instruction
PLACES = (
    # Take a ticket, 1 instead of 2: mov wN, #0x2000000 -> #0x1000000
    (0xFFFFFE0009ED592C, 0x52A04009, 0x52A02009),  # hw_lck_ticket_reserve_orig_allow_invalid (asm)
    (0xFFFFFE0009F45DCC, 0x52A04008, 0x52A02008),  # hw_lck_ticket_lock fast path
    (0xFFFFFE0009F46260, 0x52A04008, 0x52A02008),  # hw_lck_ticket_lock_nopreempt fast path
    (0xFFFFFE0009F462C4, 0x52A04008, 0x52A02008),  # hw_lck_ticket_lock_to fast path
    (0xFFFFFE0009F4634C, 0x52A04008, 0x52A02008),  # lck_ticket_lock fast path
    (0xFFFFFE0009F463F4, 0x52A04008, 0x52A02008),  # lck_ticket_lock_nopreempt fast path
    (0xFFFFFE0009F465C8, 0x52A04009, 0x52A02009),  # hw_lck_ticket_reserve fast path
    (0xFFFFFE0009FA6B7C, 0x52A04008, 0x52A02008),  # inlined lck_ticket_lock_internal fast path
    (0xFFFFFE0009FA6DEC, 0x52A04008, 0x52A02008),  # inlined lck_ticket_lock_internal fast path
    (0xFFFFFE0009FA7088, 0x52A04008, 0x52A02008),  # inlined lck_ticket_lock_internal fast path
    (0xFFFFFE0009FA785C, 0x52A04008, 0x52A02008),  # inlined lck_ticket_lock_internal fast path
    (0xFFFFFE0009FA7A58, 0x52A04008, 0x52A02008),  # inlined lck_ticket_lock_internal fast path
    (0xFFFFFE0009FA7D84, 0x52A04008, 0x52A02008),  # inlined lck_ticket_lock_internal fast path
    # A lock that starts out held: the next ticket is 1 and not 2
    (0xFFFFFE0009F05708, 0x72A04009, 0x72A02009),  # inlined
    (0xFFFFFE0009F0AFE0, 0x72A0400A, 0x72A0200A),  # inlined
    (0xFFFFFE0009F0B190, 0x72A04009, 0x72A02009),  # inlined
    (0xFFFFFE0009F6CFA4, 0x72A04009, 0x72A02009),  # inlined
    (0xFFFFFE0009F996C8, 0x72A04009, 0x72A02009),  # inlined
    # Try to take a ticket: add 1 and not 2
    (0xFFFFFE0009F46474, 0x1108014B, 0x1104014B),  # hw_lck_ticket_lock_try_internal
    (0xFFFFFE0009F46520, 0x1108014B, 0x1104014B),  # lck_ticket_lock_try_internal
    # Unlock: add 1 and not 2
    (0xFFFFFE0009F45E3C, 0x11000929, 0x11000529),  # non-PV ticket unlock
    (0xFFFFFE0009F46080, 0x11000929, 0x11000529),  # non-PV ticket unlock
    (0xFFFFFE0009F46714, 0x11000929, 0x11000529),  # non-PV ticket unlock
    (0xFFFFFE0009F4679C, 0x11000929, 0x11000529),  # non-PV ticket unlock
    (0xFFFFFE0009F46840, 0x11000929, 0x11000529),  # non-PV ticket unlock
    (0xFFFFFE0009F46B88, 0x11000908, 0x11000508),  # 16-bit ticket helper unlock
    (0xFFFFFE0009F46C04, 0x11000908, 0x11000508),  # 16-bit ticket helper unlock
    # Take a ticket in a lock of 16 bits: add 1 and not 2
    (0xFFFFFE0009F4694C, 0x52804009, 0x52802009),  # 16-bit ticket helper fast path
    # Is the lock free: compare all 8 bits and not the upper 7
    (0xFFFFFE0009F45D88, 0x721F191F, 0x72001D1F),  # hw_lck_ticket_destroy
    (0xFFFFFE0009F45DDC, 0x721F191F, 0x72001D1F),  # hw_lck_ticket_lock fast path
    (0xFFFFFE0009F46270, 0x721F191F, 0x72001D1F),  # hw_lck_ticket_lock_nopreempt fast path
    (0xFFFFFE0009F462D4, 0x721F191F, 0x72001D1F),  # hw_lck_ticket_lock_to fast path
    (0xFFFFFE0009F46468, 0x721F1953, 0x72001D53),  # hw_lck_ticket_lock_try_internal
    (0xFFFFFE0009F46514, 0x721F1953, 0x72001D53),  # lck_ticket_lock_try_internal
    (0xFFFFFE0009F46660, 0x721F193F, 0x72001D3F),  # hw_lck_ticket_reserve_allow_invalid
    (0xFFFFFE0009F46958, 0x721F195F, 0x72001D5F),  # 16-bit ticket helper fast path
    (0xFFFFFE0009EE489C, 0x721F193F, 0x72001D3F),  # inlined: 16-bit tcurnext at lock+4
    (0xFFFFFE0009EE4914, 0x721F193F, 0x72001D3F),  # inlined: 16-bit tcurnext at lock+4
    (0xFFFFFE0009EE4940, 0x721F195F, 0x72001D5F),  # inlined: 16-bit tcurnext at lock+4
    (0xFFFFFE0009F094C4, 0x721F191F, 0x72001D1F),  # inlined: 16-bit tcurnext at lock+0x14
    (0xFFFFFE0009F09970, 0x721F191F, 0x72001D1F),  # inlined: 16-bit tcurnext at lock+0x14
    (0xFFFFFE0009F099B4, 0x721F191F, 0x72001D1F),  # inlined: 16-bit tcurnext at lock+0x14
    (0xFFFFFE0009F9C0AC, 0x721F191F, 0x72001D1F),  # inlined: 16-bit tcurnext at lock+4
    (0xFFFFFE0009F9C128, 0x721F191F, 0x72001D1F),  # inlined: 16-bit tcurnext at lock+4
    (0xFFFFFE0009F9C278, 0x721F193F, 0x72001D3F),  # inlined: 16-bit tcurnext at lock+0x14
    (0xFFFFFE0009F9C418, 0x721F195F, 0x72001D5F),  # inlined: 16-bit tcurnext at lock+0x14
    (0xFFFFFE000A024814, 0x721F191F, 0x72001D1F),  # inlined: 16-bit tcurnext at lock+8
    (0xFFFFFE000A024A3C, 0x721F191F, 0x72001D1F),  # inlined: 16-bit tcurnext at lock+8
    (0xFFFFFE000A0AD164, 0x721F191F, 0x72001D1F),  # inlined: global 16-bit ticket lock 0xabe59b0 (lock+2)
    (0xFFFFFE000A0AD404, 0x721F191F, 0x72001D1F),  # inlined: global 16-bit ticket lock 0xabe59b0 (lock+2)
    (0xFFFFFE000A473D60, 0x721F193F, 0x72001D3F),  # inlined: 16-bit tcurnext at lock+0x28
    # Next in line: a distance of 1 and not 2
    (0xFFFFFE0009F45F78, 0x7100093F, 0x7100053F),  # hw_lck_ticket_contended spin loop
    (0xFFFFFE0009F469FC, 0x7100093F, 0x7100053F),  # 16-bit ticket helper contended spin loop
    # Never clear bit 0 after waiting: tbnz w23, #16 -> nop
    (0xFFFFFE0009F45FF8, 0x378004B7, 0xD503201F),  # hw_lck_ticket_contended
)


def count_by_one(kernel: bytes) -> bytes:
    """The kernel from altra_psets.make_room with ticket locks that count by 1"""
    out = bytearray(kernel)
    if word(out, FLAG_IS_OFF[0]) != FLAG_IS_OFF[1]:
        raise PatchError("the ticket locks' flag has to be off first: altra_psets.make_room")
    replace(out, PLACES)
    return bytes(out)
