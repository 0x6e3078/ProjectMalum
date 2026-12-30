# Wake on LAN

With `malum_wol=1` in `cmdline.txt` on the BOOT partition, a Pi that macOS has shut down can be started from another
computer in the same network, with an ordinary magic packet. It is off by default. Without the word, a shutdown is what it
always was.

The Pi is not really off then:

- It keeps running, so it uses more power than a Pi that is off.
- "Shut Down" sends it through the firmware's start once. A screen may light up for a moment, and the Pi doesn't hear
  packets until that is done.
- The green light of a Pi 5 blinks briefly every three seconds while it listens.
- The fan stays as the firmware left it.
- An NVMe drive counts one more unsafe shutdown and one more power cycle each time (`smartctl -a` shows both). macOS has
  shut it down properly before; the firmware then gives it power again for the listener, and nobody tells it when that
  ends. Nothing reads or writes it in between.

Any of these starts it:

- a magic packet for the address of its own Ethernet port: six bytes `ff`, then the address 16 times. It can be sent to
  everybody or to the Pi itself, over UDP to any port or as a raw frame of type `0x0842`. Packets for other computers do
  nothing. A SecureOn password isn't looked at.
- a short press of the power button.

A long press turns the Pi off for good, and so does cutting the power. After that no packet starts it.

Every shutdown listens, also `shutdown -h` in Terminal. A restart is an ordinary restart, and so is one after a
kernel panic. It needs a network cable; Wi-Fi can't do it. If the cable is pulled and comes back, the Pi goes on listening.
If the Ethernet port or the power button can't be used, the Pi turns off.

"Wake for network access" in System Settings > Energy switches it off for as long as you like: "Shut Down" then turns the Pi
off as it does without `malum_wol`, and no packet starts it. Without `malum_wol=1` the switch doesn't turn Wake on LAN on.

The address is in System Settings > Network > Ethernet > Details > Hardware. From another Mac or a PC, any Wake on LAN
program works. The serial console says what happens:

```
[WOL] macOS has shut down. Listening instead of starting it
[WOL] link 1000
[WOL] listening 0 s, link 1000, frames 0, receiver restarts 0, C 45
[WOL] magic packet for this Pi: starting
```

How it works: once every disk is flushed and every driver has stopped, the kernel extension
([`wake_on_lan_pi5.cpp`](../boards/raspberry-pi-5/kext/wake_on_lan_pi5.cpp)) leaves a note with the address in RAM and
asks for a restart instead of a power-off. The firmware resets the whole board and loads the kernel image. Its first stage finds the
note, erases it and listens with one core ([`stage1_wol.c`](../boards/raspberry-pi-5/boot/stage1_wol.c)) instead of starting macOS. Waking up is one more full restart,
so macOS always starts from a clean state.

## Tested

On 29 December 2026, on a Pi 5 with 8 GB that loads its kernel over the network, with macOS on an NVMe drive:

| What | Result |
| --- | --- |
| Shutdown until it listens | 40 to 42 s, three times |
| Three packets for another address | received, and it kept listening |
| Three UDP packets to everybody for its own address | it started at once, `ssh` answered at most 101 s later |
| Short press | it started, `ssh` answered at most 104 s later |
| Long press (6.5 s) | off: no link and nothing on the serial line. The next short press was an ordinary start |
| Ordinary restart | didn't listen |
| Shutdown without `malum_wol` | off, as before |
| Power while listening | 4.06 W on the 12 rails that the Pi's power chip measures |
| Chip temperature while listening | 31 to 33 °C, over about 3 minutes in all |
| NVMe drive's counters | per round 2 power cycles and 1 unsafe shutdown; an ordinary restart 1 and 0 |

`ssh` was only tried every few seconds, so the Pi was ready a little earlier than these times.

On 30 December 2026 the same Pi did it again with the newer PCIe start-up code, and this time with the switch too:

| What | Result |
| --- | --- |
| Shutdown until it listens | 40 s |
| Magic packet, short press | it started, `ssh` answered at most 110 s and 103 s later |
| "Wake for network access" off, then a shutdown | off: no link and nothing on the serial line. A short press was an ordinary start |
| The switch back on, then a shutdown | listening after 40 s, and a magic packet started it |
| Ordinary restart, and a restart without `malum_wol` | didn't listen |

Not measured: the power at the plug (what runs on 5 V directly, like an NVMe drive on a HAT, isn't in the 4.06 W), and what
the Pi uses when it is idle or off. That Pi's `config.txt` holds the CPU at 3100 MHz, also while it listens; other settings
will give another number. Nobody was in the room, so the screen, the green light and the fan haven't been looked at. Not
tried: a cable pulled while it listens, hours of listening, a start from an SD card or straight from the NVMe drive, other
Pi 5 models. Raw `0x0842` frames only ran in QEMU.
