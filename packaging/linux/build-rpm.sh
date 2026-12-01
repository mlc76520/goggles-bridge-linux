#!/usr/bin/env bash
# Build the Fedora RPM from the working tree (tracked and new, non-ignored files).
# Needs rpm-build, libdrm-devel, libglvnd-devel, nv-codec-headers and RPM Fusion's ffmpeg-devel.
# Result: work/rpm/RPMS/x86_64/goggles-bridge-*.rpm
set -eu
ROOT="$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)"
# upstream version + Linux port revision: 0.3.2+linux1 is this port built on upstream 0.3.2.
# Bump LINUX_REV for a new port release on the same upstream version.
LINUX_REV=2
VERSION=$(sed -n "s/^__version__ = '\(.*\)'/\1/p" "$ROOT/goggles_bridge/__init__.py")+linux$LINUX_REV
TOP="$ROOT/work/rpm"
mkdir -p "$TOP/SOURCES"
cd "$ROOT"
git ls-files -co --exclude-standard -z | grep -zv '^work/' |
    tar --null -T - --transform "s,^,goggles-bridge-$VERSION/," -czf "$TOP/SOURCES/goggles-bridge-$VERSION.tar.gz"
rpmbuild -bb --define "_topdir $TOP" --define "gb_version $VERSION" packaging/linux/goggles-bridge.spec
ls -1 "$TOP"/RPMS/*/goggles-bridge-"$VERSION"-*.rpm
