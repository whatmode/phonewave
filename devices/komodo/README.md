# Google Pixel 9 Pro XL (komodo)

An unofficial port on Google's own 6.1 kernel, built by
[komodo-kernel](https://github.com/whatmode/komodo-kernel). **It has not run on
a phone yet.**

## Startup

Denial's early userspace expects storage and USB inside the kernel. In
Google's kernel they are modules, so the phone starts in three steps:

1. `boot/startup/komodo-init` loads Google's 217 startup drivers from the
   `vendor_kernel_boot` ramdisk. `boot/startup/order-modules` settles their
   order when the image is built.
2. Denial's own `/init`, from `init_boot`, finds the installed system or stops
   at its install screen.
3. systemd takes over.

`komodo-init` writes to no partition. It makes every partition except
`userdata` read-only, because some hold the IMEI, calibration and the
bootloader. That stops accidents: root can lift it. Two things follow:

- Denial cannot mark slot B as good, which is one bit in `devinfo`. The
  bootloader counts each start as a try and goes back to slot A when none are
  left. `fastboot set_active b` gives new ones.
- New kernels go in with the bootloader's fastboot, not from the phone.

It also notes in the kernel log, and in
`/komodo-report`, which drivers failed, what is still waiting for something,
and whether storage, USB, display and input appeared. The rescue's USB serial
shell can read both.

## Build the images

```sh
devices/komodo/boot/build-images SOURCE_TREE FACTORY_ZIP BUSYBOX OUTPUT
```

It writes `boot`, `init_boot`, `vendor_boot`, `vendor_kernel_boot` and `dtbo`,
and never calls fastboot. `FACTORY_ZIP` is Google's factory image of exactly
the Android build on the phone: sizes and version numbers come from it, and one
file, the GPU's firmware. Google publishes that nowhere else, so do not pass
the images on. `init_boot` is this repository's and not
Denial's download, which cannot run on Linux 6.1.

| File | What it decides |
|---|---|
| `boot/cmdline` | the kernel command line |
| `boot/drivers-later` | which drivers stay out for now, and why |
| `boot/tail/phone.conf` | which services of Denial's system start |

## GPU

Panthor, from komodo-kernel, replaces Google's driver. It is not among the
startup drivers: the installed system loads it when it finds the GPU, so the
installer works without it. If it fails, look for `panthor` in the kernel log.

## Test

```sh
devices/komodo/tests/images-test.sh IMAGES SOURCE_TREE
devices/komodo/tests/startup-test.sh SOURCE_TREE BUSYBOX
```

The first starts the built images themselves and tries to write to every
protected partition. The second needs no images.

It runs all three startup steps in an emulator, from a disk with the phone's partition
names and 4096-byte sectors. The emulator is no Pixel: generic drivers stand
in for the phone's, and it has no USB device port, so fastboot is only tested
up to the point where the kernel accepts it.
