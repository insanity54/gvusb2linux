#!/usr/bin/env bash
# Update PKGBUILD/.SRCINFO from a GitHub release asset and push to the AUR.
set -euo pipefail

tag=${TAG:?TAG is required}
pkgver=${tag#v}
asset_url=${RELEASE_ASSET_URL:?RELEASE_ASSET_URL is required}

pkgdir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(cd "$pkgdir/../.." && pwd)
aur_repo=${AUR_REPO:-ssh://aur@aur.archlinux.org/gvusb2-dkms.git}
dry_run=${DRY_RUN:-0}

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

echo "Publishing AUR package for $tag (pkgver=$pkgver)"

curl -fsSL "$asset_url" -o "$tmp/source.tar.gz"
checksum=$(sha256sum "$tmp/source.tar.gz" | awk '{print $1}')
echo "Release asset SHA-256: $checksum"

sed -i "s/^pkgver=.*/pkgver=${pkgver}/" "$pkgdir/PKGBUILD"
sed -i 's/^pkgrel=.*/pkgrel=1/' "$pkgdir/PKGBUILD"
sed -i "s/^sha256sums=.*/sha256sums=('${checksum}')/" "$pkgdir/PKGBUILD"

# makepkg refuses to run as root, so regenerate .SRCINFO as an unprivileged user.
original_owner=$(stat -c '%u:%g' "$repo_root")
if [ "$(id -u)" -eq 0 ]; then
  useradd -m aurpkg 2>/dev/null || true
  chown -R aurpkg:aurpkg "$repo_root"
  runuser -u aurpkg -- bash -c 'cd "$1" && makepkg --printsrcinfo > .SRCINFO' _ "$pkgdir"
  chown -R "$original_owner" "$repo_root"
else
  (cd "$pkgdir" && makepkg --printsrcinfo > .SRCINFO)
fi

echo '--- updated .SRCINFO ---'
cat "$pkgdir/.SRCINFO"

if [ "$dry_run" = 1 ]; then
  echo 'DRY_RUN=1; skipping AUR push.'
  exit 0
fi

if [ -n "${AUR_SSH_KEY:-}" ]; then
  mkdir -p "$HOME/.ssh"
  printf '%s\n' "$AUR_SSH_KEY" > "$HOME/.ssh/id_ed25519"
  chmod 600 "$HOME/.ssh/id_ed25519"
  ssh-keyscan aur.archlinux.org >> "$HOME/.ssh/known_hosts" 2>/dev/null || true
fi

git clone "$aur_repo" "$tmp/aur"
cp "$pkgdir/PKGBUILD" "$pkgdir/.SRCINFO" "$pkgdir/gvusb2-dkms.install" "$tmp/aur/"

cd "$tmp/aur"
git config user.name "${AUR_COMMIT_NAME:-GV-USB2 CI}"
git config user.email "${AUR_COMMIT_EMAIL:-gvusb2-ci@users.noreply.github.com}"
git add PKGBUILD .SRCINFO gvusb2-dkms.install

if git diff --cached --quiet; then
  echo 'AUR package is already up to date.'
  exit 0
fi

git commit -m "Update gvusb2-dkms to $pkgver"
git push origin HEAD:master
echo "Pushed $pkgver to AUR."
