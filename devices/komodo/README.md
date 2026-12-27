# Google Pixel 9 Pro XL (komodo)

An unofficial port on Google's own 6.1 kernel, built by
[komodo-kernel](https://github.com/whatmode/komodo-kernel). **It has not run on
a phone yet.**

## Startup

Denial's early userspace expects storage and USB inside the kernel. In
Google's kernel they are modules, so the phone starts in three steps:

1. `boot/startup/komodo-init` loads Google's startup drivers from the
   `vendor_kernel_boot` ramdisk. `boot/startup/order-modules` settles their
   order when the image is built.
   The kernel loads two of them itself, even earlier: see "The memory guard".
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

### The memory guard

Google's kernel starts with pKVM on: a small program below Linux decides which
memory the screen, USB and GPU may reach. It takes its two drivers only before
Linux gives up that power, so the kernel loads them itself, before
`komodo-init`, through `/system/bin/modprobe`. On Android that is part of
`init_boot`; here it is `boot/startup/early-modprobe`. Without it the phone
would start with a black screen and no USB. `komodo-init` reports what the
guard said and how many drivers came early.

## Build the images

```sh
devices/komodo/boot/build-images SOURCE_TREE FACTORY_ZIP BUSYBOX OUTPUT
```

It writes `boot`, `init_boot`, `vendor_boot`, `vendor_kernel_boot` and `dtbo`,
and never calls fastboot. `FACTORY_ZIP` is Google's factory image of exactly
the Android build on the phone: sizes and version numbers come from it, and the
firmware of the GPU, Wi-Fi, Bluetooth and sound, and the modem's settings for
each network. Google publishes that nowhere else, so
do not pass the images on. `init_boot` is this repository's and not
Denial's download, which cannot run on Linux 6.1.

| File | What it decides |
|---|---|
| `boot/cmdline` | the kernel command line |
| `boot/drivers-later` | which drivers stay out for now, and why |
| `boot/tail/phone.conf` | which services of Denial's system start |
| `boot/tail/systemd/system` | what starts touch, Wi-Fi, Bluetooth, sound and the modem |
| `boot/tail/ucm2` | the sound card's settings |

## Flash

`flash-phone` replaces typed fastboot commands. It has no action for the
bootloader, for slot A, or for unlocking and erasing. It needs Python 3 and
Google's SDK Platform-Tools.

```sh
devices/komodo/flash-phone check IMAGES   # look only
devices/komodo/flash-phone write IMAGES   # slot B's five startup partitions
devices/komodo/flash-phone start IMAGES   # switch to slot B
devices/komodo/flash-phone back           # Android again
```

**Slot B needs a current bootloader first.** Each slot has its own, and
starting slot B uses slot B's. If it is older than the phone accepts, the phone
may never start again. Google's [warning][images] is about other Pixels, but
nothing says this one is safe. Before unlocking, with a backup made and
automatic system updates off in Developer options:

1. Sideload Google's full OTA image of the Android build the images are for. It
   goes to the unused slot. Start Android, and let it finish the update.
2. Go to the bootloader screen and run `check`. It says NO to several things,
   but it notes the bootloader of the slot in use.
3. Do 1 and 2 once more, for the other slot.
4. `check` has to say yes for both slots, and that slot A is in use. If the
   phone ended on slot B, do 1 and 2 a third time.

The note about slot B is good for 24 hours, as an update may replace it.

[images]: https://developers.google.com/android/images

## GPU

Panthor, from komodo-kernel, replaces Google's driver. It is not among the
startup drivers: the installed system loads it when it finds the GPU, so the
installer works without it. If it fails, look for `panthor` in the kernel log.

## Touch, Wi-Fi and Bluetooth

- **Touch**: Google's driver, with two small changes in komodo-kernel. The
  touch chip keeps the firmware that Android gave it, and the images hold none.
- **Wi-Fi**: Google's driver and firmware. The driver picks its files by the
  version of the chip, so the images have those of all three. The phone's own
  address comes from the bootloader.
- **Bluetooth**: a closed program starts the chip on Android.
  `bluetooth/komodo-bluetooth.c` does it here: power on, send the firmware, set
  the phone's address, and hand the serial port to Linux. The firmware goes into
  the chip's memory and is gone when the power is. It stays between Linux and
  the chip to drive the wire that lets the chip sleep.

If one is missing, look at `systemctl status komodo-bluetooth
'komodo-driver@*'` and the kernel log.

## Sound

- `komodo-sound` starts the sound processor (AoC) by naming its firmware to
  Google's driver, as a program called `aocd` does on Android.
- Denial's `cs35l41-protection` then gives both speaker amplifiers their
  protection, with this phone's calibration from the `persist` partition, which
  is only read. `boot/tail/cs35l41-protection.conf` tells it about this phone.
- Programs see the speakers only when that has worked, and the kernel keeps the
  amplifiers off without it. The microphones do not depend on it.
- The settings are those of Android for this phone.

If there is no sound, look at `systemctl status komodo-sound
'cs35l41-protection@*'`.

## Calls, SMS and mobile data

Denial's own programs do the work: `dmail` for calls, SMS and data, `rfsd` for the
files the modem asks for, `callaudio` for the sound of a call. This folder adds
what is different on this phone:

- `modem/komodo-modem.c` starts the modem, which on Android a closed program
  called `cbd` does. The modem has no program of its own in it, so each time the
  phone sends it one from the `modem_b` partition, with the calibration from
  `efs`. `dmail` starts it, and again if the modem stops.
- `google-modem-wwan`, from komodo-kernel, gives Google's modem driver the
  interface that Denial's programs expect.
- `boot/tail/dmail/device.toml` and `rfsd.conf` say where things are.
- `boot/tail/ucm2/komodo/VoiceCall.conf` is the sound of a call: which speaker,
  the volume, mute, and what the echo canceller needs. komodo-kernel's driver
  sends the echo canceller Android's own tuning for each speaker, `HANDSET.dat`
  and `HANDSFREE.dat`, which come from the factory image too.

The partitions with the IMEI and the calibration are only read. What the modem
saves goes to `/var/lib/rfsd`.

The messages between phone and modem are not published. They are known from
Denial's driver for the Pixel 6, and from reading what `cbd` sends.

If the other side hears itself, look for `call tuning` and `Handsfree` in the
kernel log, and for `holding hw` in `journalctl --user -u callaudio`.

If there is no network, look at `systemctl status komodo-modem dmail 'rfsd@*'`.

## Sleep

With the screen off the processor already rests in its deep idle states. Full
sleep, which saves more, stays off: only the phone's own drivers can show whether
it comes back from it. This tries it carefully, once everything else works:

```sh
sudo /usr/lib/modules/$(uname -r)/libexec/sleep-test
```

It rehearses step by step, then sleeps for 20 seconds, writes down each step
before it starts, and says how to turn sleep on if it worked. It changes no
setting itself.

## Test

```sh
devices/komodo/tests/images-test.sh IMAGES SOURCE_TREE
devices/komodo/tests/startup-test.sh SOURCE_TREE BUSYBOX
devices/komodo/tests/flash-test
devices/komodo/tests/sleep-test.sh SOURCE_TREE TOOLS
```

The first starts the built images themselves and tries to write to every
protected partition. The second needs no images.
The third tests `flash-phone` with the real fastboot and a pretend phone.
The last runs `sleep-test` on the real kernel, without the phone's drivers.

The second runs all three startup steps in an emulator, from a disk with the phone's partition
names and 4096-byte sectors. The emulator is no Pixel: generic drivers stand
in for the phone's, and it has no USB device port, so fastboot is only tested
up to the point where the kernel accepts it.
