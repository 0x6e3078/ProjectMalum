// SPDX-License-Identifier: MIT
#pragma once
/* A SCVTF in the place of each FRINT32Z that JavaScriptCore generates (frint_site.h). */

#include <stdint.h>

namespace malum::jit_code {

/* The current program has executed the FRINT32Z at pc and trapped; the EL1 shim has emulated it. pa and kva are that word's physical
 * address and the kernel's own address of it. Puts the SCVTF there if it does as well, and otherwise remembers the site in the kept
 * table, so that flagm_fast.S emulates it from then on without XNU, but for a second look every 65,536th time. True if the word was replaced.
 *
 * Only in memory that the program has marked for generated JavaScript (VM_MEMORY_JAVASCRIPT_JIT_EXECUTABLE_ALLOCATOR). That alone is not
 * enough: the program cannot write to that memory at this address, and one that wants to could put the mark on a library that others have
 * mapped, too. So it has to be one of Apple's own programs.
 *
 * Called with interrupts off, in the thread that trapped; it allows them for a while and can sleep. */
bool replace_frint(uint64_t pc, uint64_t pa, uint64_t kva) noexcept;

/* Before user code runs. False if there is no memory. */
bool start(uint64_t *kept) noexcept;

} // namespace malum::jit_code
