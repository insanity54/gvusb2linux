# AUR package

This directory contains an Arch/Manjaro AUR package for `gvusb2-dkms`.

Before submitting, publish the release asset referenced by `PKGBUILD`:

```text
https://github.com/insanity54/gvusb2linux/releases/download/v0.1.0/gvusb2-0.1.0-source.tar.gz
```

Its SHA-256 must match `sha256sums` in `PKGBUILD`.

To submit to the AUR:

```sh
git clone ssh://aur@aur.archlinux.org/gvusb2-dkms.git
cp PKGBUILD .SRCINFO gvusb2-dkms.install /path/to/gvusb2-dkms/
cd /path/to/gvusb2-dkms
makepkg --printsrcinfo > .SRCINFO
git add PKGBUILD .SRCINFO gvusb2-dkms.install
git commit -m "Add gvusb2-dkms 0.1.0"
git push
```

Users then install with:

```sh
yay -S gvusb2-dkms
sudo modprobe gvusb2
```

The package installs the DKMS source under `/usr/src/gvusb2-0.1.0`. The DKMS
`POST_INSTALL` hook installs `/etc/modprobe.d/gvusb2.conf` automatically.

Users need the kernel headers for their running kernel. On Arch this is
`linux-headers`; on Manjaro it is the matching package such as
`linux618-headers`. On Secure Boot systems the DKMS module must be signed or
Secure Boot disabled.
