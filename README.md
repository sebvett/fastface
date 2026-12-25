# fastface

**Unlocks in under 400ms.**

Face unlock for Linux laptops with an infrared camera. Look at your screen to unlock it, and raise a hand to approve `sudo`.

- **Fast:** as little as 117 ms on the lock screen. [How it was measured](docs/METHODOLOGY.md)
- **Light:** 10× less memory and 34× smaller models than `irlume`
- **Deliberate:** `sudo` and admin prompts need your face and a raised hand, which no program can fake
- **Private:** everything runs on your laptop, and no photos of you are stored
- **Native:** built for KDE Plasma 6, with its own System Settings page

## Install

You need a laptop with an infrared and a colour camera, the kind sold for Windows Hello.

### Fedora, Aurora and Bazzite

```sh
sudo curl -fsSL https://sebvett.github.io/fastface/fastface.repo -o /etc/yum.repos.d/fastface.repo
sudo dnf install fastface fastface-hud fastface-kcm
# (or on rpm-ostree / Aurora: sudo rpm-ostree install fastface fastface-hud fastface-kcm)

sudo fastface-fetch-models
sudo systemctl enable --now fastfaced.service
systemctl --user enable --now fastface-hud.service
```

Then open **System Settings → Security & Privacy → Face Authentication**:

1. Click **Set Up Face**. Follow the dot with your head, then lean back and in.
2. Choose how to approve `sudo` and admin prompts. Face and raised hand is recommended.
3. Under **Enabled For**, switch on **Lock screen**, **Login** and **sudo and admin prompts**.

### From source

Requires `gcc`, `make`, `libonnxruntime.so.1` (system or bundled), and `libpam.so.0`. For the Qt6 HUD and Plasma 6 KCM, build inside a container/toolbox with `cmake`, `extra-cmake-modules`, `qt6-qtbase-devel`, `qt6-qtdeclarative-devel`, `layer-shell-qt-devel`, `kf6-kglobalaccel-devel`, `wayland-devel`, `kf6-kcmutils-devel`, `kf6-ki18n-devel`, `kf6-kcoreaddons-devel`, and `kf6-kirigami-addons-devel` (see [kcm/README.md](kcm/README.md)).

```sh
# Core C binaries + PAM module (zero warnings, -Wall -Wextra -Werror)
make

# Offline liveness + real-clip impostor regression suite
make test

# Qt6/LayerShellQt HUD
cmake -S hud -B build/hud -DCMAKE_BUILD_TYPE=Release
cmake --build build/hud -j$(nproc)
cp build/hud/fastface-hud build/fastface-hud

# Download the ONNX models into models/ (face detector, recognition, palm detector)
FASTFACE_MODEL_DIR=models ./deploy/fastface-fetch-models
```

Then run `./build/fastface discover` to check that both cameras are found, install, and set up your face in System Settings as above:

```sh
sudo ./deploy/install.sh
systemctl --user daemon-reload
systemctl --user enable --now fastface-hud.service
```

`deploy/install.sh` expects Fedora's PAM layout (`password-auth`, `system-auth`, `postlogin`); packaging definitions for Fedora, Arch, and Debian live under `packaging/`. `sudo ./deploy/uninstall.sh` puts everything back.

## Configure

Everything is in **System Settings → Security & Privacy → Face Authentication**.

| Setting | Default |
|---|---|
| Steps for `sudo` and admin prompts, on top of your face | Raised hand. Head turn, fingerprint and Enter key can be added or used instead |
| Dark IR fallback: unlock in the dark with infrared alone | On |
| Skip on SSH: remote sessions go straight to the password | On |
| Lock on spoof, lock on unknown face | Off |
| Lock when away | Off |

From a terminal, set the steps with `sudo /usr/libexec/fastface-pam-ctl factors face,hand` (`/usr/local/libexec` if built from source), using any of `hand`, `turn`, `finger` and `enter`.

To seal your face data with the TPM, pass `--in` explicitly (for example, `sudo fastface seal-templates --in /var/lib/fastface/templates/$USER.fftpl`, which writes `.cred` alongside it; the daemon also seals newly saved templates when started with `--tpm-seal`).

## FAQ

**What if it doesn't recognise me?**
Your password always works. Press `Esc` to go straight to it.

**Why raise a hand for `sudo`?**
So a prompt isn't approved just because you happened to be looking at the screen. Other programs can fake a key press, but not your hand.

**Does it work in the dark?**
Yes, with the infrared camera.

**What about glasses or a new look?**
Click **Set Up Face** again whenever you like. It replaces the old scan.

**Does it store pictures of me?**
No. It stores numbers calculated from your face, readable only by the system service.

**How hard is it to fool?**
It checks infrared against colour, depth and movement. The [security audit](docs/SECURITY_AUDIT.md) covers what has been tested and what hasn't.

**Can I keep using my fingerprint?**
Yes. On the lock screen it works alongside your face, and you can require it for `sudo`.

**How do I turn it off?**
Switch it off under **Enabled For**. Your original login settings are restored.

## More

[Methodology](docs/METHODOLOGY.md) · [Security audit](docs/SECURITY_AUDIT.md) · [Technical spec](SPEC.md) · [PAM guide](deploy/pam-snippets.md) · [Settings page](kcm/README.md)

## License

[MIT](LICENSE)
