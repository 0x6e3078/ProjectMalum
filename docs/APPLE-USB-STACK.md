# Apple's own USB stack on the Pi 5

Status: implemented (`malum-kext/apple_usb.cpp`, `apple_usb_patches.py`, `apple_usb_dt.py`). Builds and patches
the 26B131 `vma2` kernelcache cleanly. **Not yet run on hardware.** Everything below was checked statically
against that kernelcache, xnu and IOPCIFamily source, and the upstream Raspberry Pi device trees.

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
make_image.py ...                                   # as usual
apple_usb_dt.py in.raw out.raw --layout B/apple_usb.json
```

`--apple-usb` applies the kernelcache patches and writes the MSI frame address to `apple_usb.json`.
`apple_usb_dt.py` adds the DT state and the boot-arg `malum_usb=apple`. That boot-arg keeps `xhci_rp1` off
the controllers. Without the DT node, `AppleVirtualPlatformPCIE` never matches and none of the patched code
runs.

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
   (`ravyn_apple_usb_msi_frame`) with `TYPER = 0x80000000 | 1000 << 16 | 8`.
   `IOPCIMessagedInterruptController::init` only records the count and base; nothing touches the GIC until
   a device allocates an MSI, and ours have no MSI capability.

### Config space (`ravyn_apple_usb_cfg_*`)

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
  other order, the interrupt follows the BAR, not the BDF.

### Interrupts

`IOPCIBridge::resolveLegacyInterrupts` calls `resolvePCIInterrupt(provider, deviceNum, pin, &irq)`. Our
replacement returns INTID 191 or 196 for the controller behind that device's BAR. `AppleARMGICv2` uses the raw
INTID as the vector.

- **Phase 1 (now, polled):** `AppleUSBXHCIPCI::start` starts a kext thread. Every 1 ms it checks each
  controller's `USBCMD.INTE` and `USBSTS.EINT`. When both are set, it writes `GICD_ISPENDR` for that INTID.
  Apple's handler then runs in real interrupt context and clears the condition itself.
- **Phase 2:** program RP1's MSI-X and `MSIX_CFG` for IRQs 31 and 36 to MIP0, bring MIP0 up (SPI 128 + n,
  edge), and drop the thread. The DT and the resolver stay as they are.

### DWC3 setup

`AppleUSBXHCIPCI` treats the controller as a plain xHCI, so the DWC3 globals must be set before Apple resets
it. The first instruction of `AppleUSBXHCIPCI::start` branches to `ravyn_apple_usb_xhcipci_start_hook`. The
first caller then does the one-time setup while any concurrent caller waits for it:
- RC_BAR4 inbound DMA on PCIe2. This is idempotent, and the Ethernet driver may not have run yet.
- Host mode, plus the `GSBUSCFG0/1` burst setup that `xhci_rp1` already uses.
- Starting the poll thread.

The setup does not run from a config write, because the accessors can be called with the bridge's lock held.
The other Linux `snps,dwc3` quirks (`dis_rxdet_inp3`, park mode, `tx-thr-num-pkt`) are not applied yet.

### DMA addressing

RP1 masters reach host RAM only through RC_BAR4: bus `0x10_0000_0000` maps to host `0x0`. Every address
handed to the controller gets `| 0x10_0000_0000`:

| Kext | GOT import → wrapper | Used for |
|---|---|---|
| AppleUSBXHCI, IOUSBHostFamily | `IODMACommand::OutputHost64` → `ravyn_apple_usb_output_host64` | transfer buffers |
| AppleUSBXHCI, AppleUSBXHCIPCI | `IOMemoryDescriptor::getPhysicalAddress` → `…_get_physical_address` | rings, contexts, DCBAA, ERST |

`IOMemoryMap::getPhysicalAddress` is left alone, because `AppleUSBXHCI::start` uses it on the register BAR.

### Cache coherency

BCM2712 PCIe is not cache-coherent; Apple's driver assumes it is.

1. **Controller structures.** Rings, contexts, DCBAA, ERST and scratchpads come from
   `AppleUSBHostDMABufferMemoryDescriptor::inTaskWithOptions`. That call always passes a physical mask, so xnu
   page-aligns the allocation and takes it from `kernel_map`. The wrapper (`…_dma_buffer`) flushes the pages,
   remaps them `kIOWriteCombineCache` (Normal non-cacheable) with `IOSetProcessorCacheMode`, and flushes
   again. Adding cache bits to the IOBMD options would not have worked: xnu applies them only to later
   `map()` calls, never to the `getBytesNoCopy()` address the driver uses.
2. **Data buffers.** These are client memory, `createIOBuffer` and `inTaskWithPhysicalMask` buffers, and
   may also be mapped into user space, so they stay cacheable. xnu cleans and invalidates them in
   `IODMACommand::prepare` and `complete`, but only when the command's mapping type is `kNonCoherent`.
   `setSpecification` (unexported; the common first call of both `SegmentOptions` entry points) is hooked to
   force that type whenever the segment function is our `OutputHost64` wrapper, which means only USB DMA
   commands. `prepare` and `complete` are hooked to force `flushCache` and `invalidateCache` on for those
   commands. The build checks that this kernelcache keeps `fOutSeg` at `+80`.

## Patch table (`apple_usb_patches.py`)

Every site is looked up by symbol, and its current word is checked before it is rewritten. Re-applying the
patches to an already patched kernelcache is accepted.

| Site | Expected first word | Becomes |
|---|---|---|
| `AppleVirtualPlatformPCIE::config{Read,Write}{32,16,8}` | `bti c` | `b ravyn_apple_usb_cfg_*` |
| `…InterruptResolver::resolvePCIInterrupt` | `bti c` | `b ravyn_apple_usb_resolve_irq` |
| `IODMACommand::setSpecification` | `pacibsp` | `b …_setspec_hook` → `+4` |
| `IODMACommand::prepare` | `pacibsp` | `b …_prepare_hook` → `+4` |
| `IODMACommand::complete` | `ldr w8, [x0, #104]` | `b …_complete_hook` (replays it) → `+4` |
| `AppleUSBXHCIPCI::start` | `bti c` / `pacibsp` | `b …_xhcipci_start_hook` → `+4` |
| GOT slots in the table above | the import's address | the wrapper's address |

`bti` and `pacibsp` are hints and do nothing on the Cortex-A76, so skipping them is safe.

## First hardware run: what to look for

- `[RAVYN-PI5] Stage 6: RP1 USB left to AppleUSBXHCIPCI` means the boot-arg was seen.
- `[RAVYN-AUSB] 00:0x.0 cmd … bar0 0x40…` shows the configurator assigning BARs.
- `[RAVYN-AUSB] 00:0x.0 INTA -> xHCIn INTID 19x` shows the resolver.
- `[RAVYN-AUSB] Apple USB stack on RP1`, then both `xHCIn … DWC3 0x5533330b` lines, means the start hook
  ran.
- `[RAVYN-AUSB] DMA buffer … -> write-combine: 0` means the ring remap worked. Any non-zero status there
  is the first thing to chase.
- `ioreg -p IOUSB -l` should list the devices.

Likely failure points, in order: the IOPCIFamily configurator rejecting the bridge range,
`IOSetProcessorCacheMode` on `kernel_map` pages, and AppleUSBXHCI refusing legacy INTx.

## Kernelcache facts (26B131 vma2, unslid)

- `AppleVirtualPlatformPCIE::start` 0xfffffe0008aab758, `::configure` 0xfffffe0008aabb98.
- Config accessors 0xfffffe0008aabd94 .. 0xfffffe0008aabec8.
- `resolvePCIInterrupt` 0xfffffe0008aa7d20.
- `AppleVirtualPlatformPCIEMSIController::init` 0xfffffe0008aac8fc.
- `IODMACommand::setSpecification` 0xfffffe000a73a688, `prepare` 0xfffffe000a73c03c,
  `complete` 0xfffffe000a73bd4c, `OutputHost64` 0xfffffe000a73dc5c.
- `AppleUSBXHCIPCI::start` 0xfffffe00098f62e8.

The build looks every address up by symbol, never by these constants.
