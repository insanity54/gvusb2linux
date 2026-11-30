# AUR package

This directory contains an Arch/Manjaro AUR package for `gvusb2-dkms`.

Before submitting, publish the release asset referenced by `PKGBUILD`:

```text
https://github.com/insanity54/gvusb2linux/releases/download/v0.1.0/gvusb2-0.1.0-source.tar.gz
```

Its SHA-256 must match `sha256sums` in `PKGBUILD`.

To submit to the AUR manually:

```sh
git clone ssh://aur@aur.archlinux.org/gvusb2-dkms.git
cp PKGBUILD .SRCINFO gvusb2-dkms.install /path/to/gvusb2-dkms/
cd /path/to/gvusb2-dkms
makepkg --printsrcinfo > .SRCINFO
git add PKGBUILD .SRCINFO gvusb2-dkms.install
git commit -m "Add gvusb2-dkms 0.1.0"
git push
```

This can also be automated after each GitHub Release. Add an `AUR_SSH_KEY`
GitHub Actions secret containing an SSH private key whose public half is
registered as an AUR account key. Then publishing a GitHub Release triggers
`.github/workflows/aur-publish.yml`, which downloads the release asset,
recomputes `sha256sums`, regenerates `.SRCINFO`, and pushes the package. The
workflow uses the `aur` GitHub environment, so you can require an approval
before it pushes if you want.

The local dry-run form is:

```sh
TAG=v0.1.0 \
RELEASE_ASSET_URL=https://example.invalid/gvusb2-0.1.0-source.tar.gz \
DRY_RUN=1 ./packaging/arch/publish-aur.sh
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
