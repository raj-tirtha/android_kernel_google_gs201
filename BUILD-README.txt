Pixel 7 Pro (cheetah) - Linux kernel 6.18.69-android17-5-gc0386098a342.12192026
Complete corresponding source for the kernel, kernel modules and device tree
shipped in cheetah-cp4a.261205.008.b2-k618-6.18.69.12192026{,-root}.zip
==========================================================================

Contents
  common/                  Linux kernel (Android Common Kernel android17-6.18 +
                           kernel.org 6.18.y stable + cheetah changes)
  private/google-modules/  Pixel kernel modules (SoC, display, GPU, Wi-Fi, TPU, ...)
  private/devices/google/  gs201 / pantah / cheetah device tree
  build/, external/, tools/  Kleaf (Bazel) build system and its dependencies
  project-revisions.txt    git revision of every project at build time
  prebuilts.txt            toolchain projects (not included, see below)
  fetch-prebuilts.sh       downloads the toolchains at the exact revisions used

Licenses: the kernel and the kernel modules are GPL-2.0 (some modules dual
licensed); see the COPYING / LICENSE files in each directory.

Toolchains
  prebuilts/ (clang, rust, JDK, build tools) are unmodified Google binaries from
  https://android.googlesource.com/ and are not part of this archive. Fetch them
  at the exact revisions used for this build with:
      ./fetch-prebuilts.sh            (needs git, about 5 GB)

Build (Linux x86_64 host)
  ./fetch-prebuilts.sh
  tools/bazel run --config=fast --config=cheetah \
      //private/google-modules/soc/gs:cheetah_dist
  Output: out/cheetah/dist/ (boot.img, vendor_kernel_boot.img, dtbo.img,
  vendor_dlkm.img, system_dlkm.flatten.ext4.img, vmlinux, modules)

Note: modules are signed with a key generated during the build, so a rebuild is
not byte-identical to the shipped images; flash boot, vendor_kernel_boot, dtbo,
vendor_dlkm and system_dlkm from the same build together.
