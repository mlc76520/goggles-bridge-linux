# Fedora package of the Linux port. Build with packaging/linux/build-rpm.sh.
# Build dependencies come partly from RPM Fusion (ffmpeg-devel with NVENC).
Name:           goggles-bridge
Version:        %{?gb_version}%{!?gb_version:0.3.2+linux2}
Release:        1%{?dist}
Summary:        Use DJI Goggles 2 / Integra as a PC monitor over USB (Virtual Flight), Linux port
License:        GPL-3.0-only
URL:            https://github.com/Ammaar-Alam/goggles-bridge
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  gcc make pkgconfig python3
BuildRequires:  pkgconfig(libdrm) pkgconfig(egl) pkgconfig(opengl)
BuildRequires:  pkgconfig(libavcodec) pkgconfig(libavformat) pkgconfig(libavutil) pkgconfig(ffnvcodec)
BuildRequires:  systemd-rpm-macros
Requires:       python3 python3-pyusb python3-gobject
Requires:       gstreamer1-plugins-base gstreamer1-plugins-good pipewire-gstreamer
Requires:       ffmpeg libnotify util-linux systemd
Requires:       hicolor-icon-theme

%description
Linux port (KMS monitor, direct capture, packaging) of Ammaar-Alam's goggles-bridge; the version
is the upstream version it builds on plus the port's revision.

Streams the desktop to DJI Goggles 2 / Integra in DJI Virtual Flight mode, as H.264 over USB.
On Linux it can turn an empty GPU output into a real 1920x1080@100 monitor for the goggles
(forced EDID) and capture it straight from KMS, with NVENC encoding (NVIDIA GPUs).

gb-kms-fd is installed with cap_sys_admin: it hands KMS framebuffers to the capture helper,
so local users can read the screen contents through it.

%prep
%autosetup

%build
%make_build -C tools/linux/gb-kms-capture CFLAGS="%{optflags}" LDFLAGS="%{build_ldflags}"
python3 tools/linux/make_edid.py goggles-1080p100.bin

%install
d=%{buildroot}%{_datadir}/%{name}
install -d $d/scripts/linux
cp -a goggles_bridge $d/
find $d -name __pycache__ -prune -exec rm -rf {} +
rm -f $d/goggles_bridge/mac_capture.swift
install -m 644 scripts/stream_desktop.py $d/scripts/
install -m 755 scripts/linux/goggles-bridge-toggle.sh $d/scripts/linux/
install -d %{buildroot}%{_bindir}
ln -s ../share/%{name}/scripts/linux/goggles-bridge-toggle.sh %{buildroot}%{_bindir}/goggles-bridge
cat > %{buildroot}%{_bindir}/goggles-bridge-stream <<'SH'
#!/bin/sh
exec /usr/bin/python3 -u %{_datadir}/%{name}/scripts/stream_desktop.py "$@"
SH
chmod 755 %{buildroot}%{_bindir}/goggles-bridge-stream

install -d %{buildroot}%{_libexecdir}/%{name}
install -m 755 tools/linux/gb-kms-capture/gb-kms-capture tools/linux/gb-kms-capture/gb-kms-fd \
    %{buildroot}%{_libexecdir}/%{name}/
install -m 755 tools/linux/goggles-output.sh %{buildroot}%{_libexecdir}/%{name}/goggles-output
install -D -m 644 goggles-1080p100.bin %{buildroot}%{_prefix}/lib/firmware/edid/goggles-1080p100.bin
install -D -m 644 packaging/linux/goggles-output.service %{buildroot}%{_unitdir}/goggles-output.service
install -D -m 644 packaging/linux/goggles-bridge.service %{buildroot}%{_userunitdir}/goggles-bridge.service
install -D -m 644 packaging/linux/goggles-output.sysconfig %{buildroot}%{_sysconfdir}/sysconfig/goggles-output
install -D -m 644 scripts/linux/60-dji-goggles.rules %{buildroot}%{_udevrulesdir}/60-dji-goggles.rules
install -D -m 644 packaging/linux/goggles-bridge.desktop %{buildroot}%{_datadir}/applications/goggles-bridge.desktop
install -D -m 644 packaging/linux/goggles-bridge-games.desktop %{buildroot}%{_datadir}/applications/goggles-bridge-games.desktop
install -D -m 644 goggles_bridge/app/ui/icon.svg %{buildroot}%{_datadir}/icons/hicolor/scalable/apps/goggles-bridge.svg

%post
%systemd_post goggles-output.service
# goggles-output.service moved from graphical.target to the goggles' device unit: refresh the
# links of an installation that had it enabled
if [ $1 -gt 1 ] && systemctl is-enabled --quiet goggles-output.service 2>/dev/null; then
    systemctl reenable goggles-output.service >/dev/null 2>&1 || :
fi
udevadm control --reload >/dev/null 2>&1 || :
udevadm trigger --subsystem-match=usb --attr-match=idVendor=2ca3 >/dev/null 2>&1 || :
%systemd_user_post goggles-bridge.service

%preun
%systemd_preun goggles-output.service
%systemd_user_preun goggles-bridge.service

%postun
%systemd_postun goggles-output.service

%files
%license LICENSE
%doc README.md
%{_bindir}/goggles-bridge
%{_bindir}/goggles-bridge-stream
%{_datadir}/%{name}
%dir %{_libexecdir}/%{name}
%{_libexecdir}/%{name}/gb-kms-capture
%caps(cap_sys_admin=ep) %{_libexecdir}/%{name}/gb-kms-fd
%{_libexecdir}/%{name}/goggles-output
%{_prefix}/lib/firmware/edid/goggles-1080p100.bin
%{_unitdir}/goggles-output.service
%{_userunitdir}/goggles-bridge.service
%config(noreplace) %{_sysconfdir}/sysconfig/goggles-output
%{_udevrulesdir}/60-dji-goggles.rules
%{_datadir}/applications/goggles-bridge.desktop
%{_datadir}/applications/goggles-bridge-games.desktop
%{_datadir}/icons/hicolor/scalable/apps/goggles-bridge.svg
