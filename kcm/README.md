# fastface KDE Plasma 6 Settings Module (KCM)

Native Plasma 6 `KQuickConfigModule` with a Kirigami `FormCard` interface for managing `fastfaced` over its local Unix socket (`/run/fastface/fastfaced.sock`).

## What It Provides

- **Your Face**: Enrolled IR/RGB template counts for the current user, **Set Up Face**, **Test**, and **Delete** actions, plus live verification feedback (latency ms, identity similarity, liveness score, blink fast-confirm, and dark IR-only mode).
- **Enabled For**: Toggle face authentication for **Lock screen**, **Login**, and **sudo and admin prompts**.
- **Supplementary Authentication**: Extra steps for `sudo` and admin prompts, on top of the always-required face: raised hand (on by default), head turn, fingerprint, Enter key. The first face setup ends by asking which to use.
- **Face Detection Options**: Dark IR fallback, Skip on SSH, Lock on spoof, and Lock on unknown face.
- **Presence Monitoring**: Lock when away, check interval, and recheck delay when nobody is seen.
- **Advanced camera options** (collapsed): IR flash, start camera early, and keep camera awake on mains power.
- **System**: Live daemon connection status, stable IR/RGB `/dev/v4l/by-path/...` camera device paths, and the active recognition model.

System-wide daemon options (`dark-ir`, `lock-on-spoof`, `lock-on-impostor`, `flash`, `start-early`, `keep-awake`) are saved in `/var/lib/fastface/options` by `fastface-pam-ctl option` and take effect at once. **Presence Monitoring** is saved per user in `~/.config/fastface/settings.ini` and followed live by `fastface-hud`. "Skip on SSH" has no effect at present because remote sessions always skip face unlock unless the PAM option `no_ssh_bypass` is set.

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
