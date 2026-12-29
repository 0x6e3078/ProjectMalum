# Rules of this rewrite

The describer has read GPL drivers for this hardware. It says what the hardware has to do, and does not write the new code. The writer has not seen the old code.

## Who does what

1. **The describer** has read the GPL driver, or worked on code that comes from one. Writes the task: what the code has to achieve, its interface, which pages of the
   manual describe the hardware, and what was measured on a board. No code from the old version, no order of steps that is not in the manual, no hint where the manual
   says nothing. Where it is silent, the task says so.
2. **The writer** has seen neither the old code nor a GPL driver for this hardware. Works in a folder of its own with only the task, the manual and the helper
   headers that the task names. No network, no repository.
3. **The describer again** builds the result, runs its tests and tries it on a board. Tells the writer only: compiler errors, results of tests, what the
   board did, and sections of the task or the manual. Never how the old code solves it.
4. **The check for copies.** A script and a reader compare the result with Linux and with the old version, and the outcome goes into the task's file.

The owner starts the writer's session, keeps its log, and says in the pull request which tool wrote what.

## Rules for the writer

- Read only what is in your folder. Do not look anything up on the network or elsewhere on the computer, and do not ask for the old code
- Do not write from memory of Linux, U-Boot, Rockchip's kernel or any other driver for this hardware, not even an order of steps, a name or a number.
  If you notice that you know one, use what the manual says, and note it in `PROVENANCE.md`
- Next to each register, bit and step: the page of the manual, as printed at the foot of the page
- Where the manual is unclear, choose what it supports best, say so in the comment and list it in `QUESTIONS.md`. Do not fill the gap from memory
- Your own names. The manual's names of registers are fine in comments
- The files are MIT: `SPDX-License-Identifier: MIT` in the first line
