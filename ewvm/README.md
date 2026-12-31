# ewvm - AArch64 virtual machine for EwokOS

`ewvm` is a self-contained full-system AArch64 emulator that runs as a normal
EwokOS application (installed as `rootfs/apps/ewvm/ewvm`).  It emulates a
QEMU `virt`-compatible machine well enough to boot Linux `Image` kernels with
an initramfs, or to install a distro from an ISO9660 `.iso` onto a large raw
disk image file.  All guest I/O is served through the host's EwokOS services
and hardware: the guest framebuffer is shown in an EwokOS `xwin` window, the
guest keyboard/mouse come from EwokOS input events, guest networking uses
EwokOS sockets, and guest disks are ordinary (sparse) files on the host
filesystem.

## Features

- **Machine**: QEMU `virt` memory map, GICv2, PL011 UART, PL031 RTC, ARMv8
  generic timer, PSCI 1.0 (HVC), FDT builder, built-in self-test guest.
- **CPU**: AArch64 interpreter (EL1), 4KB stage-1 MMU, exceptions, sysregs,
  WFI/WFE, periodic IRQ/timer polling.
- **Storage**: virtio-blk over raw/sparse image files (any size supported by
  the host filesystem), ISO9660 read-only CD-ROM support with kernel/initrd
  probing from common `grub.cfg`/`isolinux.cfg` paths.
- **Display**: virtio-gpu (2D commands, resource flush) presented through an
  EwokOS `xwin` window with nearest-neighbour scaling.
- **Input**: virtio-input keyboard and relative mouse fed from EwokOS X
  keyboard/mouse events (including wheel).
- **Network**: virtio-net NAT over host BSD sockets.
- **RNG**: virtio-rng backed by host randomness.
- **Console**: PL011 serial goes to `--serial FILE` or stdout in headless mode,
  and to `<data_dir>/serial.log` (capped at 1 MiB) in the GUI so guest output
  can never block or stall the window's event loop.

## Building

Cross build (part of the normal project set, `ewvm` is in `projects/Makefile`):

```
make -C projects/ewvm ARCH=aarch64 HW=macbookpro.m4
```

Host unit tests (builds the emulator core with the host compiler, runs the
self-test guest and disk/keymap checks; no cross toolchain needed):

```
make -C projects/ewvm test
```

## Usage

### GUI manager (default when no boot arguments are given)

Launching `ewvm` with no arguments opens a small window that manages a
per-user data directory `/home/$USER/ewvm`:

- Any `.iso` in that directory is listed (Refresh rescans it).
- **Install ISO** creates a sparse 4 GiB `disk.img` there (if missing) and
  boots the selected ISO with that disk attached so an installer can write to
  it.
- **Start System** boots the existing `disk.img` (selected ISO attached as
  kernel/CD source when present).
- While the guest runs the window shows the guest framebuffer plus a **Stop
  System** button; the window stays movable and responsive because emulation
  runs in short (8 ms) slices interleaved with the X event loop, and the
  process sleeps when the guest is idle or the menu is open.
- Guest serial output is written to `/home/$USER/ewvm/serial.log`.

Deploying to an EwokOS machine: upload the binary as root and make it
world-executable (`chmod 755 /apps/ewvm/ewvm`), then run it as the normal
desktop user (`bgrun /apps/ewvm/ewvm`).

### Command line

Run inside EwokOS (from the launcher or a shell), or on a POSIX host with the
headless path for debugging:

```
ewvm --disk linux.img --create --disk-size 4G --cdrom alpine-virt.iso --mem 256M --gpu 800x600
```

Install then boot from the installed disk:

```
# install (boot from ISO, write to linux.img)
ewvm --disk linux.img --create --disk-size 4G --cdrom alpine-virt.iso
# run installed system (no ISO)
ewvm --disk linux.img --mem 256M
```

Direct kernel boot:

```
ewvm --kernel Image --initrd rootfs.cpio.gz --append "console=ttyAMA0"
```

Options:

| Option | Meaning |
| --- | --- |
| `--kernel PATH` | Linux Image (host file or `/path` inside an attached ISO) |
| `--initrd PATH` | initramfs / initrd (host file or ISO path) |
| `--append CMDLINE` | kernel command line (default `console=ttyAMA0 earlycon=pl011,0x09000000`) |
| `--cdrom FILE.iso` | attach ISO9660 image read-only; probed for a bootable kernel |
| `--disk FILE` | attach raw disk image (repeatable, up to 4 disks) |
| `--create` | create the backing file if missing |
| `--disk-size SIZE` | size used with `--create` (`K`/`M`/`G`, default `512M`) |
| `--mem SIZE` | guest RAM, default `256M`, max `512M` |
| `--net none\|nat` | virtio-net mode (default `nat`) |
| `--gpu WxH` | virtio-gpu scanout size (default `800x600`) |
| `--nogpu` | disable virtio-gpu |
| `--noinput` | disable virtio keyboard/mouse |
| `--serial FILE` | write guest serial output to FILE |
| `--headless` | no window, serial console only |
| `--verbose` | log machine setup |
| `--help` | show usage |

With no disks and no `--kernel`, `ewvm` runs a built-in self-test guest that
prints a banner over PL011 and powers off via PSCI.

## Layout

```
include/ewvm/   public headers (ewvm.h, cpu.h, mem.h, fdt.h, device.h, ...)
src/cpu.c       AArch64 interpreter, sysregs, exception/MMU handling
src/mem.c       guest RAM + MMIO dispatch
src/gic.c       GICv2 (distributor + CPU interface)
src/uart.c      PL011 UART
src/rtc.c       PL031 RTC
src/fdt.c       flattened device tree writer
src/disk.c      raw disk image + ISO9660 reader and boot probe
src/virtio_*.c  virtio-mmio transport, blk, net, gpu, input, rng
src/machine.c   virt machine layout, FDT, boot loading, PSCI, self-test
src/vm.c        VM lifecycle, stepping, input/key mapping
src/host.c      EwokOS xwin frontend + headless/serial frontend
src/main.c      command line parsing
tests/          host-side unit tests
```

## Known limitations

- Floating point / SIMD (FP/SIMD) is not emulated; the guest is told FP/SIMD
  is absent (`ID_AA64PFR0_EL1`), so Linux kernels boot and run soft-float
  userland only.  Hard-float userlands trap with EC 0x07.
- Single CPU (SMP > 1 is rejected).
- ISO boot probing covers common x86-style `grub.cfg`/`isolinux.cfg` layouts
  and standard `/boot/Image`-style paths; distro installers with unusual
  directory layouts may need explicit `--kernel`/`--initrd` (paths can refer
  to files inside the ISO).
- Virtio devices are limited to blk/net/gpu/input/rng; no virtio-pci, no
  virtio-console, no 64-bit highmem/PCIe.
- Guest RAM is allocated inside the ewvm process; the practical size is
  bounded by free memory on the EwokOS machine (`--mem`, max 512M).
