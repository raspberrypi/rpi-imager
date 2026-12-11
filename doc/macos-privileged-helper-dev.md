# macOS privileged helper (developer guide)

On macOS, Imager writes disks through `rpi-imager-writer`, a root daemon that
ships inside the app bundle and is registered with `SMAppService`. The app
talks to it over NSXPC on the Mach service
`com.raspberrypi.rpi-imager.writer`. The daemon starts on the first
connection and exits when idle.

The Linux and Windows equivalents are in
[linux-privileged-helper-dev.md](linux-privileged-helper-dev.md) and
[windows-privileged-helper-dev.md](windows-privileged-helper-dev.md).

## Where things are

| Part | Path |
|------|------|
| Helper | `src/writer/server/mac/service_impl.mm` |
| XPC protocol | `src/writer/server/mac/RpiImagerWriterProtocol.h` |
| Client signature policy | `src/writer/server/mac/client_signature.mm` |
| Write grants | `src/writer/server/mac/write_authorization.h` |
| Client backend | `src/privileged_io/backends/macos_xpc.mm` |
| Production launchd plist | `src/writer/com.raspberrypi.rpi-imager.writer.plist.in` |
| Development launchd plist | `src/writer/dev/com.raspberrypi.rpi-imager.writer.plist.in` |

## What the helper refuses

- **Clients that are not Imager.** A connecting process must satisfy the
  code-signing requirement in `service_impl.mm`: Developer ID, Raspberry Pi's
  team, the identifier `com.raspberrypi.rpi-imager`.
- **Signed clients that other code can be loaded into.** The client must have
  the hardened runtime, and none of the entitlements that reopen it
  (`disable-library-validation`, `allow-dyld-environment-variables`,
  `disable-executable-page-protection`, `get-task-allow`). The requirement
  alone names the signer, which any older signed build also satisfies.
- **Paths that are not disks.** Only `/dev/diskN` and `/dev/rdiskN`, with an
  optional slice, for open, unmount and the access probe.
- **The system disk**, by name before the open and again from the opened
  descriptor.
- **Disks the user has not approved.** See below.
- **Another connection's session.** A session belongs to the connection that
  opened it; its token is no use to anyone else.

Every refusal and every privileged operation is a line in
`/Library/Logs/Raspberry Pi/Imager/helper.log`. Control characters are
stripped from each record.

## The user's approval of each write

A signed client proves who wrote the program, not who asked for the write:
any local process can run Imager's command line. So the helper refuses to
unmount or open a disk until the user has approved that disk.

1. The client asks the helper whether the disk is already approved
   (`isDeviceAuthorized:`).
2. If not, the client asks the user with LocalAuthentication: Touch ID, Apple
   Watch or password. The prompt names the drive, for example
   `"Kingston DataTraveler 3.0" (62 GB, disk4)`.
3. The client tells the helper (`authorizeDevice:`), which records a grant
   for that connection and that disk.
4. After the eject, the client gives the grant back (`releaseDevice:`).

A grant also ends when the connection closes, or once the disk has had no
session open for two minutes.

Three things about this are deliberate:

- **The helper does not verify the approval.** It takes the client's word,
  and relies on having admitted only the signed, hardened client. Authorization
  Services would let the helper check for itself, but its prompts offer no
  Touch ID, for any right or requester tried on macOS 27.2.
- **Root is not asked.** A client running as root can write disks without the
  helper, and `sudo rpi-imager --cli` has to work where nobody can answer a
  prompt.
- **A device cannot reword the prompt.** The drive's name is its own account
  of itself, so it is cut to printable ASCII and 48 characters, and the BSD
  name always follows it (`macos_disk_label.h`).

An unprivileged run with no way to authenticate, such as over SSH with no
login session, is refused.

## A helper that is enabled but will not start

`launchctl print system/com.raspberrypi.rpi-imager.writer` showing
`job state = spawn failed` (exit 78, `EX_CONFIG`) while System Settings has
the switch on means launchd holds a registration made by a build since
replaced. `SMAppService` still reports Enabled, so the app sees an approved
helper that never answers.

The app reports this as `HELPER_STATE_INSTALLED_UNRESPONSIVE`, unregisters
and registers once per run, and shows "Privileged Helper not responding"
with a Try again button if that does not help. It does not poll in that
state: every probe makes launchd try the helper again.

Only a team-signed build does any of this. An unsigned build shares the
bundle identifier, is refused by the installed helper, and would otherwise
unregister the helper of the app in /Applications; it reports Unknown as
before.

By hand: turn Raspberry Pi Imager off and on under General → Login Items &
Extensions, or `sudo launchctl bootout system/com.raspberrypi.rpi-imager.writer`
and reopen the app, or restart.

## Running the helper from a build tree

The helper only listens on its launchd Mach service, so it has to be
registered to be tested. A development build can run as a per-user agent
instead of the root daemon:

```bash
cmake -S src -B build -DRPI_IMAGER_WRITER_DEV_MODE=ON
cmake --build build --target rpi-imager-writer macos_xpc_smoke

cp build/com.raspberrypi.rpi-imager.writer.plist ~/Library/LaunchAgents/
launchctl bootstrap gui/$(id -u) \
  ~/Library/LaunchAgents/com.raspberrypi.rpi-imager.writer.plist
```

`RPI_IMAGER_WRITER_DEV_MODE=ON` is what lets an unsigned client connect: the
plist sets `RPI_IMAGER_WRITER_DEV=1`, and only a build configured this way
honours it. A release build has no such switch.

While the agent is registered it shadows an installed Imager's daemon for
your login session. Remove it when done:

```bash
launchctl bootout gui/$(id -u)/com.raspberrypi.rpi-imager.writer
rm ~/Library/LaunchAgents/com.raspberrypi.rpi-imager.writer.plist
```

As an agent the helper runs as you, not root, so it can only open disks you
own. A blank disk image makes a safe target:

```bash
hdiutil create -size 16m -layout NONE scratch.dmg
hdiutil attach -nomount scratch.dmg      # prints /dev/diskN
build/test/macos_xpc_smoke --allow-write /dev/diskN
hdiutil detach /dev/diskN
```

The smoke test prompts twice: once for `disk999`, which it expects to fail to
unmount, and once for the disk named.

## Tests

| Test | Covers |
|------|--------|
| `mac_client_signature_test` | Hardened-runtime and entitlement policy. Set `RPI_IMAGER_CLIENT_APP` to an app bundle to check that a real client is accepted. |
| `mac_write_authorization_test` | Grant scope, expiry and release; the disk name in the prompt. |
| `macos_xpc_smoke` | The client backend against a registered helper. Not run by CTest. |

Stderr and stdout of the development agent go to
`/tmp/rpi-imager-writer.err.log` and `/tmp/rpi-imager-writer.out.log`; as an
agent it cannot write the audit log in `/Library/Logs`, so audit lines appear
in the stderr file instead.
