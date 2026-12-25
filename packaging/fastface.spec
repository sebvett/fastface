Name:           fastface
Version:        0.2.0
# CI passes its run number, so every push to main is an update dnf will offer.
Release:        1%{?build_number:.%{build_number}}%{?dist}
Summary:        Dual-camera (850 nm IR + RGB) face authentication for Linux
License:        MIT
URL:            https://github.com/sebvett/fastface
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  gcc
BuildRequires:  gcc-c++
BuildRequires:  make
BuildRequires:  cmake
BuildRequires:  extra-cmake-modules
BuildRequires:  pam-devel
# Only for the tests; loaded at run time, and only for colour cameras that send MJPG.
BuildRequires:  turbojpeg
BuildRequires:  systemd-rpm-macros
BuildRequires:  qt6-qtbase-devel
BuildRequires:  qt6-qtdeclarative-devel
BuildRequires:  layer-shell-qt-devel
BuildRequires:  kf6-kglobalaccel-devel
BuildRequires:  wayland-devel
BuildRequires:  kf6-kcmutils-devel
BuildRequires:  kf6-ki18n-devel
BuildRequires:  kf6-kcoreaddons-devel
BuildRequires:  kf6-kirigami-addons-devel

Requires:       onnxruntime
Requires:       pam
Requires:       polkit
Requires:       curl
Requires:       unzip
Recommends:     turbojpeg

%description
Low-latency, continuous-video, dual-camera (850 nm IR + RGB) face authentication
for Linux written in C11. Features parallel V4L2 MMAP streaming, OLS-calibrated
stereo parallax liveness, TPM 2.0 template/KWallet sealing via systemd-creds,
and automatic SSH/remote bypass.

%package hud
Summary:        Native Qt6/LayerShellQt HUD showing sudo steps for fastface
Requires:       %{name} = %{version}-%{release}
Requires:       layer-shell-qt

%description hud
Minimal top-center Wayland overlay anchored under the laptop camera bezel with
animated scanning bar, caller/command display, and the steps still needed for
sudo and pkexec (face and raised hand by default).

%package kcm
Summary:        KDE Plasma 6 System Settings module for fastface
Requires:       %{name} = %{version}-%{release}
Requires:       kf6-kirigami-addons

%description kcm
Native Plasma 6 System Settings module (Security & Privacy -> Face Authentication)
with unified 1-click enrollment + 360-degree stereo parallax calibration and
one-click PAM enable/disable toggle.

%prep
%autosetup

%build
# Core C binaries + PAM module
%make_build PAM_LIB=-lpam

# Native Qt6 / LayerShellQt HUD
cmake -S hud -B build/hud -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=%{_prefix}
cmake --build build/hud %{?_smp_mflags}

# Native KDE Plasma 6 System Settings KCM
cmake -S kcm -B build/kcm -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=%{_prefix}
cmake --build build/kcm %{?_smp_mflags}

%install
# Core binaries & PAM
install -D -m 0755 build/fastface %{buildroot}%{_bindir}/fastface
install -D -m 0755 build/fastfaced %{buildroot}%{_bindir}/fastfaced
install -D -m 0755 deploy/fastface-fetch-models %{buildroot}%{_bindir}/fastface-fetch-models
install -D -m 0755 deploy/fastface-pam-ctl %{buildroot}%{_libexecdir}/fastface-pam-ctl
install -D -m 0755 build/fastface-enroll-helper %{buildroot}%{_libexecdir}/fastface-enroll-helper
install -D -m 0644 deploy/fastface.sysusers %{buildroot}%{_sysusersdir}/fastface.conf
install -D -m 0755 build/pam_fastface.so %{buildroot}%{_libdir}/security/pam_fastface.so
install -D -m 0644 deploy/uk.sebvett.fastface.policy %{buildroot}%{_datadir}/polkit-1/actions/uk.sebvett.fastface.policy

# Manual pages (rpm compresses them, hence the wildcards in %files)
for page in man/*.1 man/*.8; do
    install -D -m 0644 "$page" "%{buildroot}%{_mandir}/man${page##*.}/${page##*/}"
done

# Runtime / state directories
install -d -m 0755 %{buildroot}%{_sharedstatedir}/fastface
install -d -m 0755 %{buildroot}%{_sharedstatedir}/fastface/models
install -d -m 0755 %{buildroot}%{_sharedstatedir}/fastface/devices
# templates/ and secrets/ are created by systemd for the daemon's user (StateDirectory=).

