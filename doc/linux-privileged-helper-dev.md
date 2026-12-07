# Linux privileged helper (developer guide)

Linux privileged helper path is the default when built. Pass `-DRPI_IMAGER_DISABLE_LINUX_HELPER=ON` at configure time to omit the helper. Opt out at runtime with `RPI_IMAGER_USE_LEGACY_INPROCESS=1` or `RPI_IMAGER_USE_LINUX_HELPER=0`.

AppImage shipping builds add embedded GPG signature verification and single-binary helper elevation; see [linux-appimage-signing.md](linux-appimage-signing.md).

## Build

```bash
cmake -S src -B build
cmake --build build
```

Produces `rpi-imager` and `rpi-imager-writer` in the build directory by default.

Optional: omit the helper:

```bash
cmake -S src -B build -DRPI_IMAGER_DISABLE_LINUX_HELPER=ON
```

Release AppImage fingerprint pinning:

```bash
cmake -S src -B build \
  -DRPI_IMAGER_TRUSTED_APPIMAGE_KEY_FINGERPRINTS="YOURGPGFINGERPRINT"
```

## Runtime

**Polkit path** (unprivileged GUI — default when the helper is built):

```bash
./build/rpi-imager
```

**AppImage** (recommended for end users): run the signed AppImage directly. Privileged operations launch `pkexec $APPIMAGE --privileged-helper …` (no separate writer binary in the AppDir).

**Opt out** (legacy in-process I/O, e.g. for comparison):

```bash
export RPI_IMAGER_USE_LEGACY_INPROCESS=1
# or: export RPI_IMAGER_USE_LINUX_HELPER=0
./build/rpi-imager
```

**Native / deb path**: first privileged operation launches `pkexec rpi-imager-writer` (or the writer beside the client binary). Install `debian/com.raspberrypi.rpi-imager.writer.policy` to `/usr/share/polkit-1/actions/` for production.

**Embedded path** (already root, kiosk installs):

```bash
sudo ./build/rpi-imager
```

Uses `LinuxEmbeddedBackend` in-process; no helper process.

## What the helper trusts

- **The session token.** The client passes a one-time token on the helper's
  stdin and must send it first on the socket. A process that did not start
  pkexec cannot connect, whatever its environment says. So the helper cannot
  be started by hand, as `rpi-imager-writer --socket …`.
- **Its socket path.** It must be `/tmp/rpi-imager-writer-` followed by 32
  lowercase hex digits.
- **Not system disks.** It refuses to open, unmount or eject a disk with a
  partition mounted at `/`, `/boot`, `/usr`, `/var`, `/home` and the like,
  used as swap, or held by LVM, LUKS or RAID.
- **Not a file others could replace.** pkexec runs the helper, or the
  AppImage, by path. The client before asking, and the helper once root,
  refuse if that file or any folder above it belongs to another user or is
  writable by others. A sticky folder such as `/tmp` is accepted, as is a
  group that is the user's alone. POSIX ACLs are not examined.
- **Not a client that never arrives.** It exits if nothing connects within
  30 seconds.
- **Polkit authorises each launch** (`auth_admin`, not `auth_admin_keep`).

## Diagnostics

```bash
./build/rpi-imager --test-privileged-helper /dev/sdX \
  --test-privileged-helper-allow-write --test-privileged-helper-bulk
```

Verify AppImage embedded signature (helper-enabled build):

```bash
./build/rpi-imager --verify-appimage-signature ./imager_2.0.12_amd64.AppImage
```

## Benchmark

```bash
./build/rpi-imager --benchmark-write /dev/sdX --benchmark-verify
```

Helper audit log: `/run/rpi-imager/helper.log`, written by root and readable by all.
