# Apple's own USB stack on the Pi 5

Status: **works on hardware for full-speed HID.** On a Pi 5 an A4Tech keyboard/mouse receiver (`09da:7296`,
12 Mb/s) enumerates through `AppleUSBXHCIPCI`. `AppleUSBHostCompositeDevice` selects its configuration, and the
DriverKit `AppleUserUSBHostHIDDevice` binds all three interfaces, which show up as two keyboards and a mouse.
Not yet tried on Malum: high-speed and SuperSpeed devices, hubs, storage, audio and video. The code lives in
`drivers/rp1/apple_usb.cpp`, `apple_usb_bridge.hpp`, `xhci_handoff.hpp`, `rp1_msi.cpp`, `apple_usb_patches.py`
and `apple_usb_dt.py`.

Pectin adapted this design in its PR #19 (Cosmo, `0fdb947`) and replaced its own USB host stack with it; Pectin
reports keyboards, mice, external drives and USB startup disks through it on the Pi 5, CM5 and Pi 500+. Its
additions are ported back here: real RP1 MSI-X interrupts (phase 2 below), a bounded firmware handoff that keeps
Apple's driver off a controller that did not come back, and stricter DMA-buffer handling. Those parts have
not run on Malum hardware yet; `malum_usb=apple-poll` keeps the phase-1 path that has.

## Goal

USB that behaves the way it does on a Mac. That covers mass storage and UAS, optical drives, webcams, audio,
HID, hubs, hotplug and USB networking.

Our clean-room `xhci_rp1.cpp` only does boot-time enumeration of HID and bulk-only mass storage. Instead of
growing it, we let Apple's `AppleUSBXHCIPCI` drive the two RP1 xHCI controllers. Everything above it then
comes from the stock kernelcache and system volume, unmodified:

| Need | What the vma2 kernelcache already ships |
|---|---|
| Host controller | `AppleUSBXHCI` + `AppleUSBXHCIPCI` (matches `IOPCIClassMatch 0x0c033000`) |
| Hubs | `AppleUSBHub` (`AppleUSB20Hub`, `AppleUSB30Hub`) |
| Storage | `IOUSBMassStorageDriver` (BOT, CBI, UFI, UAS), `IOStorageFamily` |
| Optical | `AppleUSBODD`, `IODVDStorageFamily` |
| Audio | `AppleUSBAudio` |
| Webcam | `com.apple.UVCService` (user space, over IOUSBHost) |
| HID | `IOUSBHostHIDDevice` |
| Networking | `usb.cdc` / `.ecm` / `.ncm`, ASIX, `AppleUSBEthernetHost` |

## Building a boot image

```
build_malum_kext.py --apple-usb --kc-ref <vma2_arm64.img> --kc-in <shim kc> --kc-out kc.img --build-dir B
malum_pack.py ... --apple-usb-layout B/apple_usb.json [--extra-args "... malum_usb=apple-poll"]
```

