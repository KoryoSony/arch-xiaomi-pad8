# Porting notes: Xiaomi Pad 8 (`yupei`)

## What Xiaomi published

| Repo (MiCode, branch `yupei-w-oss`) | Contents | Used here |
|---|---|---|
| `Xiaomi_Kernel_OpenSource` | Linux 6.6.57 Android GKI tree + Qualcomm `sun` platform (`yupei.bzl` → `sun.bzl`) | Builds our kernel `Image` and GKI modules |
| `kernel_devicetree` | `sun`/SM87xx device trees | Not needed: the stock DTB in `vendor_boot` is reused |
| `vendor_opensource_display-drivers`, `vendor_qcom_opensource_{audio,camera,data}-kernel`, `vendor_qcom_opensource_wlan`, `vendor_xiaomi_proprietary_touch-driver`, `*-devicetree` | Out-of-tree vendor modules | Not rebuilt; reference for debugging |

**There is no GPU (KGSL) kernel source**, and the kernel tree itself is incomplete:

- `drivers/misc/hwid/` (`CONFIG_MI_HARDWARE_ID`): not published, but sourced by `drivers/misc/Kconfig`.
- `drivers/power/supply/mca` and `include/linux/mca` are dangling symlinks into
  `vendor/xiaomi/proprietary/mca` (Xiaomi's charging stack, `CONFIG_XM_POWER_SUPPLY`).
  `drivers/usb/dwc3/dwc3-msm-core.c` includes those headers.
- `arch/arm64/boot/dts/vendor` is a symlink to a separate checkout.

So the vendor module set **cannot** be rebuilt from source. `kernel/build-kernel.sh`
stubs these paths so that `gki_defconfig` configures, which is all we need.

## Boot chain (header v4, A/B)

```
ABL ── boot.img        ← ours: kernel Image + cmdline
   ├── init_boot.img   ← ours: ramdisk with /init (busybox) → switch_root
   ├── vendor_boot.img ← stock: DTB, vendor ramdisk (first-stage .ko + modules.load), bootconfig
   ├── dtbo.img        ← stock
   └── vbmeta.img      ← stock, kept unchanged
userdata               ← ext4 Arch rootfs (fastboot-flashed sparse image)
super (vendor_dlkm, vendor) ← untouched; contents copied into the rootfs at build time
modem / dsp / bluetooth     ← mounted read-only at boot for remoteproc firmware
```

The bootloader concatenates the vendor ramdisk and our ramdisk, so `/init` finds
the stock first-stage modules (UFS, clocks, regulators, USB) in `/lib/modules`.

## Why the kernel config is so constrained

The device's vendor modules are Xiaomi prebuilts compiled against the stock GKI
with `CONFIG_MODVERSIONS=y`. Our `Image` must export every symbol they use with
an identical CRC. Any option that changes an exported struct layout breaks that.
`tools/check-kmi.py` reads every stock `.ko`'s `__versions` table, compares it with
our `Module.symvers` and stops `./build.sh all` on any mismatch.

GKI lacks several things systemd and udev need. The ones that are layout-neutral
are enabled in `kernel/yupei-linux.fragment` (`DEVTMPFS`, `FHANDLE`, tmpfs ACL/xattr,
`AUTOFS`, `AF_ALG`). The rest stay off. User namespaces, SysV IPC and nftables are
therefore unavailable. This is checked by resolving the real Kconfig graph:
all fragment options survive `olddefconfig` on top of `gki_defconfig`.

The `-w-` branch follows HyperOS 3 / Android 16. The stock device kernel may be
a newer GKI sublevel than 6.6.57. If `check-kmi.py` reports CRC mismatches, the
published source lags the shipped firmware. Use a fastboot ROM that matches the
source release, or the GKI `Image` from that ROM's `boot.img` plus a custom ramdisk
(that avoids the rebuild but loses `DEVTMPFS`/`FHANDLE`, which systemd needs).

## Bring-up order

1. `./flash.sh --test` RAM-boots only the kernel: Xiaomi's bootloader ignores
   the ramdisk in a `fastboot boot` image and uses the flashed `init_boot` instead.
   A USB debug shell requires an Arch `init_boot` built with `yupei.debug`.
2. Flash, boot to systemd, SSH over USB.
3. `systemctl status systemd-modules-load`: which vendor modules fail and why
   (`dmesg | grep -iE 'disagrees|unknown symbol|firmware'`).
4. Display: `msm_drm` from `vendor_dlkm` is a downstream SDE KMS driver. Try
   `DESKTOP=sway` with `WLR_RENDERER=pixman sway` (kmscube is not packaged for ALARM).
5. GPU: KGSL, not msm DRM. Mesa's Turnip has a KGSL backend
   (`-Dfreedreno-kmds=kgsl`), but Arch's mesa is not built with it, and Adreno 8xx
   support must be verified. Expect software rendering first.
6. Wi-Fi (`qca_cld3` + `cnss2`, PCIe): firmware from the modem partition and
   `/usr/lib/firmware/wlan`. Android's `cnss-daemon` is not present, so features
   that rely on it may not work.
7. Audio: AudioReach/AGM/PAL userspace is proprietary. No ALSA UCM exists. Unsupported.
8. Suspend: masked until runtime PM of all blocks is understood.

## Debugging without a serial console

- Add `yupei.debug` to `EXTRA_CMDLINE` when running `tools/mkimages.sh`. The
  initramfs then starts the USB shell and waits for `touch /run/continue`.
- If the device reboots before USB is up, check `pstore`/ramoops after the next boot:
  `mount -t pstore pstore /sys/fs/pstore`.

## Lessons from bring-up

These are the things that broke the first boots of yupei, in order:

1. **Kernel source**: the device runs Google's GKI, not a Xiaomi build. Find
   the tag from the `-g<sha>` in the stock version string (OS4.0.5.0:
   `android15-6.6-2026-01_r37`). Xiaomi's vendor modules (built at 6.6.57)
   load on it unchanged: all 852 pass `check-kmi.py`.
2. **vbmeta**: Xiaomi's OS4 bootloader *rejects* boot images ("Failed to
   load/authenticate boot image") when vbmeta is flashed with verification
   disabled. Keep the stock vbmeta; unlocked, it accepts unsigned images.
3. **`fastboot boot` ignores its ramdisk**: the bootloader always takes the
   ramdisk from the `init_boot` partition. RAM-booting a test image only
   swaps the kernel (it booted HyperOS on our kernel).
4. **Ramdisk compression**: the vendor ramdisk is lz4-legacy, so ours must be
   too. A gzip segment after it is silently not unpacked.
5. **Module loading**: `modules.load` is not dependency-ordered. Load each
   module's `modules.dep` closure (deepest first) and `softdep pre:`, pass
   `<module>.<param>=` arguments from the cmdline, skip `modules.blocklist`.
   Without this, UFS never probes and the boot stalls on the Mi logo.
6. **USB gadget**: dwc3-msm only creates its UDC in device mode, which normally
   comes from the USB-C role via pmic_glink on the ADSP. Force
   `/sys/devices/platform/soc/*.ssusb/mode` to `peripheral`, and start the
   ADSP once the modem partition is mounted.
7. **Recovery**: once our lz4 `init_boot` is valid, it also replaces TWRP's
   `/init` in recovery boots. Flash a deliberately unparseable `init_boot` to
   get TWRP back. `tools/probe-init.sh`, `tools/mkimages-probe.sh` and
   `tools/run-probe.sh` locate hangs with reboot-loop checkpoints when nothing
   is visible.
8. **Power key**: logind powers off on a short press. That's the clean way to
   stop the tablet; hold Power + Volume Down to get back to fastboot.
9. **Display**: the panel (dual DSI + DSC) needs one plane per half. A single
   full-width plane modesets fine but underruns (grey screen, colours only at
   the top) at any refresh rate. `tools/kmsatomic.c` shows the two-plane
   commit; `tools/yupei-present.c` runs sway on wlroots' headless backend and
   copies damaged frames (wlr-screencopy) to a two-plane scanout.
   `/usr/lib/yupei/start-sway` launches it (seatd needs `SEATD_VTBOUND=0`:
   there are no VTs).
10. **pacman**: the GKI kernel lacks Landlock, so set `DisableSandbox`.
11. **GNOME**: `yupei-present-gnome` + `start-gnome` run `gnome-shell --headless
    --virtual-monitor 3200x2136 --no-x11`, record Meta-0 over the Mutter
    ScreenCast/RemoteDesktop D-Bus APIs (PipeWire, linked by port name) and
    forward touches as RemoteDesktop touch events. Pitfalls found on the way:
    - **SVE**: these Cortex-A720/A520 cores have SVE disabled, but LLVM infers
      it from the core type, so llvmpipe JIT code dies with SIGILL
      (`index z1.s`). `yupei-cpuinfo.service` presents a Cortex-A76 in
      /proc/cpuinfo and the MIDR_EL1 sysfs files; Mesa's shader cache must be
      cleared of code built before that.
    - `--no-x11`: otherwise libgvc's PulseAudio client connects to the
      on-demand Xwayland from GNOME's main loop and deadlocks it.
    - Solid background: glycin's sandbox (bubblewrap) cannot run without
      user namespaces.
12. **Touch**: the NT36532 controller runs Xiaomi THP. It streams raw
    capacitance frames (60x40) and `libtouchreport_hal.so` (Android, odm)
    computes the points and hands them back to the driver. Without that
    userspace, no input events are produced. Its firmware
    (`novatek_nt36532_yupei_fw_boe.bin`, odm) is reloaded on every resume.
13. **Touch decoder**: `tools/yupei-touchd.c` replaces Xiaomi's THP HAL. It
    reads frames from `/dev/xiaomi-touch` (ioctl magic 'T': SELECT_TOUCH_ID 3,
    HARDWARE_PARAM 1, SELECT_MMAP 2 with area 1 = frames, GET_FRAME_DATA_INDEX
    4; `poll()` POLLPRI per frame). Finger frames (type 3) carry a 60x40 int16
    matrix at tp_raw+64; a finger raises cells by ~1000 over a ~10000
    baseline (noise ~20). Column 0..59 = screen left..right, row 39..0 =
    top..bottom. Local maxima + 3x3 centroid + nearest-neighbour tracking,
    published as the uinput multi-touch device `yupei-thp-touch`, which the
    presenter forwards to GNOME. `tools/thp-capture.c` inspects raw frames.
14. **GPU**: Adreno 825 = KGSL chip id 0x44030000, same 0x4403 core as the
    Adreno 829 Mesa already knows (4 CCU / 2 slices, a8xx gen2); GMEM 2432 KiB
    comes from KGSL. `mesa/build-mesa.sh` builds Mesa main with Turnip
    (`-Dfreedreno-kmds=msm,kgsl`: kgsl alone drops DRM and with it GBM) and
    Zink into /opt/mesa-yupei, adding the 825 to freedreno_devices.py.
    `tools/gpu-bench.c`: 3200x2136 full-screen shader passes, 575 fps on the
    GPU vs 61 fps on llvmpipe, pixel-verified. Turnip/KGSL refuses instances
    that enable VK_KHR_display (vulkaninfo does); Zink does not.
    gnome-session exports the Mesa paths and MESA_LOADER_DRIVER_OVERRIDE=zink;
    mutter then creates its GBM renderer on renderD128 through Zink.
    `touch /etc/yupei/no-gpu` falls back to llvmpipe.
15. **Wi-Fi**: as in Android's init.vendor.wlan.rc, `icnss2` must boot WPSS
    (`/sys/kernel/icnss/wlan_en_delay` 1000, `wpss_boot` 1), not remoteproc
    directly; then `qca_cld3_wcn7750` + `printf ON > /dev/wlan`. The driver
    probe fails ("DMS QMI connection not established") unless it finds the
    MAC in wlan/qca_cld/wcn7750/wlan_mac.bin -> /mnt/vendor/persist/wlan/
    (this Wi-Fi-only tablet has no modem DMS), and needs
    /vendor/etc/wifi/wcn7750/WCNSS_qcom_cfg.ini. persist is mounted read-only.
    Do not rmmod the driver after a failed probe: that crashed the kernel.
16. **Session robustness**: GNOME's XDG_RUNTIME_DIR is /run/yupei-desktop;
    /run/user/0 is emptied by user-runtime-dir@0 whenever a root login ends,
    which removed the Wayland socket ("Failed to open display" for new apps).
    upower needs `PrivateUsers=no` (no user namespaces on GKI).
17. **Login session**: yupei-desktop.service uses `PAMName=yupei-desktop`
    (pam_permit + pam_systemd) with XDG_SESSION_TYPE=wayland/XDG_SEAT=seat0,
    so GNOME runs in an active logind session. Without it NetworkManager
    ignores GNOME Shell's secret agent (no Wi-Fi password prompt) and polkit
    refuses its authentication agent.
18. **Wi-Fi password prompt**: GNOME Shell's network agent first looks the
    secret up in the keyring; without a Secret Service (gnome-keyring) the
    lookup errors out and no dialog is shown ("Internal error while
    retrieving secrets from the keyring").
19. **One desktop only**: logind keeps PAM sessions in their own scope and
    KillUserProcesses=no keeps processes after terminate-session, so
    `desktop-cleanup` (ExecStartPre/ExecStopPost) kill-session's old seat0
    sessions; otherwise every restart left an invisible gnome-shell running.
20. **Cast icon**: the panel is a RemoteDesktop session, so GNOME showed
    "screen is being shared" permanently. gnome-session patches the installed
    status/remoteAccess.js (gresource extract + sed, applied via
    G_RESOURCE_OVERLAYS) so the indicator ignores MetaRemoteDesktopSessionHandle;
    portal ScreenCast sharing (browsers, calls) still shows it. Skipped if the
    upstream code no longer matches.
21. **Power menu / power key**: GNOME Shell asks org.gnome.SessionManager
    (gnome-session) whether it can shut down. `yupei-session-manager.js` (gjs)
    owns that name, answers AVAILABLE, opens GNOME's EndSessionDialog and runs
    systemctl poweroff/reboot on ConfirmedShutdown/ConfirmedReboot. logind
    ignores the power key; `yupei-powerkey` maps a short press to screen
    off/on (SIGUSR1 to the presenter: CRTC off + mutter PowerSaveMode) and a
    0.7 s hold to the power-off dialog. The panel's session shows up as a
    MetaScreenCastSessionHandle + MetaRemoteDesktopSessionHandle pair; the
    indicator patch skips handles paired within 2 s.
22. **Boot slot**: the bootloader gives each A/B slot 7 attempts and Android
    marks a boot successful once it is up. Without that, slot a ends
    unbootable after 7 Arch boots and the tablet stays in fastboot
    (`fastboot getvar slot-unbootable:a` = yes; `fastboot set_active a`
    resets it). `yupei-boot-success.service` runs `qbootctl -m`
    (qbootctl/build-qbootctl.sh) on every boot.
23. **Native GNOME (GDM)**: replaces the presenter. Needs (a) our Mesa ahead of
    Arch's for every program (`/etc/ld.so.conf.d/00-yupei-mesa.conf`): Arch's
    GBM on msm_drm makes buffers the display rejects (drmModeAddFB ENXIO), so
    the panel stays dark; (b) mutter patch 0002: msm_drm planes advertise 10
    bpc formats but AddFB fails on them, so use 8 bpc; (c) `TAG+="uaccess"` on
    kgsl/dma_heap, since GDM's greeter runs as a dynamic user
    (gdm-greeter, uid 60578) outside the render group.
24. **Power key / cover**: logind ignores both; `yupei-powerkey` (session
    autostart) reads pmic_pwrkey and the xiaomi-hall SW_LID. It samples the
    panel's DPMS state on key *down*: mutter wakes the panel on any key, so
    asking after the press always says "on" and blanked it again. Tap: lock +
    PowerSaveMode off, or wake; hold: power-off dialog; cover: lock + off / on.
25. **GDM login hang**: without VTs, logind makes the user session active as
    soon as GDM opens it, taking the display from the greeter; stock GNOME
    Shell starts the session only after the greeter's fade-out completes, which
    can then never render. `shell-overlays` (boot service) patches
    loginDialog.js to start the session first, loaded via G_RESOURCE_OVERLAYS
    (/etc/environment and environment.d). Autologin never had the problem.
    The greeter reads its monitor config (scale, refresh rate) from
    /var/lib/gdm/seat0/config/monitors.xml; the on-screen keyboard is enabled
    via the gdm dconf profile (system-db:gdm).
26. **Battery safety**: the MCA charger driver signals CAPACITY_LEVEL_CRITICAL
    ("Trigger Android shutdown") but nothing on Linux acted (UPower's Auto
    action needs suspend/hibernate): the battery ran down to 2.5 V.
    `yupei-battery-guard` powers off below 3.3 V (fuel gauge
    xm_power/fg_master/vbatt, rsoc); UPower CriticalPowerAction=PowerOff.
    The displayed percentage (MCA UISOC) is restored from the last shutdown
    and does not fall while charging, so after a deep discharge it reads high
    until the real SOC (fg_master/rsoc) catches up; writes to capacity are
    ignored. Xiaomi fast charging is gated by pd_verifed (set on Android by a
    userspace adapter-authentication service).
    Fixed since: `strategy_fg/fake_soc` (writable) overrides the reported
    capacity, so battery-guard mirrors `raw_soc` (0.01 %) into it every 5 s.
    MCA's current_now is negative while charging, which UPower takes as
    "discharging"; battery-guard writes the negated value to
    /run/yupei/battery/current_now, bind-mounted over the sysfs file in
    upower.service only (path via /sys/class: a ':' breaks BindReadOnlyPaths).
27. **Audio, stage 1 (sound card)**: the ADSP's audio PD stays down ("q6 state
    is down") without a service locator, and its audio framework (SPF/APM)
    never answers unless the audio PD listener runs while the ADSP boots.
    Android order, reproduced: yupei-firmware (mounts) -> yupei-pd-mapper
    (linux-msm pd-mapper; patched: it chopped the last character of a
    firmware path written without a newline) + yupei-audiopd (quic/fastrpc
    `adsprpcd audiopd adsp`, ADSP_LIBRARY_PATH=/vendor/dsp/adsp) ->
    yupei-dsp (starts ADSP; CDSP is opt-in). Result: card `tuna-mtp-snd-card` with 54
    back-end PCMs. Playback needs the AudioReach userspace (ARGS/GSL + AGM +
    PAL) to build DSP graphs from the ACDB (vendor/etc/acdbdata,
    odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb): next stage.
28. **Audio, stage 2 (AudioReach userspace)**: audioreach/build-audioreach.sh
    builds tinyalsa (CMake, with plugins: PAL's virtual card 100 is served by
    AGM's tinyalsa plugins), graph services (`--with-qcom
    --with-audio_dma_support`: DMA-BUF from /dev/dma_heap/system mapped by
    Xiaomi's audpkt_ion, /dev/msm_audio_ion), AGM, PAL and the PipeWire
    plugin. audioreach/device-configs.sh adapts Xiaomi's odm configs
    (resourcemanager needs <config_max_sessions> on Linux; Android-only
    context manager / connectivity proxy off) and installs the Mi ACDB (AGM
    takes exactly one .acdb + .qwsp). udev: aud_pasthru_adsp, apr_apps2,
    msm_audio_ion* -> audio group. WirePlumber: v4l2/libcamera monitors off
    (Qualcomm camera nodes stalled its event queue: nothing was ever linked).
    Result: deep-buffer playback to
    the speaker graph (TDM to the SIA91xx amps, speaker protection on).
    Speakers: four SIA91xx amps (SpkrLeft/Right T/B "Sipa" controls); their
    scene/mute settings live in Xiaomi's mixer_paths_overlay_static.xml, which
    Xiaomi's Android HAL merges into the mixer paths. Without it only one amp
    played; audioreach/merge-mixer-overlay.py merges it the same way.
    Stereo layout: the speaker device is 4 TDM slots (PAL map FL FR LB RB);
    slot 0 = bottom-left, 1 = top-left, 2 = bottom-right, 3 = top-right (landscape). The
    plugin only filled FL/FR for playback, so the right amps were silent:
    patched to send the full 4-channel map, and the Speakers sink is 4
    channels positioned RL FL RR FR with PipeWire's simple upmix (left on
    both left speakers, right on both right). Not orientation-aware yet.
    Charging icon: UPower re-reads the battery only on a uevent, which the
    kernel sends at plug-in before battery-guard had corrected current_now,
    so it showed "discharging". battery-guard now follows the status every
    second (sign from status, not current) and sends a change uevent when the
    status flips.
29. **Security defaults**: no GDM auto-login (it was a debugging leftover),
    wheel sudo with the user's password (no NOPASSWD), root locked, SSH keys
    only except over the USB network (172.16.42.1) for first-time setup of a
    fresh image (alarm/alarm). setup-desktop-user asks for the password.
30. **Power**: the GKI kernel boots with the "performance" cpufreq governor
    (every core at full clock) and qcom_lpm `sleep_disabled=1` (no deep CPU
    idle): ~1.3 A drawn while idle. Android's
    init.kernel.post_boot-tuna_default_2_3_2_1.sh (walt governor + tunables,
    core_ctl, min freqs, LLCC/DDR bwmon, deep idle, s2idle) is copied from the
    stock vendor image and run by yupei-power-tuning.service with Android's
    setprop/getprop stubbed. Video is still decoded in software (Firefox).
31. **Idle power by component** (screen on, 23 % backlight): 120 Hz 1.11 A,
    60 Hz 0.93 A, 30 Hz 0.83 A; backlight dominates (2 % 0.64 A, 50 % 1.8 A);
    screen off 40 mA. The panel switches 30-144 Hz modes without flicker
    (an idle-based automatic switcher was tried and removed). The display
    starts at 144 Hz for a new GNOME user, then remains at the user's selected
    rate; GPU power is managed separately.
    **Correction (2026-12-24, measured on battery over Wi-Fi):** a compositor that
    does not set msm_drm's CRTC properties core_clk, core/llcc/dram_ab/_ib gets
    the maximum vote: 27.8 GB/s, DDR pinned at 4237 MHz for as long as the panel
    is on. mutter patch 0007 asks for what the mode needs: DDR 609 MHz
    on the GNOME login screen, 2.59 -> 2.37 W. A still lock screen at 120 Hz:
    backlight level 1 / 60 / 269 / 1000 / 2500 = 1.9 / 2.0 / 2.5 / 4.1 / 7.0 W, so
    bright backlight is the largest consumer by far. 120 -> 60 Hz while nothing
    moves saves 0.64 W. Screen off but awake 0.23-0.28 W. An open but silent
    speaker stream keeps the audio DSP awake: +0.2 W with the panel off, and
    suspend never reaches deep sleep (0 of 44 s, closed 39 of 44 s; GNOME never
    closed it). yupei-audio-idle.service closes it before sleep.target (user
    sessions are frozen before system-sleep hooks run); autosleep only after
    10 min awake with the panel off, because every close/open makes the SIA91xx
    amplifiers pop (2026-12-25). Same 60 frames/s GPU load: 510 MHz 4.9 W, 644 MHz 5.5 W,
    1150 MHz 6.9 W; msm-adreno-tz does come down by itself. Do not vote less
    display bandwidth than the scanout needs: a hard reset followed a run at 50 %.
32. **Bluetooth (WCN7750 "Orne" core on /dev/ttyHS0)**: no serdev node, so
    `yupei-bluetooth` attaches it with btattach and patched modules
    (kernel/patches): hci_uart.qca_soc=wcn7850 (same HCI/TLV protocol),
    btqca.bdaddr= (address from persist bluetooth/.bt_nv.bin written into the
    NVM while downloading; the NVM's placeholder stays the "unconfigured"
    reference), btqca.nosleep / hci_uart.qca_ibs=0 (no in-band sleep),
    hci_uart.qca_memdump=0 (a forced controller crash dump on a timeout reset
    the whole tablet). Firmware is ORNE 1.0 (ornbtfw10.tlv / ornnv10.bin on
    the bluetooth partition); Linux derives ROM 1.0 and asks for
    hmtbtfw10.tlv / hmtnv10.bin, so those names link to it (the hmt*20 files
    are Hamilton 2.0 and make the chip reset). The msm_geni_serial UART
    runtime-suspends 150 ms after use (Android holds a clock vote): kept
    power/control=on while attached, "auto" for each attach (reopening needs
    a resume). The chip keeps its UART speed over power toggles (rails shared
    with Wi-Fi): 3 Mbps is tried first, then 115200. bt_power (the chip's
    power) is a bluetooth rfkill that GNOME's toggle blocks too, so the
    service detaches on block and re-attaches on unblock.
33. **Touch decoder v2** (tools/yupei-touchd.c): every frame is processed (no
    "newest only"), contacts get Gaussian sub-cell positions (no inward bias
    at the edges), fingers are matched around their predicted position
    (radius 160 px + speed; separate keys are >= 250 px apart) so quick taps
    on different keys never merge into one drag, down at the first frame
    above 260, up below 140, 1-euro smoothing. `--replay` runs recordings
    (YUPEI_TOUCH_RECORD=file) or tools/touchsim.py scenarios offline.
34. **Sensors / rotation**: accelerometer (LSM6DSO), light, proximity and
    compass are in the ADSP's sensor core (SSC, QMI service 400 over QRTR).
    iio-sensor-proxy (Arch, built with libssc) reads them once a udev rule
    sets IIO_SENSOR_PROXY_TYPE=ssc-* (on /dev/fastrpc-adsp-secure). SSC's
    registry was "unavailable" until `adsprpcd sensorspd adsp` (Android's
    sscrpcd) runs before the ADSP boots, with /vendor/etc/sensors,
    /odm/etc/sensors and /vendor/lib/rfsa/adsp from the stock images; it
    rewrites the registry in persist, so persist/sensors gets an overlay in
    /var/lib/yupei/persist-sensors (factory partition untouched). Mutter
    rotates on the GPU (planes stay rotation=0), so split scanout still works.
35. **Firefox GPU + video**: our standalone libEGL (non-glvnd Mesa) left
    Firefox's desktop GL (through glvnd's libGL) without a driver: its
    contexts failed their init checks and WebRender fell back to software.
    Mesa is now built with glvnd (libEGL_mesa.so.0 vendor, first in the
    ld.so path). Firefox's V4L2-DRM decoder then works, but its RDD sandbox
    blocks /dev/dma_heap. The FFmpeg patch's GBM fallback doesn't help
    inside it: Mesa's GBM on this GPU goes through kgsl/zink (also denied),
    msm GEM_NEW + PRIME works but the dmabuf can't be mmapped (EINVAL), and
    msm_vidc has no VIDIOC_EXPBUF (ENOTTY). Solved since ffmpeg pkgrel 2.3
    without opening the sandbox: Firefox loads libavcodec in the RDD process
    before its sandbox closes, and a constructor there (only in a process whose
    command line ends in "rdd") forks a small helper that can do nothing but
    hand out dma-heap buffers over a socket pair. The same constructor points
    EGL at Mesa's software driver (/usr/share/yupei/egl-software.json), so that
    Firefox's one-time "can I make a texture" check passes; the pictures
    themselves go to the parent process as dma-bufs. It also needed a flush that
    msm_vidc survives, see the head of ffmpeg/0002-*.patch. Test: seek 12 times
    and play to the end, compare the number of pictures with the software
    decoder (H.264 1882/1882, VP9 1028/1028, HEVC one leading picture more).
    1080p60 H.264: media process 31 % of a core -> 6 %. VP9: Firefox always
    prefers its own software decoder: switch VP9 in Media Source and AV1 off by policy to save battery.
36. **Missing icons / pictures**: bubblewrap 0.11+ refuses to run setuid
    ("setuid use of bubblewrap is not supported"), and glycin (GNOME's image
    loader, used by gdk-pixbuf 2.44 for everything) didn't recognise that
    error, so every icon and picture failed ("Loader process exited early").
    GLYCIN_DISABLE_SANDBOX is ignored by glycin 2.2. Unprivileged bwrap fails
    with "Creating new namespace failed", which glycin does recognise: it
    then loads without a sandbox. A pacman hook keeps bwrap non-setuid.
    Same root cause (no user namespaces on GKI): colord and
    malcontent-timerd failed with 217/USER until a global service.d drop-in
    set PrivateUsers=no.
37. **Login screen / Initial Setup tiny, power key dead there**: the 2x
    scaling-factor and power-button-action lived in the user dconf db only.
    GDM's greeter reads system-db:gdm, Initial Setup (running as gdm-greeter)
    its own profile: both now get them. yupei-powerkey moved from the
    session autostart to a root service acting on the active seat0 session
    (loginctl show-seat, its bus at /run/user/UID/bus).
38. **Brightness**: the panel backlight is 4096 raw linear steps; mutter maps
    its slider linearly, so everything above ~20 % looked the same. mutter
    patch 0003 exposes 1000 levels with a gamma 2.2 curve for raw backlights
    with >= 4000 steps (lowest raw level max/400).
39. **Status LED**: the PMIC LPG red/green/blue LEDs have no hardware
    breathing here (hw_pattern rejects every pattern: no LUT/SDAM in the DT),
    so yupei-led animates them at 30 fps. Xiaomi's LPG driver logs every
    brightness write at KERN_ERR ("LPG calc_duty"), hence journald
    ReadKMsg=no. The initramfs starts it (and the splash); after switch_root
    such processes keep the initramfs as their root, where /sys, /dev and
    /proc are empty: they chroot to /proc/1/root through a /proc fd opened
    early.
40. **Flashlight**: two diodes; led:torch_0/1 set the current (mA, max 400),
    led:switch_2 drives both (switch_0 only one). The current must be set
    again before every switch-on.

41. **144 Hz touch pacing**: the THP controller scans at 120 Hz, the panel
    runs at 144 Hz, so one refresh in six got no new position and drags
    stuttered. yupei-touchd reports a moving finger in two steps half a scan
    apart (midpoint at once, the position ~4 ms later, timerfd), i.e. 240 Hz:
    every refresh gets an evenly spaced position for ~4 ms of extra latency
    while moving only. Down/up and still fingers are immediate.
    `YUPEI_TOUCH_INTERP=0` turns it off. 144 Hz is also set on the login
    screen (GDM greeter autostart of `yupei-refresh 144 --first-run`; it and
    gdctl need python-gobject).
42. **Snappiness on native GNOME**: there is no presenter to report frames,
    so yupei-gpu-power also treats GPU work right after a touch (kinetic
    scrolling, an animation a tap started) as interaction, for up to 3 s
    after the last touch; while boosted it keeps every big core online
    (core_ctl min_cpus) and gives the whole user slice (shell + apps) a
    uclamp floor. Idle GPU checks every 100 ms. All boosts pause while the
    case (quiet_therm) is above 43 °C, resuming below 40 °C, since Android's
    thermal engine does not run here.
43. **Folio cover = laptop lid**: xiaomi-hall's SW_LID. yupei-touchd lifts
    every touch and ignores frames while it is closed (the cover lies on the
    glass) and re-takes the baseline after it opens. `/usr/lib/yupei/cover`
    locks, switches the panel off and keeps it off (mutter wakes it for
    keys), parks the big clusters (core_ctl max_cpus 0), enables Wi-Fi power
    save, and the power key is ignored. With a USB-C display connected it is
    "docked": only touch goes off, mutter moves the desktop to the external
    screen (udev re-checks on DRM hotplug). yupei-powerkey reads the switch
    state at start, so booting inside the cover works too. System suspend: see 47.
44. **Root file system check**: the initramfs mounts root read-only (rw only
    with `yupei.debug`, for its flight recorder), so systemd-fsck-root
    checks it before the fstab remount. The initramfs log is kept in
    /dev/.yupei-initramfs/.
45. **USB-only SSH passwords**: `Match LocalAddress 172.16.42.1` alone let a
    Wi-Fi neighbour reach that address through the tablet's Wi-Fi IP. The
    match now also requires the client to be 172.16.42.2 (the one DHCP
    address on usb0), usb0 keeps its route without a cable, and rp_filter is
    strict. alarm's password is expired in the image (change at first login).
46. **Update safety**: Arch's linux-firmware is removed from the image; it
    owned the same qcom/qca paths as the stock firmware and replaced Xiaomi's
    files on every update. `qbootctl` is a wrapper that refuses `-s`/`-u`
    (switching slots from Linux once left the tablet unbootable). Mesa is
    pinned to the tested commit. mutter and ffmpeg stay in IgnorePkg: when
    an Arch update needs a newer mutter (soname bump), pacman stops with an
    unresolvable dependency; rebuild mutter/build-mutter.sh against the new
    tag first.
47. **Suspend (s2idle)**: unmasked; `SuspendState=freeze` (Android uses
    s2idle on this SoC). `yupei-autosleep` suspends after the panel has been
    off for 60 s (10 s with the folio closed) unless a PCM is RUNNING, the
    USB gadget is configured (a computer), a DP display is connected or a
    logind sleep block inhibitor exists. `system-sleep/yupei` arms the power
    key, hall and charger as wake sources, detaches Bluetooth (the UART
    attach doesn't survive), sets a 30 min RTC alarm on battery so
    battery-guard can still power off an emptying tablet (after such a wake
    the panel is kept dark and it sleeps again 15 s later), and makes
    yupei-touchd re-baseline (SIGUSR1). It writes
    /var/lib/yupei/suspend-pending before suspending; if that file survives
    to the next boot, yupei-suspend-guard creates /etc/yupei/no-suspend and
    masks suspend at runtime, so a failed resume happens once.
48. **Thermals**: HyperOS runs Xiaomi's mi_thermald (encrypted rules in
    /vendor/etc/thermal-map.conf; Qualcomm's thermal-engine is disabled).
    /vendor/etc/thermald-devices.conf names its knobs: cooling devices
    cpu-cluster1..3 and gpu, charger_thermal/wired_chg_curr (µA, stock
    22000000) and more. `/usr/lib/yupei/thermal` drives those from the
    hottest quiet_therm in six levels (41/43/45/47/50 °C, 2 °C hysteresis)
    and writes thermal_message/boot_complete=2 like Android's init.
    yupei-gpu-power stops holding clock floors from level 2.
49. **Fast charging**: MCA gates its high-power modes on
    /sys/class/qcom-battery/pd_verifed, which batterysecret sets on Android
    after authenticating the adapter over PD. charger-auth (udev) sets it for
    partners whose PD identity has Xiaomi's VID 0x2717. Optional charge limit
    via charge_interface/charge_enable in battery-guard, re-enabled on unplug.
50. **UFS power**: clkgate_enable, clkscale_enable and auto_hibern8 5000
    (µs), as Xiaomi's init.target.rc sets them (qcom-power-tune).
51. **Cameras**: no libcamera/CamX. `camera/cam.h` uses Qualcomm's driver directly and drives /dev/video0
    (CRM), /dev/video1 (sync/mem) and the v4l-subdevs directly: sensor ->
    CSIPHY -> IFE-lite RDI0, 10-bit packed Bayer into dma-bufs. This kernel
    leaves CSID path cfg1 to user space (CAM_IFE_CSID_CAP_SKIP_PATH_CFG1), so
    every ISP packet carries a CSID command buffer (meta 18) that writes
    0x510 = 1<<15. Subdev nodes come in any order: pick the sensor by
    slot_info. Back OV13B10 id 0x0d42 (BGGR) + CN3927V lens motor (slave
    0x18, position register 3), front OV08D10 id 0x5608 (RGGB). Stop the ISP
    before the sensor. Colour is done on the GPU
    (`camera/isp.h`) from Xiaomi's tuning files, read from the ROM at build time.
    `yupei-camerad` writes the picture into two v4l2loopback devices, so every
    program sees ordinary cameras; the real one runs only while a program looks.

54. **Touch chip at rest**: after 500 ms without a touch `yupei-touchd` sends the
    chip's idle commands as HyperOS does (1071=1, 250 ms later 1000=1) and wakes it
    with 1000=0 on a finger's signal: 120 -> <1 interrupts/s with the panel on.
    YUPEI_TOUCH_IDLE_MS=0 switches it off. Real taps after a pause: to be confirmed.
55. **Log**: the journal is capped at 200 MB. The pen service logged every slide event
    and the camera service restarted for ever for users without camera rights: both fixed.
57. **Sleep that lasts (2026-12-26)**: with the cover closed 127 of 132 suspends
    ended after 0.5 s, each restarting Wi-Fi and Bluetooth, one every 11 s. The
    keyboard folio's MCU (nanosic 803, IRQ `8030_io_irq`) goes to sleep on the
    display driver's *final* panel-off event, and msm_drm drops that event when
    the connector is detached in the same commit as ACTIVE=0. A compositor must
    switch off in two commits. autosleep now backs off after
    two sleeps under 20 s, and suspend-guard disables suspend only after two
    suspends in a row that never came back (a flat battery looked the same).
    Check: /run/yupei/wake.log and `qcom_stats/{cxsd,aosd}`.
58. **Half the pictures of every hardware-decoded film**: the V4L2 decoder
    returned pictures with duration 0; Firefox takes such a picture for over as
    soon as it is due and showed 30 of 60 per second. The ffmpeg patch
    (pkgrel 2.4) keeps the packets' durations by timestamp.
59. **Monitor and the panel's rate**: msm_drm can refuse a panel rate (50 Hz
    beside a 1440p165 monitor: E2BIG). The compositor must go back to the old
    mode, or every later flip fails and the screen stands still. When the plug is
    out the connector still has to be detached together with its CRTC, or the
    commit fails (EINVAL) and the monitor's pipeline stays on. Test without a
    monitor by refusing the 50 Hz mode.
60. **Measured and not worth changing (2026-12-26)**: KGSL idle_timer 30 s or
    80 ms (same), sensor rate (the hub does not go below 26 Hz; 10-20 mW), CPU
    floors while touching (3 % less without, seven times the late frames).
    For about 4 minutes after a boot both Arch and HyperOS draw some 1.5 W more.
