# What the manual leaves open, and what was chosen

Pages are those of the RK3588 TRM Part 1, V1.0. "Try" is what a board could show.

## The memory unit

1. **The figure and the measurement disagree** about address bits above 31 (p. 373). TASK.md's measurement was followed. Addresses of
   2^34 and more are not refused: their upper bits are dropped without a word. The caller has to keep to the limit.
2. **Reading the table's address back.** p. 541 says that `RKVDEC_MMU_DTE_ADDR` can be read and written, and also that the address "must be 4kb
   aligned". It does not say whether bits 11:0, where [M] puts address bits 32 and 33, are read as written. `start()` compares bits
   31:12 only. Try: does it read back what was written, all 32 bits?
3. **The end of `MMU_ZAP_CACHE`** (p. 542) has no sign in any register. `forget()` waits for nothing. `start()` gives the command after paging is on
   and, for a unit in use, before the stall ends, so that it is ahead of any access.
4. **The end of `MMU_FORCE_RESET`** (p. 542) has no description. Taken as done when paging, fault and stall are all 0, as in the status
   register's reset value (p. 541). Whether it may be given at any time, the manual does not say; it is used only out of a page fault.
   It presumably puts the interrupt mask back to 0 (p. 542); `start()` does not restore it. **If the caller uses the interrupt, it has to set
   the mask after `start()`.** TASK.md does not mention interrupts.
5. **A page fault that stands.** p. 541 allows writing the table then, but the access that failed is still held, and `MMU_PAGE_FAULT_DONE` would presumably let
   it go on, with the new table. So `start()` resets the unit instead. `take_fault()` clears the event, not this state: the unit goes on standing
   until `start()`. Is that enough for the display, which may want to go on without a new `start()`?
6. **After a bus error** the manual names no state of the unit. `start()` treats such a unit as one in use. If it no longer answers, the stall does
   not come and `start()` gives `false`. Try: provoke one, then `start()` without `restart()`.
   That writing a 1 to `INT_CLEAR` clears the event is taken from the register's name; p. 542 does not say it.

## Power, clocks and reset

7. **The clock of the CCU** (`aclk_rkvdec_ccu`, pp. 86-87, 143). TASK.md names no speed for it. The CCU is in PD_RKVDEC0 (table 7-1, p. 1093), and out of reset its clock comes from AUPLL,
   of which nothing is known. It gets the same source and speed as the bus clock of RKVDEC0, 750 MHz, its gate is opened and its reset is released.
   Did the 24 December measurement run it at that speed?
8. **Is a reset needed around switching the power, and when?** Section 7.5.3 (pp. 1269-1270) has no such step. But figure 2-2 and its list (p. 31) name every source of a reset, and
   power that comes back to a domain is not one of them. So the state of the logic after that is taken as unknown, and software resets it. Chosen:
   - Before the power goes, no reset: the bus unit has to be idle until then (steps 1-4), and the manual does not say what a reset does to that.
   - While the power is off, all resets of RKVDEC0 are asserted (pp. 186-187). They stay so through power, repair and 10 us with clocks.
   - They are released before the bus unit is asked to resume, as one in reset cannot be expected to answer.
   - A core that has power already when `on()` is called is not reset; resets that are held are released.

   Whether holding a reset disturbs the memory repair, the manual does not say. Try: if the repair does not end, release the resets before step 2.
9. **How long a reset has to be held.** No number in the manual. 10 us before and after the release.
10. **PD_VDPU's resets.** The pages given have no reset for it. If it comes on from off, it is not reset, though 8 would apply to it too. In practice other units probably have it on already. The page
    with its resets would settle it.
11. **The repair of a domain that is on.** If its bit in `PMU_BISR_CON1` is set, `on()` waits until `PMU_BISR_STS4` says complete, so that a repair that failed once is not
    taken for done at the next call. If something set the bit after switching the domain on without repair, that would never come, and `on()` would
    fail. Try: print both registers before the first `on()`.
12. **VD_VCODEC.** It has a switch and a state of its own (bit 2, pp. 1196 and 1207), out of reset it is on. `on()` switches it on if it is off, by the flow without repair, as it has no bit for
    that. Whether the supply outside of the chip is there, it cannot tell.
13. **Gates of PD_VDPU.** "Corresponding BIU clock" (p. 1269) refers to the CRU chapter, which does not say which gates those are. Chosen by name: the roots and `_biu` gates of `aclk_vdpu`,
    `aclk_vdpu_low` and `hclk_vdpu` (p. 146). `aclk_jpeg_decoder_root` and `_biu` are left alone. If BIU_VDPU does not leave its idle state, look there first.
    The source of `aclk_vdpu_low_root` (p. 89) is left as it is too, as TASK.md names no speed for it.
14. **Changing a source while the clock runs.** p. 30 calls the dividers free of glitches, and says nothing of the selectors. A register is only written if it has to change, source and divider in
    one write. No gate is closed for it, as others may be using PD_VDPU. This happens at most at the first `on()`.
15. **Clocks before power.** Section 7.5.3 has no step for clocks. They are set up first, as the bus units need them, and since out of reset all these gates are open (pp. 143, 146).
16. **The sources behind the "matrix" clocks**, such as `clk_matrix_200m_src`, have gates on pages that were not given. They are taken to run.
17. **The answer when a bus unit resumes.** Flow 2, step 4 (p. 1269) says to wait "in idle state", flow 3, step 5 (p. 1270) for "exiting" it. The second makes sense, and is used for both domains.
18. **A core that hung may not let its bus unit become idle.** The manual does not say what then. `restart()` gives up, leaves the request standing, and does not cut the power, as p. 1269 wants the idle
    state first. The old job may then still write: **the caller must not reuse its memory, and must not call `on()`**, only `restart()` again. If that happens on the board, the manual has no
    way out, and a new decision is needed.
19. **Hardware's own power control** (p. 1194, and "power mode 0 and 1", p. 1268) could switch the same domains. It is taken as unused.
20. **Names.** Section 7.5.3 calls the registers `PMU_IDLE_SFTCON0` and so on; the register pages call them `PMU_BIU_IDLE_SFTCON0`. Taken as the same.
