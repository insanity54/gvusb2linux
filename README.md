# GV-USB2 Linux driver

[![CI](https://github.com/insanity54/gvusb2linux/actions/workflows/ci.yml/badge.svg)](https://github.com/insanity54/gvusb2linux/actions/workflows/ci.yml)

Out-of-tree Linux driver for the I-O DATA GV-USB2 (`04bb:0532`), a composite
/S-video capture device built around an STK1150 bridge and a Techwell TW9910
decoder. This is a clean rewrite inspired by Isaac Lozano's
[GV-USB2-Driver](https://github.com/Isaac-Lozano/GV-USB2-Driver), not a copy of
it.

The module provides:

- V4L2 video capture (`/dev/video*`) with NTSC and PAL support, composite and
  S-video inputs, and UYVY 720x480 / 720x576 output.
- ALSA audio capture (48 kHz, stereo, S16_LE) on a dynamically allocated card
  index.
- Correct teardown for unplug, suspend and resume.
- Bounded, error-checked USB control transfers and I²C transfers.
- Altsettings and endpoints discovered from USB descriptors instead of being
  hardcoded.

## Known fixes versus the reference driver

| Reference problem | This driver |
| --- | --- |
| Use-after-free on unplug/suspend | `usb_get_dev()` is held until the V4L2/ALSA release callbacks run; URBs are killed before buffers are freed. |
| Missing suspend/resume | Both interfaces stop their streams on suspend and reinitialise hardware on resume. |
| ALSA forced index `0` (`-EBUSY`) | `index = -1` by default, so ALSA picks the first free slot. |
| Lock leak when URB submit fails | Partial submissions are cancelled before returning an error. |
| Removed `wait_prepare` / `wait_finish` vb2 ops | Not used; `vb2_queue.lock` is used instead, so Linux 7 builds continue to work. |
| Unchecked errors and hardcoded interfaces | Every control transfer, I²C transfer, `usb_set_interface()` and URB submission is checked; endpoints/altsettings are found by descriptor. |
| NTSC top-half-only / PAL empty bottom | The TW9910's own cropping is kept in sync with the STK1150 capture window; both 240- and 288-line field modes are programmed. |
| Choppy audio | 4 URBs x 256 isochronous packets, ALSA-managed buffers, and period notifications from the URB callback. |
| Stale framebuffer chunks / `video buffer overrun` spam | The decoder's overscan lines (244 per NTSC field) are discarded instead of being written past the 720x480 plane; incomplete frames are returned as `VB2_BUF_STATE_ERROR` and recycled buffers are cleared before reuse. |
| Brief blocky frames from lost USB packets | Bad isochronous packets and packet-counter desyncs mark the whole frame for drop, so userspace discards it instead of displaying a frame with missing bytes. |

## Requirements

- Kernel headers/build tree for the running kernel (on Manjaro:
  `sudo pacman -S "linux618-headers=$(uname -r)"` or the matching package).
- `make`, `gcc`, and `depmod` (normally provided by `base-devel`).
- No external `tw9910` module is needed: the TW9910 is programmed directly
  over the STK1150's bit-banged I²C bus.
- Audio is handled by this module's own ALSA driver on the AudioStreaming
  interface, not by `snd-usb-audio`. On recent kernels `snd-usb-audio` wedges
  on this device. The included `gvusb2-modprobe.conf` disables
  `snd-usb-audio` for VID `04bb` / PID `0532` only; other USB audio devices
  are unaffected. Install it with DKMS or manually (see below).

## Manual build and load

```sh
make
sudo make modules_install
sudo depmod -a
sudo install -D -m 0644 gvusb2-modprobe.conf /etc/modprobe.d/gvusb2.conf
sudo rmmod snd_usb_audio 2>/dev/null || true
sudo modprobe gvusb2
dmesg | tail -n 30
```

Use `modprobe`, not `insmod`: the module needs `videodev`, `videobuf2-v4l2`,
`videobuf2-vmalloc` and `snd-pcm` loaded first, and only `modprobe` resolves
those dependencies from the module dependency database. Installing the module
and running `depmod` above makes it visible to `modprobe` (and to the automatic
probe on device plug).

If `snd-usb-audio` was already loaded, its module options cannot be changed at
runtime: close any apps using it, run the `rmmod` above, then unplug and replug
the GV-USB2 once. Unload our module with:

```sh
sudo rmmod gvusb2
```

Module parameters:

```sh
sudo modprobe gvusb2 standard=pal gvusb2_debug=1 index=-1
```

- `standard`: `ntsc` (default) or `pal`. This is the default standard at
  probe time; it can still be changed later with `v4l2-ctl --set-standard`.
- `gvusb2_debug`: set to `1` for verbose register/URB diagnostics.
- `index` / `id`: standard ALSA card parameters.

## DKMS install

With `dkms` installed:

```sh
sudo cp -r . /usr/src/gvusb2-0.1.0
sudo dkms add -m gvusb2 -v 0.1.0
sudo dkms build -m gvusb2 -v 0.1.0
sudo dkms install -m gvusb2 -v 0.1.0
```

DKMS also installs `/etc/modprobe.d/gvusb2.conf`. After a kernel upgrade it
will rebuild the module automatically. The module should load automatically
when the device is plugged in; if not, run `sudo modprobe gvusb2`.

If `snd-usb-audio` was already loaded before installing, its options are
stale. Close audio applications, run `sudo rmmod snd_usb_audio`, then replug
the GV-USB2 once so `gvusb2-audio` claims the streaming interface.

## Arch / Manjaro AUR package

Packaging for an AUR `gvusb2-dkms` package is in `packaging/arch`. Once it is
published, install with:

```sh
yay -S gvusb2-dkms
sudo modprobe gvusb2
```

Install the kernel headers matching your running kernel first (`linux-headers`
on Arch, for example `linux618-headers` on Manjaro).

## Hardware test plan

Video:

```sh
v4l2-ctl --list-devices
v4l2-ctl -d /dev/video0 --list-formats-ext
v4l2-ctl -d /dev/video0 --get-standard
v4l2-ctl -d /dev/video0 --set-standard pal      # or ntsc-m
v4l2-ctl -d /dev/video0 --set-input 0           # composite
v4l2-ctl -d /dev/video0 --stream-mmap --stream-count=30 --stream-to=gvusb2.yuv
ffplay -f rawvideo -pixel_format uyvy422 -video_size 720x576 gvusb2.yuv
```

Use `-video_size 720x480` for NTSC. Confirm that the full frame is filled, not
just the top or bottom half, and that fields are interleaved correctly.

Audio:

```sh
arecord -l
arecord -D hw:GV-USB2,0 -f S16_LE -r 48000 -c 2 -d 5 gvusb2.wav
aplay gvusb2.wav
```

In OBS, add a **Video Capture Device (V4L2)** on the GV-USB2 video node and an
**Audio Input Capture (PulseAudio)** source. Select the source whose properties
show `alsa.driver_name = "gvusb2"` (check with `pactl list sources`); its card
number may change after `snd-usb-audio` is disabled, so do not hardcode
`alsa.card = 5`. Do **not** use the **Audio Capture Device (ALSA)** plugin
source or any `-01.analog-stereo` source from `snd-usb-audio`; both will hang
or be silent.

Simultaneous capture: run `v4l2-ctl --stream-mmap` and `arecord` at the same
time and check that neither stream develops gaps.

Lifetime tests:

1. Start video and audio capture, then unplug the device. `dmesg` must show no
   warnings/OOPS, and both capture commands should exit cleanly.
2. Plug the device back in and verify it re-probes.
3. `systemctl suspend`, resume, then restart both captures.
4. With capture running, `sudo rmmod gvusb2`; the module must unload without a
   WARN, and capture processes should terminate with an I/O error.

## Hardware-dependent areas

The register tables in `gvusb2-core.c` and `gvusb2-video.c` come from the
reference driver and still need real-hardware confirmation. If the image is
geometrically wrong, the most likely places to tune are:

- `gvusb2_tw9910_init[]` in `gvusb2-video.c` (decoder register defaults);
- `gvusb2_video_program_window()` (STK1150 `0x0110`-`0x0117` window registers);
- `gvusb2_video_status()` (field boundary sequencing).

If audio has gaps, increase `GVUSB2_AUDIO_PKTS_PER_URB` in `gvusb2.h` or
adjust `gvusb2_audio_hw.period_bytes_min/max` in `gvusb2-audio.c`.

## License and redistribution

GPL-2.0-only; the full text is in `LICENSE`. Register knowledge, boot sequences
and register tables are derived from Isaac Lozano's reverse-engineered
[GV-USB2-Driver](https://github.com/Isaac-Lozano/GV-USB2-Driver), which is
dual-licensed `GPL-2.0-only OR BSD-3-Clause`. This project uses the GPL option;
the original copyright notice is preserved in `NOTICE`. The implementation was
rewritten around modern kernel lifecycles and error handling.

You can redistribute the source or a DKMS source tarball as-is, provided you
keep `LICENSE`, `NOTICE` and the SPDX headers. There are no binary blobs or
proprietary build tools.

End-user installation needs only:

- kernel headers matching the running kernel, plus `make` and `gcc`;
- `dkms` (recommended, for automatic rebuilds after kernel upgrades);
- root access to install the module and `/etc/modprobe.d/gvusb2.conf`.

The DKMS `POST_INSTALL` hook installs the modprobe config automatically. No
manual sysfs binding or udev rule is needed. On Secure Boot systems the
out-of-tree module must be signed with a key the machine trusts (or Secure
Boot disabled), and loading it will taint the kernel as usual for external
modules. Because kernel module ABIs are version-specific, source + DKMS is the
practical redistribution format; a distro package would simply wrap the DKMS
commands above.
