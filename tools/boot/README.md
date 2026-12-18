# malum-boot

Find, inspect, mount or unmount a volume named `BOOT` on a Raspberry Pi 5 running Project Malum. Run the commands on the board, in Terminal or over SSH. Building or starting Malum does not install this optional tool.

## Find a drive

Run these read-only commands from the repository root without setup or administrator access:

```sh
tools/boot/malum-boot list
tools/boot/malum-boot status
```

`list` shows eligible drives with their disk and partition identifiers, connection type, capacity, model and mount state. `status` shows the selected volume's UUIDs and current mount point. `BOOT` normally stays unmounted after startup.

| Command | Selection |
| --- | --- |
| `malum-boot status` | `BOOT` on the drive backing the running macOS installation |
| `malum-boot status disk7` | `BOOT` on the specified physical drive |
| `malum-boot status disk7s3` | That specific partition, after checking it is `BOOT` |

The tool looks for a FAT32 volume named `BOOT` with the EFI System Partition type on a physical GPT drive. With no selector, it follows the running system's APFS physical store and stops if it cannot uniquely identify one drive.

## Optional passwordless access

**Only grant access to someone you trust with boot files on every eligible drive.**

```sh
cd tools/boot
sudo ./setup.sh install "$(id -un)"
```

Setup installs:
- `/usr/local/bin/malum-boot` (symlink to helper)
- `/usr/local/libexec/malum-boot` (root-owned copy)
- `/private/etc/sudoers.d/malum-boot` (scoped `NOPASSWD` rule for `mount`/`unmount` with optional `diskN[sM]`)

## Mount and unmount

```sh
malum-boot mount
# Update boot files (or stage a tryboot update) and verify before unmounting.
cd "$HOME"
malum-boot unmount
```

Always confirm `BOOT` is unmounted before restarting.

## Remove access

```sh
cd tools/boot
sudo ./setup.sh uninstall
```
