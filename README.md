# Linux 6.18 for Pixel 7 Pro (cheetah), Penguin OS test branch

**Work in progress.** Pixel 7 Pro only. Pixel 7 (panther) is not set up yet.

## Credits
- The 6.18 port is by **rchris494**: https://xdaforums.com/t/pixel-7-pro-cheetah-stock-android-17-on-linux-6-18.4804576/
  The first commit is his 6.18.69 source release (2026-12-19), unchanged.
- QoS idle wakeup fix: Sultan Alsawaf
- uclamp leak fix: Kevin Trejo (Espada kernel)

## Changes on top
- qos: only wake the idle CPUs affected by a request change
- sched/uclamp: drop leaked bucket counts when a runqueue empties
- bcmdhd4389: enable RTS_IN_SUSPEND
- pcie-exynos: keep the root port out of runtime PM (fixes random reboots from the modem link)
- cpufreq: lower the schedutil margin from 25% to about 7%

## Build
    ./fetch-prebuilts.sh
    tools/bazel run --config=fast --config=cheetah //private/google-modules/soc/gs:cheetah_dist

Images are written to `out/cheetah/dist`. See `BUILD-README.txt` for details.

## Before flashing on a custom ROM
The built `boot.img` carries a newer security patch date than most ROMs. Re-sign it with your ROM's own date first. Otherwise, going back to an older kernel may leave your data unreadable.

Kernel source is GPL-2.0. Other folders keep their own licences.
