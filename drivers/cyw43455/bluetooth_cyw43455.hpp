#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
/* Raspberry Pi 5 (BCM2712) onboard Bluetooth (Broadcom/Infineon CYW43455)
 * H4 UART driver for macOS 27.2.1.
 *
 * On unless `malum_bt=0`, and only when the image carries BCM4345C0.hcd (drivers/cyw43455/radio_firmware.py),
 * which Stage-1 copies to reserved boot RAM (`0x42ef0000`).
 *
 * Works with stock unmodified macOS userspace (/usr/sbin/bluetoothd, /usr/sbin/BlueTool,
 * IOSerialFamily.kext):
 *   - Per-process kern.hv_vmm_present hook returning 0 only for bluetoothd
 *   - BCM2712 pinctrl (C0 & D0 stepping auto-detect), gio BT_ON power sequencing, uarta (16550A)
 *   - External BCM4345C0.hcd firmware download, unique BD_ADDR programming, 3 Mbps H4 link
 *   - Native IORS232SerialStreamSync ("BLTH" -> /dev/cu.BLTH) with BlueTool version-probe shim
 */

namespace malum::bt {

bool enabled() noexcept;
bool register_bluetooth() noexcept;

} // namespace malum::bt
