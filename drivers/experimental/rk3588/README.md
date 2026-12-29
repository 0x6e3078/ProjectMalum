# RK3588

What the boards with Rockchip's RK3588 share. So far it is enough for a kernel that prints to the serial console, on one core.

| File | What it does |
|---|---|
| `malum_platform.hpp` | Where the devices are |
| `boot/rk3588_pack.py` | Makes the boot image, one file for U-Boot's `booti`. Each board has a small script that calls it |
| `boot/rk3588_start.S`, `rk3588_loader.c` | The first code in the image: copies the parts to where they belong |
| `boot/rk3588_el2.S`, `rk3588_el2.c` | The EL2 stub: answers what Apple's kernel asks of a hypervisor, and passes PSCI on to TF-A |
| `boot/rk3588_boot_data.py` | Where everything goes in memory, Apple's device tree and `boot_args` |
| `boot/rk3588_console.py` | Lets the kernel's console use the chip's 16550 instead of a PL011 (7 instructions) |
| `boot/rk3588_timer_irq.py` | Lets the kernel take the timer as an IRQ |

**Interrupts.** The chip has a GICv3 (a GIC-600), and Apple's own driver for one is in the kernel, so there is no driver for it here. Two things are
different from Apple's virtual machine. TF-A keeps the GIC's security on, so the timer cannot be moved to Group 0 and comes as an IRQ and not
as an FIQ. The kernel then acknowledges it and does nothing, over and over; `rk3588_timer_irq.py` has it call the clock's handler. And the cores are
numbered in Aff1, the four Cortex-A76 from 4 on, which Apple's driver does not expect. With the one core that the boot loader runs on, number 0, that makes no
difference yet.

Because of that security Group 0 is not the kernel's. The kernel still writes two of its registers at the start (`ICC_BPR0_EL1`, `ICC_IGRPEN0_EL1`). The
Orange Pi 5 Plus's TF-A lets that pass, the Orange Pi 5's vendor TF-A v2.3 resets the board without a message. So the EL2 stub takes these accesses and ignores them.

## Where the details come from

| What | From |
|---|---|
| Addresses of the UART, the GIC and the ITS; the timer's 24 MHz | Linux's `rk3588-base.dtsi`, "GPL-2.0+ or MIT", used under MIT. Read on an Orange Pi 5 Plus: `0xfe640000` and `0xfe660000` answer as an ITS (`GITS_PIDR2` = `0x3b`, a GICv3's; `GITS_IIDR` = `0x0201743b`) |
| Registers of the UART | A 16550's, which are common knowledge; that they are 4 bytes apart is from the same `.dtsi` |
| EL2, the GIC's registers, PSCI | Written from general knowledge of Arm's architecture and tried in QEMU and on the board. Arm describes them in DDI 0487, IHI 0069 and DEN0022, which were not opened for this |
| Memory layout, what the kernel asks of the stub, the timer as an IRQ | Malum, and measurements on an Orange Pi 5 Plus |

No code, table or order of steps is from a GPL driver. The author, an AI model (Claude) working for the board's owner, has read GPL drivers for other parts of this chip,
but for none of the files here.

## Not there yet

- The other seven cores, and RAM above 4 GiB (the kernel has 2.7 GiB)
- A clock chip: the kernel waits about a minute for one and starts in 1970
- Programs with 4 KiB pages, as x86 ones have, on this core. The EL1 shim (`core/kernel/malum_el1_shim.c`) makes a changed instruction visible with `IC IVAU` of
  the kernel's own address, and a Cortex-A55's instruction cache is indexed by virtual address. With macOS's 16 KiB pages both addresses have the same index: on
  an Orange Pi 5 Plus with macOS, 15 million changes flushed through another address were all seen on the A55 cores. Not tried with 4 KiB pages
