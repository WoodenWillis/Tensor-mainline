# Tensor-mainline: Pixel 9 Pro on mainline Linux

Mainline Linux kernel bring-up for the **Google Pixel 9 Pro ("caiman")**, built on the **Tensor G4 ("zumapro")** SoC.

This is a hobby port on top of upstream Linux (currently based on **v7.4-rc6**). The goal is a phone that boots a normal Linux userland with display, touch, storage, USB, WiFi, sound and cellular, using upstream drivers where they exist and small, upstreamable drivers where they don't. If it goes well, parts of it may be sent upstream.

## Hardware status

| Area | Status | Notes |
|---|---|---|
| Boot, CPUs, UART console | ✅ Working | Serial console at 921600 baud |
| Clocks (CMU) | ⏱ Working | TOP, MISC, PERIC0, HSI0, HSI2 and G3D controllers |
| Pin control, GPIO keys | 📍 Working | Power and volume keys |
| PMICs (S2MPG14/S2MPG15) | ⚡️ Working | Probed over ACPM. Regulators and the RTC work |
| CPU frequency scaling | 🎛 Working | ACPM DVFS |
| Thermal | 🌡 Working | TMU zones for CPU and GPU |
| UFS storage | 💾 Working | |
| Display | 📱 Working | zumapro_decon. 60 and 120 Hz, with variable refresh rate (VRR): a static screen sends no frames |
| GPU (Mali-G715) | 📱 Working | Panthor|
| Touchscreen (Synaptics S3908) | 👇 Working | TouchComm SPI driver |
| USB | 📲 Working | Peripheral mode only, with USB gadget networking |
| Battery fuel gauge (MAX77779) | 🔋 Working |  |
| PCIe | 🚄 Working | A new Tensor G4 root complex driver. Runtime suspend and link-down recovery are not done yet |
| WiFi (BCM4390) | 🛜 Working | Uses Broadcom's out-of-tree `bcmdhd` driver. Supports monitor mode. |
| Speakers (2x CS35L41) | 🔊 Working | Stereo playback through the AoC audio processor, with Cirrus speaker protection. Works with PipeWire. |
| Modem (Samsung S5400) | 📶 Working | LTE data, SMS and VoLTE calls. No call audio yet, and 5G is off. See [Modem](#modem) |
| Microphones, cameras, Bluetooth, NFC | 🛠️ In Progress | |

## Building

You need an aarch64 cross toolchain, either GCC or LLVM.

```sh
git clone -b Sovereign https://github.com/WoodenWillis/Tensor-mainline.git
cd Tensor-mainline

make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- caiman_defconfig
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j"$(nproc)" Image dtbs modules
```

This produces:

- `arch/arm64/boot/Image`
- `arch/arm64/boot/dts/exynos/google/caiman.dtb`

The defconfig embeds an initramfs. Point `CONFIG_INITRAMFS_SOURCE` at your own initramfs directory or list before you build.

### WiFi

There is no mainline driver for the BCM4390, so the port carries Broadcom's FullMAC DHD driver as an out-of-tree module in `tools/caiman/bcmdhd/`. Its history is in two commits:

1. A pristine import of `google-modules/wlan/bcm4398` from the caiman vendor tree (DHD 103.101.26.24).
2. The mainline port on top. This covers cfg80211 API drift, no-op hooks in place of the vendor PCIe RC, MSI on by default, the BCM4390 b1 chip tables, and a fix for duplicate cipher suites.

Keeping the import untouched means the port reads as a plain diff against what Google ships.

Build it against the same kernel tree that runs on the phone:

```sh
make -C tools/caiman/bcmdhd KERNEL_SRC="$PWD" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
```

The kernel is built without `MODVERSIONS`, so rebuild the module after any kernel config change. The driver also needs the BCM4390 firmware and NVRAM files from the stock Pixel image. They aren't included here.

### Sound

The speakers hang off AoC, Google's always-on audio processor. The sound drivers are in the kernel tree and build with `modules`. AoC itself is started by a small out-of-tree module:

```sh
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- M=tools/caiman/aoc_boot modules
```

Copy these to the phone:

| From | To |
|---|---|
| `tools/caiman/aoc_boot/aoc_boot.ko`, `sound/soc/google/zumapro-aoc.ko`, `sound/soc/google/zumapro-cs35l41.ko` | `/usr/lib/modules/` |
| `tools/caiman/audio/caiman-audio` | `/usr/local/bin/` |
| `tools/caiman/audio/caiman-audio.service` | `/etc/systemd/system/` |
| `tools/caiman/audio/Pixel_9_Pro/` | `/usr/share/alsa/ucm2/conf.d/` |

The firmware comes from `/vendor/firmware` in the stock Pixel image and isn't included here. The amplifier files need new names:

| Stock file | On the phone |
|---|---|
| `aoc.bin` | `/lib/firmware/aoc.bin` |
| `cs35l41-dsp1-spk-prot.wmfw` | `/lib/firmware/cirrus/cs35l41-dsp1-spk-prot-caiman.wmfw` |
| `cs35l41-dsp1-spk-prot.bin` | `/lib/firmware/cirrus/cs35l41-dsp1-spk-prot-caiman-l.bin` |
| `R-cs35l41-dsp1-spk-prot.bin` | `/lib/firmware/cirrus/cs35l41-dsp1-spk-prot-caiman-r.bin` |

Then install `alsa-utils` and PipeWire, and run `systemctl enable --now caiman-audio`.

> **Warning:** The amplifiers start with speaker protection bypassed. Don't turn the speaker switches on by hand or raise the amplifier gains: that can damage the speakers. The service only turns them on once both amplifiers have loaded the protection firmware.

### Modem

The modem is a Samsung S5400 on its own PCIe link. This tree has the PCIe side and the device tree nodes. The rest isn't included here:

- **Kernel modules:** Google's GPL `cpif` driver (`google-modules/radio/samsung/s5400` in the caiman vendor tree), built out of tree with changes for mainline.
- **Boot and file service:** Google's own `cbd` and `rfsd` from the stock image, running in a chroot. They work on copies of the modem's calibration and identity (NV) data, and the real partitions stay read-only.
- **Telephony:** the SIT daemon from [omamobile](https://github.com/omamobile/omamobile), with one addition. The modem refuses the IMS connection with status 2253 until the host sends `SET_DEVICE_INFO` (0x0922) with an Android version it knows (12 to 15).

It has been tested on one carrier (Videotron, Canada). Known gaps:

- Calls connect but are silent in both directions.
- The modem sometimes crashes while registering on the network. A reboot brings it back.

> **Warning:** Emergency calls are untested. Don't rely on this phone for them.

`tools/testing/caiman/` has small test tools for booting the modem and listening to it without Google's daemons. They are for debugging only.

## Layout

New code :

- Device tree: `arch/arm64/boot/dts/exynos/google/` (`zumapro.dtsi`, `zumapro-pinctrl.dtsi`, `zumapro-tmu.dtsi`, `caiman.dts`)
- Defconfig: `arch/arm64/configs/caiman_defconfig`
- Clocks: `drivers/clk/samsung/clk-zumapro.c`
- Display: `drivers/gpu/drm/sysfb/zumapro_decon.c`
- Touchscreen: `drivers/input/touchscreen/synaptics_tcm.c`
- PCIe: `drivers/pci/controller/dwc/pcie-zumapro.c`
- UFS PHY: `drivers/phy/samsung/phy-zumapro-ufs.c`
- GPU DVFS domain: `drivers/pmdomain/samsung/zumapro-gpu-dvfs.c`
- Fuel gauge: `drivers/power/supply/max77779_fg.c`
- Thermal: `drivers/thermal/samsung/acpm-tmu.c`
- Sound: `sound/soc/google/` (`zumapro-aoc.c`, `zumapro-cs35l41.c`)
- AoC boot (out-of-tree module): `tools/caiman/aoc_boot/`
- Sound service and ALSA profile: `tools/caiman/audio/`
- Slot switch and reboot to the bootloader from Linux: `tools/caiman/reboot-to/`
- WiFi (out-of-tree module): `tools/caiman/bcmdhd/`
- Modem test tools: `tools/testing/caiman/`

Device tree bindings are in `Documentation/devicetree/bindings/`, except for the sound nodes, which don't have any yet.

## Credits

- The upstream Linux community, and especially the people behind the **Google Tensor GS101 (Pixel 6)** mainline work. A lot of this port builds directly on that.
- **Tudor Ambarus (Linaro)** for the GS101 ACPM TMU thermal driver this port carries and extends.
- [**omamobile**](https://github.com/omamobile/omamobile) for the SIT telephony daemon and the method for running the stock modem daemons on mainline.
- [**0xDA**](https://github.com/oxda) for the [usb-cereal](https://github.com/oxda/usb-cereal) dongle. This project would not exist without it.

## License

Same as the Linux kernel: **GPL-2.0-only**, with the exceptions described in [`COPYING`](COPYING) and the [`LICENSES/`](LICENSES) directory. Individual files carry SPDX identifiers.
