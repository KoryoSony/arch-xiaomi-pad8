# Xiaomi Pad 8 dual boot: HyperOS + Arch Linux

## Design

| Partition (active slot X) | Holds | Changed by |
|---|---|---|
| `boot_X` | **our GKI kernel** (`out/boot-dualboot.img`), command line `rdinit=/yupei-init ...`; HyperOS runs on it too | `install.sh` |
| `init_boot_X` | HyperOS's init_boot (Magisk-patched when `out/init_boot-magisk.img` exists) **plus `/yupei-init`** (`tools/yupei-dispatch.c`) | `install.sh` |
| `recovery_a`, `recovery_b` | **Linux first-stage ramdisk only** (`out/recovery.img`: `/yupei-linux-init`, `/yupei-dualboot` marker, first-stage modules), no kernel | `install.sh`, the HyperOS module, Linux itself |
| `vendor_boot`, `dtbo`, `vbmeta`, `super` | HyperOS, stock | HyperOS updates only |
| `userdata` (#34, LUN 0) | HyperOS `/data`, shrunk to 44 GiB | `install.sh` (sgdisk in TWRP) |
| `arch` (#35, LUN 0) | Linux root file system (ext4) | `install.sh` |

How this bootloader behaves (found the hard way):

- It refuses recovery images that contain a kernel. Kernel and command line
  always come from `boot_X`, for recovery boots too.
- Ramdisks are concatenated: `vendor_boot`, then `recovery` (recovery boots
  only), then `init_boot` last, whose `/init` therefore wins. Hence
  `rdinit=/yupei-init`: the dispatcher starts `/yupei-linux-init` when the
  recovery ramdisk's `/yupei-dualboot` marker is present, else Android's
  `/init`.
- `/yupei-init` must be inside init_boot's own cpio archive; a second archive
  appended after it is ignored.
- A failed boot marks the slot unbootable after a few tries:
  `fastboot set_active a` resets it. Never `qbootctl -s` (it once swapped the
  slots' GPT type GUIDs; only re-flashing `gpt_both*.bin` fixed that).

The A/B slots are **never switched** for dual boot; `qbootctl` is a wrapper
that refuses `-s`/`-u`.

## Switching

| From | To | How |
|---|---|---|
| off | HyperOS | Power |
| off | Linux | Power + Volume Up (recovery key combination) |
| HyperOS | Linux | `adb reboot recovery`; with root, the Magisk/KernelSU module's Action button (`out/yupei-dualboot-module.zip`) or `su -c boot-linux`; or power off, then Power + Volume Up |
| Linux | HyperOS | Quick settings: **Restart to HyperOS** (`/usr/lib/yupei/reboot-android`) |
| Linux | Linux | Any restart: `yupei-dualboot.service` makes `recovery` the default reboot argument |

## Robustness

- **HyperOS updates** install stock `boot`, `init_boot` and `recovery` into
  the other slot and switch to it. Linux cannot start from that slot until
  `dualboot/install.sh` is run again, with Linux rebuilt for the new ROM
  (`config.sh`): our kernel must match the new vendor modules, so nothing
  writes it automatically. The HyperOS module restores Linux to both
  recovery partitions and posts a notification when the running slot's
  `boot` has no dual-boot kernel. **Turn off automatic HyperOS updates.**
- **misc `boot-recovery` command** (HyperOS factory reset or a failed update):
  the bootloader would start recovery, i.e. Linux, on every boot. Linux
  clears that command at boot, so the next restart reaches HyperOS. A factory
  reset from HyperOS's settings therefore does not wipe anything; use
  `fastboot erase userdata && fastboot erase metadata` instead.
- **Boot counting**: Linux marks the running slot successful
  (`qbootctl -m`), so recovery boots never use up the slot's retries.
- **Kernel vs firmware**: firmware partitions (modem, dsp, bluetooth) and the
  DTB come from the active slot.
- **Debug kernel**: `out/boot-dualboot-debug.img` (`yupei.debug`) shows the
  boot log and waits for the USB telnet shell (`touch /run/continue`) before
  starting Linux. Never leave it in `boot_X`.

## Install / remove

```sh
ROOT_PARTLABEL=arch ./build.sh all <stock ROM dir or .tgz>   # in the build container
dualboot/mk-module.sh                                        # optional HyperOS module
dualboot/install.sh        # tablet in fastboot; ERASES HyperOS data on first install
dualboot/uninstall.sh      # back to HyperOS only (erases data again)
```

Only the first `install.sh` (the one that creates `arch`) erases HyperOS data.
A re-run keeps HyperOS data but rewrites `arch` and both recovery slots: back
up Linux files first.