# Systemd system unit (rewrite /usr/local/bin -> /usr/bin)
install -d -m 0755 %{buildroot}%{_unitdir}
sed 's|/usr/local/bin/fastfaced|%{_bindir}/fastfaced|g' deploy/fastfaced.service \
    > %{buildroot}%{_unitdir}/fastfaced.service
chmod 0644 %{buildroot}%{_unitdir}/fastfaced.service

# HUD binary + systemd user unit
install -D -m 0755 build/hud/fastface-hud %{buildroot}%{_bindir}/fastface-hud
install -d -m 0755 %{buildroot}%{_userunitdir}
sed 's|/usr/local/bin/fastface-hud|%{_bindir}/fastface-hud|g' deploy/fastface-hud.service \
    > %{buildroot}%{_userunitdir}/fastface-hud.service
chmod 0644 %{buildroot}%{_userunitdir}/fastface-hud.service

# KDE Plasma 6 KCM
DESTDIR=%{buildroot} cmake --install build/kcm

%check
make test

%post
%systemd_post fastfaced.service

%preun
if [ "$1" -eq 0 ] && %{_libexecdir}/fastface-pam-ctl status >/dev/null 2>&1; then
    # Removed, not upgraded: take fastface out of /etc/pam.d. Passwords work even if this fails.
    %{_libexecdir}/fastface-pam-ctl disable || :
fi
%systemd_preun fastfaced.service

%postun
%systemd_postun_with_restart fastfaced.service

%post hud
%systemd_user_post fastface-hud.service

%preun hud
%systemd_user_preun fastface-hud.service

%files
%license LICENSE
%doc README.md SPEC.md docs/SECURITY_AUDIT.md docs/METHODOLOGY.md
%{_bindir}/fastface
%{_bindir}/fastfaced
%{_bindir}/fastface-fetch-models
%{_libexecdir}/fastface-pam-ctl
%{_libexecdir}/fastface-enroll-helper
%{_sysusersdir}/fastface.conf
%{_libdir}/security/pam_fastface.so
%{_unitdir}/fastfaced.service
%{_datadir}/polkit-1/actions/uk.sebvett.fastface.policy
%dir %{_sharedstatedir}/fastface
%dir %{_sharedstatedir}/fastface/models
%dir %{_sharedstatedir}/fastface/devices
%{_mandir}/man1/fastface.1*
%{_mandir}/man8/fastfaced.8*
%{_mandir}/man8/pam_fastface.8*
%{_mandir}/man8/fastface-pam-ctl.8*
%{_mandir}/man8/fastface-enroll-helper.8*
%{_mandir}/man8/fastface-fetch-models.8*

%files hud
%{_bindir}/fastface-hud
%{_userunitdir}/fastface-hud.service
%{_mandir}/man1/fastface-hud.1*

%files kcm
%{_libdir}/qt6/plugins/plasma/kcms/systemsettings/kcm_fastface.so
%{_datadir}/applications/kcm_fastface.desktop
%{_datadir}/icons/hicolor/scalable/apps/fastface.svg

%changelog
* Thu Dec 24 2026 Sebastian Vetterlein <dev@sebvett.uk> - 0.2.0-1
- Security: changing the enrolled face now needs authentication; the daemon no longer runs as root
- Security: every accepted frame must match the owner, look live and be seen by both cameras
- Security: face unlock uses only the cameras it was set up with; lockout after 5 failed matches
- Changed: sudo and admin prompts ask for face and raised hand by default, not the Enter key
- New: first face setup ends by asking how sudo and admin prompts should be approved
- New: the camera starts as the display of a locked laptop wakes, so most of the wait is over before you unlock
- New: faster face check from cold
- New: "Lock when away", off by default (experimental)
- Fixed: the Delete confirmation in System Settings opened out of view
- New: raised hand, head turn and fingerprint steps for sudo and admin prompts, always on top of the face
- New: Esc cancels at every step
- New: guided face setup with live preview

* Mon Dec 21 2026 Sebastian Vetterlein <dev@sebvett.uk> - 0.1.0-1
- Initial release: dual-camera IR+RGB auth, parallax calibration, Qt6 LayerShellQt HUD, Plasma 6 KCM, TPM 2.0 sealing
