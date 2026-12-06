# bcm63138-dsl — open host driver for the BCM63138 DSL PHY (FRITZ!Box 7582)

Open reimplementation of the host side of Broadcom's closed `adsldd.ko`.
The DSL PHY firmware (`adsl_phy*.bin`, runs on the DSL core's MIPS) stays as is.
Based on our own analysis, see `../re/NOTES.md`. GPL-2.0.

## Layout
| File | Purpose |
|---|---|
| `dsl_proto.[ch]` | Pure logic: firmware image parsing, shared rings, command encoding. Kernel + userspace. |
| `dsl_core.c` | Firmware load, PHY boot handshake, IRQ, status draining, command send. |
| `dsl_debugfs.c` | Bring-up interface: `boot`, `cmd`, `status`, `rings`. |
| `dsl_avm.c` | Backend for AVM's 4.1.38 kernel (test stage 1, uses exported `pmc_dsl_*`). |
| `dsl_mainline.c` | Backend for mainline/OpenWrt (DT + reserved-memory). |
| `dsl_pmc.c` | DSL power/reset over the PMB bus (mainline backend). |
| `compat.h` | Helpers missing on 4.1. |
| `test/test_proto.c` | Userspace tests, incl. parsing the real Annex B firmware. |

## Status
- [x] Firmware layout (header, LMEM/SDRAM parts, trailers): parser done, tested on the 7.18 Annex B blob.
- [x] Rings: write/read/wrap/full/corrupt done, tested in simulation.
- [x] Boot handshake: rings published → status 0x116 (as stock driver).
- [x] IRQ: W1C ack, status-IRQ bit, enable bit toggling like the stock DPC.
- [ ] Post-boot commands (SNR-margin filter, AFE info 0x106, PHY info).
- [ ] 0x103 start command builder (needs reference capture from the stock box).
- [ ] Status → link state (0x102 info codes), XTM/Runner hand-off.
- [x] Low-memory request (LMEM 0x388): placement rules from stock `BcmCoreAllocLowMem` (below 16 MiB, bit 21 clear at start/end) in `dsl_lowmem_ok()`, tested. Mainline serves it from a `lowmem` reserved region; AVM backend reproduces the stock allocate-until-it-fits strategy.
- [x] Reserved PHY memory on mainline: `phy` reserved region, checked at probe (8 MiB aligned, below 512 MiB). DT fragment `dts/bcm63138-dsl.dtsi` (addresses are placeholders until read from the box; compiles with mainline `bcm63138.dtsi`).
- [x] Mainline PMC: `dsl_pmc.c`, port of the 63138 path of GPL `pmc_dsl.c` over direct PMB (AFE PLL dev 23 → VDSL core dev 22 zones → DSL clock → PHY MIPS dev 21; core reset via SR; MIPS resets via MISC_CONTROL/2). Offsets/bits cross-checked GPL `BPCM.h` ↔ mainline `bcm-pmb.c`. Untested on hardware.
- [x] Mainline backend compiles for ARMv7 against OpenWrt's kernel 6.18.66 (multi_v7 + ARCH_BCMBCA), W=1 clean, all 56 imports are kernel exports.
- [x] AVM backend builds against AVM's GPL 4.1.38 tree with the exact stock config (extracted from the 7.18 kernel) and the Freetz gcc 5.5 toolchain. vermagic identical to stock `adsldd_anxb.ko`; all 53 imports present in the stock kernel. Output: `out/bcm63138_dsl-avm-4.1.38.ko`.

## Building the AVM backend
Kernel tree: `../dl/avm-gpl-build/kernel/linux-4.1` = AVM GPL drop + `../re/avm-7582-07.18-kernel.config`
(extracted from the stock kernel), with a symlinked `bcmdrivers/` and generated `Kconfig.autogen` next to it.
    B=../freetz-ng/toolchain/build/arm_gcc-5.5.0-bcm/arm-unknown-linux-gnueabi
    PATH=$B/bin:$B/bin-ccache:$PATH make KDIR=../dl/avm-gpl-build/kernel/linux-4.1 \
        ARCH=arm CROSS_COMPILE=arm-unknown-linux-gnueabi- BACKEND=avm KBUILD_MODPOST_WARN=1
(old host tools need `HOSTCFLAGS=-fcommon` for `modules_prepare` in that tree.)

## Test stage 1 (on the stock box with Freetz)
Every link-down crashes the stock 7.18 kernel (pktflow, see ../re/NOTES.md), so AVM's DSL stack must not
start at all: our Freetz build has a switch in E40-dsl:
    touch /tmp/flash/no-avm-dsl && modsave flash   # then reboot; undo with rm + modsave flash
Then on the box:
copy the firmware
(or use `fw=adsl_phy_anxa.bin`), `insmod bcm63138_dsl.ko`, then
`echo 1 > /sys/kernel/debug/bcm63138-dsl/boot` and read `status` / `rings`.
Line start in the stock order: `echo 0 > start; sleep 2; echo 0 > stop; sleep 1; echo 0 > start`
(the PHY only starts handshaking after the second start).

## Compile test (mainline)
    make KDIR=../dl/kernel/linux-6.18.66 ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- KBUILD_MODPOST_WARN=1
(the kernel tree is only `modules_prepare`d, hence MODPOST_WARN)

## Userspace tests
    make test FW=../re/phy/adsl_phy_anxa.bin   # or adsl_phy_anxb.bin
