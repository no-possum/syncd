#!/bin/bash
# Usage: .github/scripts/build-apt-repo.sh DEB_DIR OUT_DIR
# Builds a signed apt repository from the .deb files in DEB_DIR, using the
# default secret key in the current GnuPG home. Needs apt-utils and gpg.
set -euo pipefail
debs=$(realpath "$1")
mkdir -p "$2/pool/main"
cd "$2"
cp "$debs"/*.deb pool/main/
for arch in amd64 arm64; do
	mkdir -p "dists/stable/main/binary-$arch"
	apt-ftparchive --arch "$arch" packages pool > "dists/stable/main/binary-$arch/Packages"
	gzip -9kf "dists/stable/main/binary-$arch/Packages"
done
apt-ftparchive \
	-o APT::FTPArchive::Release::Origin=syncd \
	-o APT::FTPArchive::Release::Suite=stable \
	-o APT::FTPArchive::Release::Codename=stable \
	-o APT::FTPArchive::Release::Components=main \
	-o APT::FTPArchive::Release::Architectures='amd64 arm64' \
	release dists/stable > Release.tmp
mv Release.tmp dists/stable/Release
gpg --batch --yes --clearsign -o dists/stable/InRelease dists/stable/Release
gpg --batch --yes -abs -o dists/stable/Release.gpg dists/stable/Release
gpg --armor --export > syncd.asc
