# VM upgrade prompt

Windows resolution settings from 640x480 through 7680x4320 (including custom
sizes and CPU frame transport) require the matching updated AppSandboxVDD in
the guest. Updating only the host application does not update an existing guest
driver. Older guests keep their working display; CPU resize is unavailable and
legacy GPU resize retains its 1024x768 minimum. Incompatible protocol versions
fall back to CPU frames without resize. The viewer log reports unavailable,
rejected, and timed-out requests. A failed target is suppressed for that viewer
session, including reconnects; choose a different size or reopen the viewer
after updating the guest to retry.

The existing driver package project builds AppSandboxVDD.dll, INF, catalog and
certificate into `bin/<configuration>/drivers/` (or the ARM64 variant). Release
packaging includes that directory, and ISO/VHDX provisioning stages those files
for guest setup. Build the driver package from this source when preparing a
release; do not reuse an older signed VDD merely because its version string
matches. Follow the authorized guest upgrade procedure below for existing VMs.
This implementation does not install drivers or change host security policy.

After an authorized upgrade, verify both a preset and a custom resolution,
including CPU-frame resizing if shared GPU frames are unavailable. Use the stopped
VM's pencil editor for saved windowed/custom fullscreen values. Dimensions are
640x480..7680x4320; below 1280 width or 720 height is an advisory warning. Both
resolution defaults are 1920x1080 and the fullscreen override starts disabled.
Automatic fullscreen selects the target monitor's highest supported in-cap mode,
which may exceed its current desktop mode, without changing the host mode.
Verify fullscreen exit restores placement and a session Match window size choice.
Check per-VM Pin fullscreen controls and the native reminder's suppression choice;
both start disabled and persist independently of resolution edits. Full user
controls are described in [the README](README.md#windows-11-guest-display-settings).

The automated unsigned build check is not an installable signed release package.
It does not submit signing requests, publish artifacts, deploy to a guest, or
change security settings. Native Windows 11 host/guest qualification remains a
separate acceptance gate; successful compilation and protocol tests do not prove
physical monitor, focus, rendering or guest-driver behavior.

## Self-updating Windows guests

On Windows hosts, a Windows guest whose Guest Add-on supports self-updating can be
updated from the host: the API's `vm_guest_update` operation (Python
`guest_update()`), or `tools\UpdateLocalInstall.ps1`, which also rebuilds and updates
the host installation. AppSandbox shares its `resources` and `drivers` folders with
each Windows VM it starts; the guest copies the update from them, replaces the Guest
Add-on files, updates any AppSandbox driver that changed, and restarts its service.
Its log is `%SystemRoot%\AppSandbox\update\update.log`, and the replaced files are kept
in `%SystemRoot%\AppSandbox\update\backup`.

A guest whose Guest Add-on predates self-updating reports `agent_too_old`. Upgrade it
once with the procedure below; later updates can use `vm_guest_update`.

## Upgrading by hand

Copy this prompt into Claude or Codex to update the guest components in an existing Windows or macOS VM.

```text

I want you to help me upgrade my App Sandbox VM with the latest features.

The release ZIP copied into the VM must be the same release version as the package
currently used to run App Sandbox on the host, with the appropriate package for
the guest OS and architecture. For best results, download the latest release from
https://github.com/jamesstringer90/appsandbox/releases for both the host application
and the VM agents.

Upgrade this existing Windows or macOS VM using that matching package. Preserve my
apps, files, accounts and settings. Use packaged binaries only; do not build
anything. Confirm the package and host versions match before proceeding.

Detect the guest's native architecture and locate the package:

- Windows x64: AppSandbox-<version>-win-x64.zip.
- Windows ARM64, including Windows VMs on Macs: AppSandbox-<version>-win-arm64.zip.
- macOS ARM64: the guest helpers inside
  AppSandbox.app/Contents/Resources/agent_mac/.

The AppSandbox Guest Add-on for Windows is in the matching release ZIP under
resources/ and drivers/. The component lists below are not exhaustive: future releases may
add or change guest files, drivers and services. You are responsible for
identifying and updating every applicable guest component in the supplied release.
Check its OS requirements and package contents; if anything is unclear, carefully
read the deployment code at the matching release tag in
https://github.com/jamesstringer90/appsandbox before proceeding. Ask for missing
files or required access only.

For the best chance of success, perform the upgrade over SSH directly to the VM's
IP address, not App Sandbox's localhost SSH forwarding. Confirm this direct
connection works first and keep it available for recovery if the guest agent or
viewer stops working. It remains independent of those components while the VM,
network and SSH server are running.

Verify signatures and architecture, back up the affected files/configuration and
driver packages, and stage everything first. Run installation independently of
the current terminal/SSH session so it can finish if the connection drops.
Preserve a local log and rollback instructions.

For Windows:

- Stop the AppSandbox Guest Add-on service (ID AppSandboxAgent) and its helpers.
  Replace these resources/ files in
  %SystemRoot%\AppSandbox\: appsandbox-agent.exe, appsandbox-input.exe,
  appsandbox-displays.exe, appsandbox-clipboard.exe,
  appsandbox-clipboard-reader.exe, appsandbox-audio.exe,
  appsandbox-remote-windows.exe and appsandbox-desktop-renderer.dll.
- Use the package's bundled drivers\devcon.exe with
  update <full-INF-path> <exact-hardware-ID> to update AppSandboxVDD.inf for
  ROOT\AppSandboxVDD and AppSandboxVAD.inf for ROOT\AppSandboxVAD. On Mac-hosted
  Windows, update AppSandboxSHM on its existing IVSHMEM PCI device first, matching
  the hardware ID against the packaged INF. Verify the new drivers are active.
  Use devcon install only if a required root device is actually missing;
  repeating it creates duplicate devices.
- Leave GPU/vendor driver provisioning to the updated host and agent. Preserve
  unrelated drivers and working networking.
- Run "%SystemRoot%\AppSandbox\appsandbox-agent.exe" --install from an elevated
  Command Prompt. It updates the display name and description on the existing
  AppSandboxAgent service and starts it. Verify the service's automatic startup,
  LocalSystem account and executable path.

For macOS:

- Replace /Library/AppSandbox/appsandbox-agent and appsandbox-clipboard with the
  packaged helpers (root:wheel, 0755).
- Update their packaged plist copies in /Library/AppSandbox and the active
  /Library/LaunchDaemons/com.appsandbox.agent.plist and
  /Library/LaunchAgents/com.appsandbox.clipboard.plist (root:wheel, 0644).
- Reload the daemon in launchd's system domain and the clipboard agent in the
  logged-in user's GUI domain.

Do not replay first-boot setup, recreate accounts, enable test signing or disable
signature enforcement. Do not install the host application inside the VM.

Restart/reboot cleanly. Verify the running components, viewer, input, clipboard,
audio and applicable resolution/window-matching features. Report what changed,
anything unverified, and the backup/rollback location.
```
