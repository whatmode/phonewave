# Google Pixel 9 Pro XL (komodo)

An unofficial port on Google's own 6.1 kernel, built by
[komodo-kernel](https://github.com/whatmode/komodo-kernel). **It has not run on
a phone yet, and there is nothing here to flash.**

## Startup

Denial's early userspace expects storage and USB inside the kernel. In
Google's kernel they are modules, so the phone starts in three steps:

1. `boot/startup/komodo-init` loads Google's 217 startup drivers from the
   `vendor_kernel_boot` ramdisk. `boot/startup/order-modules` settles their
   order when the image is built.
2. Denial's own `/init`, from `init_boot`, finds the installed system or stops
   at its install screen.
3. systemd takes over.

`komodo-init` writes to no partition. It notes in the kernel log, and in
`/komodo-report`, which drivers failed, what is still waiting for something,
and whether storage, USB, display and input appeared. The rescue's USB serial
shell can read both.

The kernel command line needs `rdinit=/komodo-init printk.devkmsg=on`.

## Test

```sh
devices/komodo/tests/startup-test.sh SOURCE_TREE BUSYBOX
```

It runs all three steps in an emulator, from a disk with the phone's partition
names and 4096-byte sectors. The emulator is no Pixel: generic drivers stand
in for the phone's, and it has no USB device port, so fastboot is only tested
up to the point where the kernel accepts it.
