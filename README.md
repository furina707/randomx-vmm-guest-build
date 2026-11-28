# randomx-vmm-guest-build

Dedicated build repo for the **controllable guest files** used by the RandomX
WHPX lightweight VM (`C:\Users\furina\Desktop\@project\RandomX\rvm`).

## Why this repo exists

The VM was previously booting a set of **prebuilt, opaque artifacts**
(`bzImage` / `ramdisk.img` / `system.img` copied from an SDK system image).
Reading the AOSP source showed why that path is a dead end:

- `init/first_stage_mount.cpp` requires `Realpath("/dev/block/by-name/super")`,
  which relies on GPT partition scanning (`CONFIG_PARTITION_ADVANCED` +
  `CONFIG_EFI_PARTITION`) and netlink `PARTNAME=super` uevents.
- `CreateLogicalPartitions()` requires device-mapper's **dm-linear** target,
  which upstream builds in when `CONFIG_BLK_DEV_DM=y` (no separate Kconfig symbol).
- The stock GKI `gki_defconfig` has **none** of these; the prebuilt
  `kernel.config` was self-contradictory (`EFI_PARTITION=y` while
  `PARTITION_ADVANCED` unset), so no `vda1/vda2` ever appeared, Android init
  hit `LOG(FATAL)` and rebooted to bootloader.

So: **build only what we need, from source, with known config.** Full AOSP is
not required.

## What this repo builds

GitHub Actions (`.github/workflows/build.yml`) builds and publishes as a
GitHub Release:

| Artifact | Built from | Why |
|---|---|---|
| `bzImage` | upstream `linux-6.6.y` + `config/rvm_defconfig.fragment` | GPT partition scan, dm-linear, virtio built-in; fully known config |
| `initramfs.cpio.gz` | `initramfs/init.c` (static) packed as newc cpio | our own init: prints `[RVM-INIT]` markers, enumerates `/sys/block` partitions — no black box |
| `linux/.config` | the exact config used | reproducibility / audit |
| `kernel-commit.txt` | exact kernel source commit | reproducibility |

## Design rules

1. **Only build what the VMM needs.** No full AOSP, no 300 GB checkout.
2. **Everything observable.** The init prints `[RVM-INIT]` at every step and
   lists all block devices/partitions, so the guest state is never guessed.
3. **Known-good kernel config.** The workflow asserts every required
   `CONFIG_*` is present before building.
4. **Reproducible.** Kernel branch + commit and exact `.config` are published.

## How to consume the artifacts (in RandomX)

1. Download a release's `bzImage` and `initramfs.cpio.gz` from
   `https://github.com/furina707/randomx-vmm-guest-build/releases`.
2. Replace:
   - `RandomX/zig-out/vm/bzImage`
   - `RandomX/zig-out/vm/ramdisk.img` (gzip'd cpio works with `CONFIG_RD_GZIP`)
3. Boot with:
   ```
   cd RandomX
   .\zig-out\bin\rvm.exe --boot-linux
   ```
4. Expected serial output starts with `[RVM-INIT]` and includes lines like:
   ```
   [RVM-INIT] block device: /dev/vda   size(sectors)=3168256
   [RVM-INIT]   partition: /dev/vda2  PARTNAME=super
   ```
   If `vda1/vda2` appear, GPT scanning works — the original black box is gone.

## Building locally (optional)

```sh
git clone --depth 1 --branch linux-6.6.y \
  https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git linux
cd linux
make x86_64_defconfig
# apply config/rvm_defconfig.fragment (see workflow for the script)
make olddefconfig && make -j$(nproc) bzImage
# build init
zig cc -static -O2 -o initramfs/init initramfs/init.c
# pack cpio
cd initramfs/rootfs && find . -print0 | cpio --null -ov --format=newc | gzip -9 > ../../initramfs.cpio.gz
```
