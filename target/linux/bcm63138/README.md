# OpenWrt on the AVM FRITZ!Box 7582

OpenWrt with **open drivers for DSL and Ethernet** on the AVM FRITZ!Box 7582 (Broadcom BCM63138). The box runs on a
mainline 6.18 kernel, syncs a G.fast line at about 560/160 Mbit/s and forwards it **in hardware, with the CPU about
98 % idle**.

> **Status: working, but experimental.** Developed and tested on one box, on one line. There is no one-click installer,
> and a mistake while flashing can leave the box unbootable. Read [Installation](#installation) first.

## Highlights

- **Open DSL driver.** `kmod-bcm63138-dsl` replaces Broadcom's closed host driver `adsldd.ko`. It starts the DSL
  processor, trains the line and answers the provider's management channel.
- **Open packet path.** `kmod-bcm63138-runner` drives the SoC's network processor (the "Runner"), without AVM's
  proprietary `rdpa.ko` and `pktrunner.ko`.
- **Hardware forwarding.** A PPPoE session bridged between DSL and a LAN port is forwarded by the Runner itself.
- **Root cause of the receive stalls found.** One missing cache setting (`arm,shared-override`) let the CPU read old
  data while the receive ring was full, so traffic stood still for about 2 seconds. After the fix, a 3 hour load test
  ran without a stall.
- **FRITZ!OS stays installed** in the second boot slot as the way back.

## Measured results

Line sync about 563/160 Mbit/s, the box as a bridge, PPPoE and SQM on a separate router. About 10 seconds per row:

| Load | Forwarded by | Down / up (Mbit/s) | CPU idle | Ping average |
|---|---|---|---|---|
| Down + up, no SQM | CPU | 524 / 144 | 6 % | 56 ms |
| Down + up, no SQM | **Runner** | **525 / 154** | **98 %** | 59 ms |
| Down + up, SQM on the router | CPU | 453 / 124 | 30 % | 25 ms |
| Down + up, SQM on the router | **Runner** | 429 / 126 | **98 %** | **8 ms** |
| Down only, SQM on the router | CPU | 460 / 7 | 46 % | 10 ms |
| Down only, SQM on the router | **Runner** | 455 / 6 | **98 %** | **8 ms** |

Ping without load is 8-9 ms. Without SQM a full line still queues packets, so SQM on the router remains worthwhile.

## What works

| Part | State |
|---|---|
| Boot from NAND, squashfs root with writable overlay | works |
| LAN 1-4 (integrated switch, DSA) | works |
| DSL: G.fast, VLAN, PPPoE, IPv4 and IPv6 | works |
| Bridge mode (another router does PPPoE) | works |
| Hardware forwarding of bridged PPPoE | works, off by default, long-term test running |
| LuCI | works (built from the feeds) |
| Reboot, hardware watchdog, crash log kept across reboots (ramoops) | works |
| Gigabit WAN port (`eth1`) | worked in tests, not used by default |
| Hardware forwarding when the box itself does PPPoE/NAT | not done, uses the CPU |
| WLAN, USB, LEDs and buttons, DECT, telephony | not done |
| MAC addresses from the bootloader, `sysupgrade` | not done |

## How it works

```
 DSL line -- DSL PHY -- SAR -- Runner (network processor) -- switch -- LAN 1-4
             |                 |         ^
             |                 | miss    | hit: header replaced in hardware
     kmod-bcm63138-dsl         v         |
                        CPU: ptm0 / eth0, bridge -> installs a flow
                             kmod-bcm63138-runner
```

The first frames of a PPPoE session go through the CPU. The driver asks the Linux bridge where both MAC addresses live
and writes a flow into the Runner's table: one per direction and IP priority class (TOS). From then on the Runner
replaces the Ethernet header (switch tag on the LAN side, VLAN tag on the DSL side) and sends the frame itself. Flows
are checked against the bridge every second and removed on any link or bridge change.

| Path | Content |
|---|---|
| `package/kernel/bcm63138-dsl` | DSL PHY host driver (new code) |
| `package/kernel/bcm63138-runner/src/glue` | mainline glue, network devices, hardware forwarding (`flow.c`) |
| `package/kernel/bcm63138-runner/src/bcm` | Broadcom's Runner sources from AVM's GPL release, including the microcode |
| `target/linux/bcm63138` | device tree, kernel config, switch and PHY patches, image recipe |

`UNEXPLAINED.md` in both packages lists where the values written to the hardware come from, and which are still unclear.

## Installation

**For experts.** You need Linux, a wired connection, and ideally a second internet connection. The installation shrinks
FRITZ!OS's internal storage, and **everything on it is lost**.

> **Missing piece:** the first installation runs from an OpenWrt started in RAM. The small RAM image and the scripts
> used for it are not in this repository yet. The steps below describe what was done; they cannot be completed from
> this repository alone.

### Three rules

1. **Never write `urlader`, `tffs`, `nvram` or `kernel-fritzos`.** The first is the bootloader, the others hold
   per-device data and the fallback system. The device tree marks all four read-only.
2. **The kernel image must stay below 3 MiB (3,145,728 bytes).** Larger ones fail the bootloader's check, and it
   silently starts FRITZ!OS instead. The build only checks for 4 MiB.
3. **Verify every write** by reading it back, before you reboot.

### 1. Back up the box

Copy all NAND partitions and the UBI volumes to another computer, and keep the backup private: `urlader`, `tffs` and the
configuration contain keys and passwords. Also copy the DSL firmware from your own FRITZ!OS. It is closed and **not
included** here:

```
/etc/adsl/adsl_phy_anxa.bin
```

### 2. Build

```sh
git clone -b bcm63138 https://github.com/deepthought84/openwrt-fb7582.git
cd openwrt-fb7582
./scripts/feeds update -a && ./scripts/feeds install -a

# goes into the image; do not publish images that contain it
mkdir -p files/lib/firmware files/etc/dropbear
cp /path/to/adsl_phy_anxa.bin files/lib/firmware/
cp ~/.ssh/id_ed25519.pub files/etc/dropbear/authorized_keys

make menuconfig    # Target System: Broadcom BCM63138; Target Profile: AVM FRITZ!Box 7582; squashfs image on
make -j$(nproc)
```

Results:

| File | Use |
|---|---|
| `bin/targets/bcm63138/generic/openwrt-bcm63138-generic-avm_fritzbox-7582-kernel.bin` | kernel for slot 0 |
| `build_dir/target-*/linux-bcm63138_generic/root.squashfs` | root filesystem |

Check the size: `stat -c %s bin/targets/bcm63138/generic/*-kernel.bin` must print less than 3145728.

### 3. Start OpenWrt in RAM

The bootloader (EVA) answers FTP on `192.168.178.1` for a few seconds after power-on and can start an image from RAM
without touching the flash. RAM images must stay below 4 MiB, so a small first stage loads the root filesystem over the
network. *(This is the missing piece mentioned above.)*

### 4. Write to flash

On the box, from the OpenWrt running in RAM. First check the layout; the numbers must match before you continue:

```sh
cat /proc/mtd      # mtd1 "kernel", mtd2 "kernel-fritzos", mtd3 "ubi"
ubinfo -a          # 0 avm_filesys_0, 1 avm_filesys_1, 2 avm_config, 3 avm_userdata
```

Make room by replacing the FRITZ!OS storage volume with a small, empty one. **This deletes its content:**

```sh
ubirmvol /dev/ubi0 -n 3
ubimkvol /dev/ubi0 -n 3 -N avm_userdata -s 16MiB
```

Copy `kernel.bin` and `root.squashfs` to `/tmp`, compare their checksums with the originals, then write them:

```sh
mtd -e kernel write /tmp/kernel.bin kernel

ubimkvol /dev/ubi0 -n 4 -N rootfs -s 48MiB
ubiupdatevol /dev/ubi0_4 /tmp/root.squashfs
ubimkvol /dev/ubi0 -n 5 -N rootfs_data -s 128MiB
```

Read both back. Each pair must be identical:

```sh
sha256sum < /tmp/kernel.bin;    head -c $(wc -c < /tmp/kernel.bin) /dev/mtd1ro | sha256sum
sha256sum < /tmp/root.squashfs; head -c $(wc -c < /tmp/root.squashfs) /dev/ubi0_4 | sha256sum
```

### 5. Switch the boot slot

`reboot` starts FRITZ!OS, which is still selected. Choose OpenWrt there in a root shell (needs e.g. Freetz), or over EVA's
FTP with `SETENV linux_fs_start 0`:

```sh
echo "linux_fs_start 0" > /proc/sys/urlader/environment    # 0 = OpenWrt, 1 = FRITZ!OS
reboot
```

**Way back to FRITZ!OS:** EVA FTP, `SETENV linux_fs_start 1`, then `REBOOT`. This works even if OpenWrt no longer starts.
If the box hangs and a short power cut does not help, leave it unplugged for two minutes.

### Updating

There is no `sysupgrade`. A new kernel is written and read back with the commands from step 4. Kernel and modules must come
from the same build.

## Setup

### Start DSL

```sh
/etc/init.d/dsl start      # once
/etc/init.d/dsl status
touch /etc/dsl-autostart   # start at every boot, in the background
```

The line needs about half a minute to sync and then appears as `ptm0`.

### Option A: the box dials in

Replace `10` with your provider's VLAN:

```sh
uci set network.wan.device='ptm0.10'
uci set network.wan.proto='pppoe'
uci set network.wan.username='...'
uci set network.wan.password='...'
uci commit network && /etc/init.d/network restart
```

### Option B: the box as a modem (bridge)

Another router dials in; only this mode uses hardware forwarding. Add `ptm0.10` to the ports of `br-lan` in LuCI
(**Network > Interfaces > Devices**) and connect the router to a LAN port. If the bridge uses VLAN filtering, both ports
must be untagged members of the same VLAN.

### Hardware forwarding

```sh
P=/sys/module/bcm63138_runner/parameters
echo 1 > $P/fc_enable      # 0 switches back to the CPU immediately
cat $P/fc_flows            # active flows, frames and bytes
```

It is off after every boot. Forwarded traffic does not appear in the interface counters or in `tcpdump` on the box.

## Known issues

- **Rare CPU lockups.** One core has frozen twice under load, cause unknown. The watchdog restarts the box. The driver
  still contains recorders to catch the next one.
- **Rare failed warm reboot.** Fixed by two minutes without power.
- **Packet steering.** The driver pins its two receive threads to one core each. OpenWrt's packet steering can move them
  and should stay off.
- **Leftovers from testing:** a memory test at every boot, reserved memory for diagnostics and locally administered MAC
  addresses.

## Credits and licence

GPL-2.0. The Runner code is based on Broadcom's sources in AVM's GPL release for this box. The DSL driver was written from
our own analysis of the GPL sources and the shipped binaries. No leaked SDK was used. The DSL firmware remains
Broadcom's/AVM's and has to come from your own device.

FRITZ!Box and FRITZ!OS are trademarks of AVM. This project is not affiliated with AVM, Broadcom or OpenWrt.
