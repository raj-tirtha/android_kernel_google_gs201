# Kalahari: Linux 6.18 for Pixel 7 Pro (cheetah) and Pixel 7 (panther)

**Work in progress, test branch for Penguin OS.** One kernel for both phones.

| Phone | Status |
|---|---|
| Pixel 7 Pro | Boots, in daily testing |
| Pixel 7 | Builds, **not booted yet**. Testers only |

## Credits
- The 6.18 port is by **rchris494**: https://xdaforums.com/t/pixel-7-pro-cheetah-stock-android-17-on-linux-6-18.4804576/
  The first commit is his 6.18.69 source release (2026-12-19), unchanged.
- QoS idle wakeup fix: Sultan Alsawaf
- ACPM and camera (LWIS) crash fixes: Daniel Micay (GrapheneOS)
- AoC mailbox fix: maade93791 (GrapheneOS 6.18 kernel)

## Changes on top
- qos: only wake the idle CPUs affected by a request change
- pcie-exynos: keep the root port out of runtime PM (fixes random reboots from the modem link)
- cpufreq: lower the schedutil margin from 25% to about 7%
- max77759_charger: fix an endless charger interrupt that stopped the phone from sleeping
- display: fully turn the display controller off when the screen goes off from self refresh
- Pixel 7 support: touch driver, device trees and module list

Newest, in testing:
- pixel_em: wait for cpufreq, so the CPU capacities are right on every boot
- sched_shim: keep boosted RT tasks (SurfaceFlinger) off the little cores
- acpm: fix a too early timeout that can panic the kernel
- lwis: fix a possible crash when the camera closes
- aoc: fix mailbox queue errors on every boot
- bcmdhd4389: let the Wi-Fi chip answer IPv6 neighbour checks on wlan1 too, so the router does not keep waking the phone
- aoc: don't start the logging and debug services
- panel: tell the camera HAL when the screen turns off, so it stops the rear light sensor

## Build
    ./fetch-prebuilts.sh
    tools/bazel run --config=fast --config=cheetah //private/google-modules/soc/gs:cheetah_dist

Images are written to `out/cheetah/dist`. See `BUILD-README.txt` for details.

## Before flashing on a custom ROM
The built `boot.img` carries a newer security patch date than most ROMs. Re-sign it with your ROM's own date first. Otherwise, going back to an older kernel may leave your data unreadable.

Kernel source is GPL-2.0. Other folders keep their own licences.
