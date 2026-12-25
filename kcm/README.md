# fastface KDE Plasma 6 Settings Module (KCM)

Native Plasma 6 `KQuickConfigModule` with a Kirigami `FormCard` interface for managing `fastfaced` over its local Unix socket (`/run/fastface/fastfaced.sock`).

## What It Provides

- **Hardware & Daemon Status**: Live connection status, stable IR/RGB `/dev/v4l/by-path/...` camera device paths, and the active recognition model.
- **Enrolled Face**: Enrolled IR/RGB template counts for the current user, **Enroll**, **Test Verify**, and **Delete** actions, plus live verification feedback (latency ms, identity similarity, liveness score, blink fast-confirm, and dark IR-only mode).
- **Supplementary Authentication**: Extra steps for `sudo` and admin prompts, on top of the always-required face: raised hand (on by default), head turn, fingerprint, Enter key. The first face setup ends by asking which to use.
- **Face Detection Options**: Dark IR-only fallback, SSH/remote session bypass, and locking the screen on a suspected spoof or unknown face.
- **Advanced camera options** (collapsed): infrared flash, starting the camera early, and keeping it awake on mains power.

Except for the SSH switch, these are saved for all users in `/var/lib/fastface/options` by `fastface-pam-ctl option`, after authentication, and take effect at once.

## Dependencies

Because immutable hosts (such as Aurora) do not ship Qt6/KF6 development headers on the base image, build the KCM inside your Fedora toolbox container:

```sh
toolbox run -c fedora-toolbox-44 sudo dnf install -y \
    cmake \
    extra-cmake-modules \
    qt6-qtbase-devel \
    qt6-qtdeclarative-devel \
    kf6-kcmutils-devel \
    kf6-ki18n-devel \
    kf6-kcoreaddons-devel \
    kf6-kirigami-addons-devel
```

## Build

From the repository root:

```sh
toolbox run -c fedora-toolbox-44 cmake -S kcm -B build/kcm -DCMAKE_INSTALL_PREFIX=/usr
toolbox run -c fedora-toolbox-44 cmake --build build/kcm -j
```

## Install

To install inside a writable `/usr` (or staging prefix with `DESTDIR`):

```sh
toolbox run -c fedora-toolbox-44 cmake --install build/kcm
```

For testing on an immutable host without modifying `/usr`, you can install into `~/.local` and point Qt/Plasma plugin discovery at it:

```sh
toolbox run -c fedora-toolbox-44 cmake -S kcm -B build/kcm -DCMAKE_INSTALL_PREFIX="$HOME/.local"
toolbox run -c fedora-toolbox-44 cmake --build build/kcm -j
toolbox run -c fedora-toolbox-44 cmake --install build/kcm
```

Then export plugin/data paths before launching (adjust `lib64` if your distro uses `lib`):

```sh
export QT_PLUGIN_PATH="$HOME/.local/lib64/qt6/plugins${QT_PLUGIN_PATH:+:$QT_PLUGIN_PATH}"
export XDG_DATA_DIRS="$HOME/.local/share:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
```

## Open Standalone

```sh
kcmshell6 kcm_fastface
```

When installed in the system plugin directory (`/usr/lib64/qt6/plugins/plasma/kcms/systemsettings/kcm_fastface.so`), it also appears under **System Settings → Security & Privacy → Face Authentication**.

If `fastfaced` is not running yet, the module opens cleanly in an offline state and shows instructions for starting the daemon.
