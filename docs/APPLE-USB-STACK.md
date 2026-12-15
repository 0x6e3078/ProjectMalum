# Apple's own USB stack on the Pi 5 (design)

Status: design. The facts below were checked statically against the 26B131 `vma2` kernelcache and the upstream
Raspberry Pi device trees. None of it has run on hardware yet.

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

## How AppleUSBXHCIPCI gets a PCI device

`vma2` is Apple's VM platform. In a VM, USB is a virtual xHCI controller on a generic ECAM PCIe host, driven by
`AppleVirtualPlatformPCIE` (`compatible = "pcie,vmapple1"`). We reuse that bridge as-is and replace only what
it reads from config space.

### The DT node (from the stock vma2 DeviceTree)

```
/arm-io/pcie  compatible 'pcie,vmapple1'  device_type 'pci'
  reg                     ECAM window (mapped by start(); VA kept at this+192)
  ranges                  02000000 <pci> <arm-io> <size>
  bus-range               0 8
  interrupt-base          0x40
  msi-frame-index         2      (index into the GIC node's reg)
  device-interrupt-parent 0x39   (AAPL,phandle of /arm-io/gic; same phandle in our image)
```

`malum_pack.py` currently drops this node. We keep it and rewrite it.

### What AppleVirtualPlatformPCIE::start needs

1. **ECAM mapping.** `start` maps `reg[0]` (`mapDeviceMemoryWithIndex(0)`) and stores the VA at `this+192`.
2. **Interrupt parent.** It reads `device-interrupt-parent`, then calls
   `waitForMatchingService(propertyMatching("AAPL,phandle"), -1)`. That wait has no timeout, so a wrong phandle
   hangs boot forever.
3. **MSI controller.** `AppleVirtualPlatformPCIEMSIController::init(gic, msi-frame-index)`:
   - reads `InterruptControllerName` from the GIC nub and calls `lookUpInterruptController`;
   - maps `gic.reg[msi-frame-index]`; the doorbell is `PA + 0x40`;
   - reads `MSI_TYPER` at frame `+8`. **Bit 31 must be set or it panics.** `count = TYPER & 0x1fff` and
     `base = (TYPER >> 16) & 0x1fff` go to `IOPCIMessagedInterruptController::init`.

   The Pi's GIC-400 has no v2m frame. We point `gic.reg[2]` at a reserved RAM page holding a valid `TYPER`.
   Nothing ever rings that doorbell, because our functions advertise INTx only.
4. **Vendor capability probe.** `findPCICapability(bridgeSpace, 9)` is optional. We expose no vendor capability.

### Config space accessors

All six are leaf functions of the same shape (0x8aabd94..0x8aabef8):

```
addr = ECAM(this+192) + ((space>>8 & 0xffff) << 12 | (space>>16 & 0xf00) | reg)
```

They are `configRead32/16/8` and `configWrite32/16/8`, each a single load or store. We patch the second
instruction of each into a `b` to our emulator (`malum-kext/pcie_emul.cpp`). The emulator decodes
`bus = space>>16 & 0xff`, `dev = space>>11 & 0x1f`, `fn = space>>8 & 7`, and the register.

Functions presented:

| BDF | Device | BAR0 (32-bit MMIO, 1 MiB) | INTx | Real IRQ (later) |
|---|---|---|---|---|
| 00:00.0 | xHCI0 (RP1 `0x1f00200000`) | assigned by IOPCIConfigurator | INTA | RP1 IRQ 31 → MIP0 → SPI 159 = INTID 191 |
| 00:01.0 | xHCI1 (RP1 `0x1f00300000`) | assigned | INTA | RP1 IRQ 36 → MIP0 → SPI 164 = INTID 196 |

- **Identity:** vendor `0x1de4` (Raspberry Pi), class `0x0C0330`, header type 0, no capabilities, SBRN `0x30`
  at `0x60`, FLADJ `0x20` at `0x61`. Extended config space reads as 0.
- **BAR ranges:** the bridge `ranges` window is exactly 2 MiB, mapping PCI `0x40000000` to arm-io `0x0f00200000`
  (phys `0x1f00200000`). The two 1 MiB BARs can only land on the two controllers.
- **BAR swap:** if the configurator swaps them, the IRQ mapping follows the BAR the configurator wrote, not the
  BDF.

### Interrupts

`AppleVirtualPlatformPCIEInterruptResolver::resolvePCIInterrupt` normally returns `interrupt-base + index`.
We patch it to return INTID 191 or 196, chosen from the function's assigned BAR. The two RP1 lines are not
adjacent, so `interrupt-base` plus an index can't express them.