`--apple-usb` applies the kernelcache patches and writes the MSI frame address to `apple_usb.json`.
`--apple-usb-layout` adds the DT state with `apple_usb_dt.py` and sets the boot-arg `malum_usb`. (Running
`apple_usb_dt.py in.raw out.raw` on a finished image only works for older images without a radio firmware slot. It
also doesn't move the offset Stage-1 uses to fill `/chosen/firmware-fdt`.)

`--apple-usb-coherent` is for a board whose USB controller has coherent DMA at physical addresses. It only applies the patches
for the PCI bridge, so the board's driver needs no hooks for DMA, caches or barriers.

| `malum_usb` | Controllers driven by | Interrupts |
|---|---|---|
| unset (default) | Malum's `xhci_rp1` | its own 1-4 ms worker |
| `apple` (`--apple-usb-layout` default) | `AppleUSBXHCIPCI` | RP1 MSI-X -> MIP0, edge; a controller whose MSI-X setup fails falls back to polling |
| `apple-poll` | `AppleUSBXHCIPCI` | 1 ms polled `GICD_ISPENDR` (phase 1, the path tested on Malum hardware) |

Either `apple` value keeps `xhci_rp1` off the controllers. Without the DT node, `AppleVirtualPlatformPCIE`
never matches and none of the patched code runs. With the DT node but without the boot-arg, the start hook
refuses both controllers, so Apple's driver never fights `xhci_rp1` for them.

## How AppleUSBXHCIPCI gets a PCI device

`vma2` is Apple's VM platform. There, USB is a virtual xHCI controller on a generic ECAM PCIe host, driven by
`AppleVirtualPlatformPCIE` (`compatible = "pcie,vmapple1"`). We reuse that bridge and replace only what it
reads from config space.

### Device tree (`apple_usb_dt.py`)

```
/arm-io/pcie  compatible 'pcie,vmapple1'  device_type 'pci'  #address-cells 3  #size-cells 2
  reg                     <fake MSI frame>, 0x1000   ECAM; never dereferenced (accessors are redirected)
  ranges                  02000000 <pci 0x40000000> <arm-io 0x0c00200000> <0x200000>
  bus-range 0 8, dev-range 0 0xff, interrupt-base 0x40 (unused)
  msi-frame-index         2
  device-interrupt-parent <GIC AAPL,phandle>
/arm-io ranges            + child 0x20_0000_0000 -> phys 0, 64 GiB   (RAM alias for the frame)
/arm-io/gic reg[2]        <RAM alias + MSI frame PA>, 0x1000
```

- `AppleVirtualPlatformPCIE::configure` requires `#address-cells` 3 and `#size-cells` 2. It takes the
  64-bit PCI address at entry offset 4 as the bridge memory range. IOPCIFamily later resolves each BAR to
  CPU space through `IODTResolveAddressCell` and these `ranges`, so PCI `0x40000000` lands on
  `0x1c00200000`. If that translation failed, the BAR would get no mapping at all, never a RAM mapping.
- The RP1 controllers sit at `0x1c00200000` and `0x1c00300000`. That is firmware's outbound window
  (`WIN0`), the same one our Ethernet and `xhci_rp1` drivers use, not the Linux DT's `0x1f…`.
- `AppleARMGICv2::mapGICMemory` maps only `reg` indices 0 and 1, so a third entry is safe.

### What AppleVirtualPlatformPCIE::start needs

1. **ECAM mapping.** `start` maps `reg[0]` and keeps the VA at `this+192`.
2. **Interrupt parent.** `waitForMatchingService(propertyMatching("AAPL,phandle"))` with no timeout, so
   the phandle must be the GIC's.
3. **MSI controller.** `AppleVirtualPlatformPCIEMSIController::init` maps `gic.reg[msi-frame-index]` and reads
   `MSI_TYPER` at `+8`. **It panics unless bit 31 is set.** The frame is a page of kext `.rodata`
   (`malum_apple_usb_msi_frame`) with `TYPER = 0x80000000 | 1000 << 16 | 8`.
   `IOPCIMessagedInterruptController::init` only records the count and base; nothing touches the GIC until
   a device allocates an MSI, and ours have no MSI capability.

### Config space (`malum_apple_usb_cfg_*`)

The six accessors (`configRead32/16/8`, `configWrite32/16/8`) are leaf functions. Their first instruction
becomes a `b` to the emulator. The address decodes as `bus = space>>16 & 0xff`,
`dev = space>>11 & 0x1f`, `fn = space>>8 & 7`, `reg = (space>>16 & 0xf00) | offset`.

| BDF | Controller | BAR0 | INTx |
|---|---|---|---|
| 00:00.0 | xHCI0 (RP1 `0x1c00200000`) | 32-bit, 1 MiB | INTA → INTID 191 (RP1 IRQ 31 → MIP0 SPI 159) |
| 00:01.0 | xHCI1 (RP1 `0x1c00300000`) | 32-bit, 1 MiB | INTA → INTID 196 (RP1 IRQ 36 → MIP0 SPI 164) |

- **Identity:** vendor/device `1de4:0001` (RP1), class `0x0C0330`, header type 0, no capabilities, SBRN
  `0x30`, FLADJ `0x20`. Extended config space reads 0. Every other BDF reads all-ones.
- **Writable bits:** Command (memory, bus master, parity, SERR, INTx disable), cache line, latency, BAR0
  (`0xFFF00000`, which also makes BAR sizing work), interrupt line, and FLADJ.
- The 2 MiB window only fits the two BARs on the two controllers. If the configurator assigns them in the
  other order, the interrupt follows the BAR, not the BDF. A function whose BAR is not yet in the window gets
  no interrupt and is refused at start.
- The emulator is `apple_usb_bridge.hpp`, host-tested by `tests/apple_usb_driver.cpp`.

### Interrupts

The legacy route through `IOPCIBridge::resolveLegacyInterrupts` never reaches the vma2 resolver on this
platform, so the nub's `IOInterruptSpecifiers` stay empty and `AppleUSBXHCIPCI::start` fails to create its
interrupt source. The start hook therefore publishes INTA itself before Apple's `start` runs. It calls
`AppleVirtualPlatformPCIEInterruptResolver::setDeviceInterrupts(nullptr, nub, &intid, 1)` with INTID 191 or 196
for the controller behind that device's BAR. That function never reads `this`, and the build pins its
prologue so a different kernelcache fails the build instead of misbehaving. `resolvePCIInterrupt` is still
redirected (to `malum_apple_usb_resolve_irq`) for completeness. `AppleARMGICv2` uses the raw INTID as the
vector.

- **Phase 1 (`malum_usb=apple-poll`, polled):** a kext thread checks each controller every 1 ms. When
  `USBCMD.INTE` is set and interrupter 0's `IMAN` has both IP and IE set, it writes `GICD_ISPENDR` for that
  INTID. The key has to be `IMAN`: AppleUSBXHCI acknowledges `IMAN.IP` but leaves `USBSTS.EINT` set, and keying
  on EINT produced an interrupt storm. Apple's handler runs in real interrupt context.
- **Phase 2 (`malum_usb=apple`, MSI-X; from Pectin PR #19):** `rp1_msi.cpp` enables MSI-X on the RP1 endpoint
  once (shared with the 40-pin header driver), maps MIP0's 4 KiB message page through PCIe2 RC_BAR7, and routes
  each controller's event-ring lines (RP1 IRQs 31-34 and 36-39, one per interrupter, `MaxIntrs` <= 4) to one
  MIP0 vector each: 31 (INTID 191) and 36 (INTID 196). The lines are level-triggered (`MSIX_CFG.IACK_EN`):
  RP1 sends one message and holds the next until `IACK`, which the hook on `AppleUSBXHCI::interruptOccurred`
  writes after Apple's handler has drained the event rings. If a line is still high then, RP1 sends another
  message, so an event that arrives while the handler runs isn't lost. `malum_usb_level=0` goes back to edge
  messages (`IACK_EN` clear). The level route is from Pectin 4133f41 and hasn't run on Malum hardware. MIP0 unmasks the vector for the host and masks it for the VPU, and the EL2 SPI relay
  (`hvc 0x77770008`) learns the INTID. The start hook then republishes the nub's `IOInterruptSpecifiers` as
  `{intid, 0}` (edge) on top of what the resolver published, keeping its GIC reference.
  MSI-X is only used when the firmware FDT shows the matching wiring (`rp1_interrupts.hpp`: MIP0 node,
  PCIe2 `msi-parent` and `dma-ranges`, and each `usb@` node enabled, `snps,dwc3`, `dr_mode = "host"`,
  `interrupts = <31|36 IRQ_TYPE_EDGE_RISING>`). Any failure there, or in the hardware checks, leaves that
  controller polled. A watchdog stays behind as a safety net: if a controller's interrupter is still pending
  on two samples 50 ms apart, it pends the SPI by hand and logs the first time, so a broken route shows up
  as slow USB plus a log line instead of dead USB.

### DWC3 setup

`AppleUSBXHCIPCI` treats the controller as a plain xHCI, so the DWC3 globals must be set before Apple resets
it. The first instruction of `AppleUSBXHCIPCI::start` branches to `malum_apple_usb_xhcipci_start_hook`. The
first caller then does the one-time setup while any concurrent caller waits for it:
- RC_BAR4 inbound DMA on PCIe2, through `rp1::acquire()`, which discovers RP1 and programs the windows once
  under the RP1 configuration lock. PCI matching can run before or alongside the kext's own startup.
- Host mode, plus the `GSBUSCFG0/1` burst setup that `xhci_rp1` already uses (`xhci_handoff.hpp`, `probe`).
- The bounded handoff (`xhci_handoff.hpp`, from Pectin PR #19): refuse a controller that reads all-ones, is
  mid-reset or not ready; clear Run/Stop, INTE, HSEE and EWE; wait up to 20 ms for HCHalted; `HCRST`; wait up to
  500 ms for it and `CNR` to clear. Firmware leaves xHCI1 running (`USBSTS 0x18`), and AppleUSBXHCI cannot
  halt a controller it did not start. A controller must also advertise 64-bit addressing (`HCCPARAMS1.AC64`)
  and keep interrupter 0 inside its 64 KiB mapping.
- Interrupt routing (above), then the watchdog/poll thread.

A controller that fails any step stays offline: its start hook returns false, so `AppleUSBXHCIPCI::start`
fails without touching it. Before this, the hook always ran Apple's `start`.

The setup does not run from a config write, because the accessors can be called with the bridge's lock held.
The other Linux `snps,dwc3` quirks (`dis_rxdet_inp3`, park mode, `tx-thr-num-pkt`) are not applied yet.

### DMA addressing

RP1 masters reach host RAM only through RC_BAR4: bus `0x10_0000_0000` maps to host `0x0`. Every address
handed to the controller gets `| 0x10_0000_0000`:

| Kext | Hook | Used for |
|---|---|---|
| AppleUSBXHCI, IOUSBHostFamily | GOT `IODMACommand::OutputHost64` → `malum_apple_usb_output_host64` | transfer buffers |
| AppleUSBXHCI, AppleUSBXHCIPCI | GOT `IOMemoryDescriptor::getPhysicalAddress` → `…_get_physical_address` | rings, ERST, DCBAA |
| (virtual, no GOT slot) | `AppleUSBHostDMABufferMemoryDescriptor::getPhysicalSegment` → `…_dmabuf_segment_hook` | TRB pointers from `AppleUSBXHCITDPool::getTD`, DCBAA entries, scratchpad array |

The `getPhysicalSegment` hook adds the window only for plain lookups. Calls that pass `kIOMemoryMapperNone`
(`0x800`) or `_kIOMemorySourceSegment` (`0x2000`), such as IODMACommand's own walk and `performOperation`,
need the real CPU address and get it unchanged.

`IOMemoryMap::getPhysicalAddress` is left alone, because `AppleUSBXHCI::start` uses it on the register BAR.

### Cache coherency

BCM2712 PCIe is not cache-coherent; Apple's driver assumes it is. **On this kernel every cache maintenance
routine is a no-op:** `flush_dcache` is `dsb sy; ret`, `flush_dcache64` branches to it, and
`IOFlushProcessorCache` just calls `flush_dcache64`. `IOMemoryDescriptor::performOperation`, which
IODMACommand's `kNonCoherent` prepare and complete call, answers `kIOMemoryIncoherentIOStore` and
`kIOMemoryIncoherentIOFlush` with a bare `dsb sy`. Apple silicon is coherent, so none of it is needed there.
Here the kext does all maintenance itself with `dc civac` and `dc cvac`. The A76 data caches are physically tagged, so cleaning by any VA that maps a page
also covers the physical-aperture alias of that page.

1. **Controller structures.** Rings, contexts, DCBAA, ERST, scratchpads and the TD pool come from
   `AppleUSBHostDMABufferMemoryDescriptor::inTaskWithOptions`. That call always passes a physical mask, so xnu
   page-aligns the allocation and takes it from `kernel_map`. The wrapper (`…_dma_buffer`) cleans and
   invalidates the pages by VA, remaps them `kIOWriteCombineCache` (Normal non-cacheable) with
   `IOSetProcessorCacheMode`, and cleans and invalidates again. The first clean is the one that matters. The
   allocator zero-fills through a cacheable mapping. Without the clean, those dirty zero lines sit in L2/L3
   and are later evicted on top of whatever the driver and the controller wrote through the write-combine
   mapping. Seen before the fix: the DCBAA, device contexts, scratchpad and TD pool turning to zeros under a
   running controller, a different controller on each boot. EP0 transfers then never started (Transfer
   Event cc 27, Stopped - Length Invalid). Adding cache bits to the IOBMD options would not have worked: xnu
   applies them only to later `map()` calls, never to the `getBytesNoCopy()` address the driver uses.
   If a buffer is not page-granular or the remap fails, the wrapper now releases it and returns NULL
   (Pectin PR #19), so the allocation fails loudly instead of handing the controller a cacheable ring.
2. **Data buffers.** These are client memory, `createIOBuffer` and `inTaskWithPhysicalMask` buffers, and
   may also be mapped into user space, so they stay cacheable. The `setSpecification`, `prepare` and
   `complete` hooks force `kNonCoherent` and the flush flags on every USB command. `performOperation` is
   patched so that its two incoherent-IO ops do what xnu does on a non-coherent platform. The routine walks the
   descriptor's CPU-physical segments (`getPhysicalSegment` with `kIOMemoryMapperNone`). Each segment gets a
   clean (store, at `prepare`) or a clean and invalidate (flush, at `complete`), done 16K at a time through
   `ml_static_ptovirt` (`phystokv`). The flush at `complete` is what drops lines the CPU speculatively fetched
   while the device was writing an IN buffer. This applies to every non-coherent descriptor in the kernel,
   not just USB. A segment walk that hits a hole returns `kIOReturnIOError` rather than flushing part of the
   buffer. Belt and braces: `malum_apple_usb_output_host64` also cleans and invalidates each segment
   `prepare` generates before adding the DMA window.
3. **Ordering.** AppleUSBXHCI orders ring writes against the doorbell, and event reads against `IMAN`, with
   `dmb ish`. That barrier does not cover a PCIe master reading write-combine memory, which is why Linux uses
   `dmb oshst` there. The build widens all seven `dmb ish` in `ringDoorbell`, `primaryInterrupt`,
   `AppleUSBXHCIRequest::link`/`unlink`, `AppleUSBXHCIInterrupter::enable` and
   `AppleUSBXHCICommandRing::executeCommand` to `dmb sy`. On its own this did not fix enumeration; it is kept
   because a non-coherent PCIe master needs at least an outer-shareable barrier there.

## Patch table (`apple_usb_patches.py`)

Every site is looked up by symbol, and its current word is checked before it is rewritten. Re-applying the
patches to an already patched kernelcache is accepted.

| Site | Expected first word | Becomes |
|---|---|---|
| `AppleVirtualPlatformPCIE::config{Read,Write}{32,16,8}` | `bti c` | `b malum_apple_usb_cfg_*` |
| `…InterruptResolver::resolvePCIInterrupt` | `bti c` | `b malum_apple_usb_resolve_irq` |
| `IODMACommand::setSpecification` | `pacibsp` | `b …_setspec_hook` → `+4` |
| `IODMACommand::prepare` | `pacibsp` | `b …_prepare_hook` → `+4` |
| `IODMACommand::complete` | `ldr w8, [x0, #104]` | `b …_complete_hook` (replays it) → `+4` |
| `AppleUSBXHCIPCI::start` | `bti c` / `pacibsp` | `b …_xhcipci_start_hook` → `+4` |
| `AppleUSBHostDMABufferMemoryDescriptor::getPhysicalSegment` | `bti c` | `b …_dmabuf_segment_hook` → `+4` |
| `IOMemoryDescriptor::performOperation` (build checks ops 1/2 are still a bare `dsb sy`) | `pacibsp` | `b …_perfop_hook`: ops 1/2 → `…_incoherent_io`, others → `+4` |
| `dmb ish` in the six functions under Cache coherency (count checked per function) | `dmb ish` | `dmb sy` |
| GOT slots in the table above | the import's address | the wrapper's address |

`bti` and `pacibsp` are hints and do nothing on the Cortex-A76, so skipping them is safe.

## Reading a boot log

- `[MALUM-PI5] Stage 6: RP1 USB left to AppleUSBXHCIPCI` means the boot-arg was seen.
- `[MALUM-AUSB] 00:0x.0 cmd … bar0 0x40…` shows the configurator assigning BARs.
- `[MALUM-AUSB] Apple USB stack on RP1, MSI-X interrupts` (or `polled interrupts`), then both
  `xHCIn … DWC3 0x5533330b xHCI 0x0110, 4 interrupters -> INTID 19x (MSI-X edge); USBSTS … after reset` lines,
  means the one-time setup ran. `(polled)` there in `apple` mode means MSI-X was refused; the line before it
  says why (`firmware FDT does not show …` or `RP1 MSI-X setup refused`).
- `[MALUM-AUSB] xHCIn: firmware handoff failed …` means that controller was refused and Apple's driver did
  not start on it.
- `[MALUM-AUSB] 00:0x.0 INTA -> xHCIn INTID 19x (edge): 0` shows the start hook publishing the interrupt
  (`level` when polled).
- `[MALUM-AUSB] xHCIn: MSI-X did not deliver a pending event; kicking INTID …` means the watchdog had to step
  in: the MSI-X route is broken. USB still works, slowly; boot with `malum_usb=apple-poll` and report it.
- `[MALUM-AUSB] DMA buffer … -> write-combine: <status>` and `cannot share DMA buffer with RP1` appear only
  when a remap fails.
- `[MALUM-AUSB] t=3000ms xHCIn cmd … portsc …` gives each controller's state once devices have had time to
  enumerate, and again at 20 s. Its last field is `msi-rescues` (watchdog kicks, should be 0) or `pends`
  (polled interrupts delivered).
- With MSI-X, `ioreg -l -w0 | grep IOInterruptSpecifiers` should show `(<bf000000 00000000>)` and
  `(<c4000000 00000000>)` on the two xHCI nubs: INTIDs 191 and 196 with the edge flag word 0.
- `AppleUSBHostPort::enumerateDeviceComplete … enumerated <vid>/<pid>` means a device made it.
  `ioreg -p IOUSB -l` and `system_profiler SPUSBDataType` should list it.

A single Transfer Event with cc 27 on EP0 before the first successful enumeration is still normal: Apple's
recovery (Stop Endpoint, Evaluate Context, Set TR Dequeue) retries and succeeds. Repeated
`createDevice … 0xe00002bc` followed by `persistent enumeration failures` means DMA memory is not reaching
the controller. Check the cache maintenance first.

## Kernelcache facts (26B131 vma2, unslid)

- `AppleVirtualPlatformPCIE::start` 0xfffffe0008aab758, `::configure` 0xfffffe0008aabb98.
- Config accessors 0xfffffe0008aabd94 .. 0xfffffe0008aabec8.
- `resolvePCIInterrupt` 0xfffffe0008aa7d20.
- `AppleVirtualPlatformPCIEMSIController::init` 0xfffffe0008aac8fc.
- `IODMACommand::setSpecification` 0xfffffe000a73a688, `prepare` 0xfffffe000a73c03c,
  `complete` 0xfffffe000a73bd4c, `OutputHost64` 0xfffffe000a73dc5c.
- `AppleUSBXHCIPCI::start` 0xfffffe00098f62e8. `AppleUSBXHCI::start` 0xfffffe00098afbf4 keeps the DCBAA buffer
  at `+1688`, the device-context buffer at `+1696` and the scratchpad buffer at `+3760`, and fills DCBAA[0]
  and DCBAA[1..MaxSlots] once, before it sets `DCBAAP`. It never rewrites them.
- `AppleUSBXHCI::ringDoorbell` 0xfffffe00098bdb2c (its `dmb ish` at 0xfffffe00098bde24).
- `flush_dcache` 0xfffffe000a09908c (`dsb sy; ret`), `IOFlushProcessorCache` 0xfffffe000a6cd458.
- `IOMemoryDescriptor::performOperation` 0xfffffe000a745bb4: ops 1/2 at `+0x58` are `cmp w1, #2; b.ne; dsb sy;
  mov w0, #0`. Its vtable calls are `getLength` at slot 62 and `getPhysicalSegment` at slot 43, which
  `gen_vma2_kpi.py` resolves from `__ZTV25IOGeneralMemoryDescriptor`.

The build looks every address up by symbol, never by these constants.
