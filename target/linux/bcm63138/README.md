# bcm63138: AVM FRITZ!Box 7582

Work-in-progress OpenWrt target for the AVM FRITZ!Box 7582 (Broadcom BCM63138 B0, 512 MiB RAM,
512 MiB NAND, FRITZ!OS 7.18 / EVA bootloader 1.3031). Only this board has been tested.

## What works

- Boot from NAND kernel slot 0 (EVA `linux_fs_start 0`). FRITZ!OS stays in slot 1 as the fallback.
- Root filesystem: squashfs in UBI volume `rootfs`, overlay in `rootfs_data`. The AVM UBI volumes stay untouched.
- Ethernet: LAN 1-4 through the integrated switch (`bcm_sf2`, patches 700/701) on the runner conduit `eth0`.
- DSL (VDSL2 tested, 35b, about 550/160 Mbit/s): open host driver `kmod-bcm63138-dsl`, PTM data path through the
  runner/SAR as `ptm0`. PPPoE on top works (`ptm0.<vlan>`).
- Reboot (TIMER SoftRst through syscon-reboot).

Not done yet: WLAN, USB, LEDs/buttons, DECT, FXS, MAC addresses from the urlader (the DTS uses locally
administered addresses), sysupgrade, G.fast. The DTS still has two reserved-memory nodes used for testing
(`rdp-snap`, `ramoops`).

## Packages

- `package/kernel/bcm63138-runner`: runner (RDP) Ethernet/PTM driver. Broadcom's DUAL/GPL RDP sources from AVM's
  GPL release, plus new glue for mainline (`src/glue`).
- `package/kernel/bcm63138-dsl`: new DSL PHY host driver. It needs the PHY firmware `adsl_phy_anxa.bin`, which is
  **not included**. Copy it from your own box's FRITZ!OS (`/etc/adsl/adsl_phy_anxa.bin`) into
  `/lib/firmware/`.

The DSL PHY is not started at boot unless `/etc/dsl-autostart` exists. `/etc/init.d/dsl` then starts it in the
background, so a PHY problem cannot block the boot. Manual start: `/etc/init.d/dsl start`, state:
`/etc/init.d/dsl status`.

## Installing (expert only, no installer yet)

There is no factory or sysupgrade image. The kernel slot image is
`openwrt-bcm63138-generic-avm_fritzbox-7582-kernel.bin`. It must stay **below 3 MiB**: EVA reads it into a
buffer below the end of RAM, and larger kernels fail the check, after which EVA silently boots slot 1.

1. Back up all of NAND first (nvram, both kernel slots, UBI, urlader, tffs). urlader and tffs contain
   per-device data.
2. From a running OpenWrt (RAM boot via EVA), write the kernel with `mtd write ... kernel` and create the UBI
   volumes `rootfs` (squashfs) and `rootfs_data` next to the AVM volumes.
3. Select slot 0 in EVA: `SETENV linux_fs_start 0` over EVA's FTP, or from FRITZ!OS:
   `echo "linux_fs_start 0" > /proc/sys/urlader/environment`.

Way back to FRITZ!OS: EVA FTP `SETENV linux_fs_start 1`, then reboot. nvram, `kernel-fritzos`, urlader and tffs
are read-only in the DTS.