AppleARMGICv2 uses the raw INTID as the vector: `getVectorNumberFromIAR = IAR & 0x3ff`, and
`enableVector` sets `ISENABLER[vec/32]`.

- **Phase 1 (polled):** a kext thread checks each controller's `USBSTS.EINT` about every 1 ms. When it is
  set, the thread writes `GICD_ISPENDR` for that INTID. Apple's handler runs in real interrupt context and
  clears the condition itself.
- **Phase 2 (real IRQs):** program RP1's MSI-X entry and `MSIX_CFG` for IRQs 31 and 36 to MIP0's doorbell,
  bring MIP0 up (SPI 128 + n, edge), and delete the poll thread. The DT and the resolver stay the same.

### DMA

RP1 masters reach host RAM only through RC_BAR4: bus `0x10_0000_0000` maps to host `0x0`. So every address
Apple's driver hands the controller needs `| 0x10_0000_0000`. `IOMemoryMap::getPhysicalAddress` must not get
the offset, because AppleUSBXHCI::start uses it on the register BAR.

| Kext | GOT import to wrap | Used for |
|---|---|---|
| AppleUSBXHCI | `IODMACommand::OutputHost64` | transfer buffers |
| AppleUSBXHCI | `IOMemoryDescriptor::getPhysicalAddress` | reset (DCBAA, scratchpads), interrupter ERST, command ring, input contexts |
| AppleUSBXHCIPCI | `IOMemoryDescriptor::getPhysicalAddress` | TR/AR reset paths, parking command ring |
| IOUSBHostFamily | `IODMACommand::OutputHost64` | transfer buffers |

Each wrapper is `orr x0|x1, #0x1000000000` plus a tail call.

### Cache coherency (open risk)

BCM2712 PCIe is not cache-coherent: no `dma-coherent` in bcm2712.dtsi or rp1.dtsi, and our own drivers keep
their rings uncached. Apple's driver assumes coherent DMA.

1. **Controller structures** (rings, contexts, DCBAA, ERST) are allocated through
   `IOBufferMemoryDescriptor::inTaskWithPhysicalMask` and `AppleUSBHostDMABufferMemoryDescriptor::inTaskWithOptions`.
   We wrap both GOT imports to add a non-cacheable mode, `kIOMapWriteCombineCache`.
2. **Client data buffers** come from arbitrary memory. xnu's `IODMACommand` does
   `performOperation(kIOMemoryIncoherentIOStore/Flush)` in `prepare`/`complete` only when the mapping type is
   exactly `kNonCoherent`. We force that type on the USB DMA commands, which is to be verified on hardware.

### DWC3 setup that Apple's generic driver won't do

`AppleUSBXHCIPCI` treats the controller as a plain xHCI. Before it is first enabled, our kext must do the
DWC3 global setup that Linux does for `snps,dwc3` on RP1:
- host mode;
- `axi-pipe-limit 8`, `dis_rxdet_inp3`, `enhanced-nak-fs`;
- park mode disabled for SS, HS and FS/LS;
- `tx-max-burst 8`, `tx-thr-num-pkt 2`.

Our kext may start after IOKit matching has already reached the PCIe bridge, so this runs lazily from the
config emulator. The trigger is the first write that sets Memory Space Enable on a function. The same hook
makes sure the RC_BAR4 inbound window exists, which is idempotent.

### Selecting the stack

The boot-arg `malum_usb=apple` enables the DT node and the patches. Without it, the existing `xhci_rp1.cpp`
path stays the default until the Apple path has been proven on hardware.

## Kernelcache facts (26B131 vma2, unslid)

- `AppleVirtualPlatformPCIE::start` is at 0xfffffe0008aab758.
- The config accessors are at 0xfffffe0008aabd94 (configRead32), 0xfffffe0008aabdc8 (ECAM address helper),
  0xfffffe0008aabdf8 (configWrite32), 0xfffffe0008aabe2c (configRead16), 0xfffffe0008aabe60 (configWrite16),
  0xfffffe0008aabe94 (configRead8) and 0xfffffe0008aabec8 (configWrite8).
- `AppleVirtualPlatformPCIEInterruptResolver::resolvePCIInterrupt` is at 0xfffffe0008aa7d20.
- `AppleVirtualPlatformPCIEMSIController::init` is at 0xfffffe0008aac8fc.
- `IODMACommand::OutputHost64` is at 0xfffffe000a73dc5c.

The build looks every address up by symbol name, never by these constants.
