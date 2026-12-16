<img width="1028" height="446" alt="App Sandbox" src="https://github.com/user-attachments/assets/f66dcaff-201e-4cf5-8e23-bc480338f353" />


# App Sandbox

App Sandbox is a virtual machine app for Windows and macOS that's focused on performance and ease of use.

Windows features:
- Works on Windows 11 Home or Pro, without Hyper-V
- Windows 11 or Ubuntu 26.04 LTS VM Support
- Zero touch install
- Copy and Paste
- 2 Channel Audio
- GPU Acceleration via Paravirtualization (GPU-PV) with support for DirectX 12 (Windows only), OpenGL, Vulkan, CUDA, OpenCL
- GPU Hardware Video Decoder/Encoder support
- SSH via Hyper-V socket proxy (no network required)
- Snapshots
- Multiple resolution options as well as optional dynamic resolution
- Host to client hot-key support
- Provision and boot with / without internet
- Supports running Claude Cowork and Docker inside the VM thanks to Nested Virtualization Support
- Local API, MCP server, and Python SDK

Mac features:
- macOS or Windows 11 ARM VM support
- Zero touch install
- Copy and Paste
- 2 Channel Audio
- macOS: GPU Acceleration via Paravirtualization with support for Metal, Windows: No GPU Acceleration
- SSH via virtio-vsock (no network required)
- Dynamic display sizing (optional on Windows)
- Provision and boot with / without internet
- Local API, MCP server, and Python SDK

Requirements:
Windows 11 with an x64 Processor or macOS 27 or newer (M Series)

## About App Sandbox

App Sandbox creates and runs full desktop virtual machines — Windows 11, Ubuntu, and
macOS. It is free and open-source (MIT), distributed as prebuilt binaries (EV-signed on
Windows, Apple-Developer-signed on macOS) on its
[Releases](https://github.com/jamesstringer90/appsandbox/releases) page. Use the graphical
UI or automate it through the API, MCP server, or Python SDK. Pick an OS and an installer
image, and App Sandbox provisions the disk, runs an unattended install, and boots the
guest. You supply a Windows or Ubuntu ISO; macOS guests download their restore image
automatically. It runs on a Windows 11 (x64) PC or an Apple Silicon Mac, including laptops.

**Runs on Windows 11 Home, without Hyper-V.** On Windows, App Sandbox does not use Hyper-V
or Hyper-V Manager; it creates and runs VMs through the Windows Host Compute System (HCS)
and Host Compute Network (HCN) APIs, which require only the *Virtual Machine Platform*
feature. Hyper-V is limited to Windows 11 Pro and Enterprise, while Virtual Machine
Platform is available on Windows 11 Home, so a Windows 11 Pro license is not required.
Virtual Machine Platform is the same Windows feature WSL2 uses.

**What you can use it for:**
- A full Windows or Ubuntu **desktop** VM — a complete graphical OS with GPU acceleration
  (OpenGL, Vulkan, CUDA) — for building and testing your own software on a clean install.
- Running a program in a VM, kept separate from your main OS and files.
- Developing and testing Windows drivers: a built-in **Test Mode** enables test-signing
  inside the guest, so the host's Secure Boot and boot configuration are left unchanged.
- Running a computer-use AI agent (such as Claude's computer use model) in its own VM. App
  Sandbox provides the desktop and the VM; the agent's own model loop runs inside the guest.
  Several agents can run at once, each in its own VM, on a single laptop or desktop.
- Creating GPU-accelerated (**GPU-PV**) VMs, from the GUI or the headless API.
- Scripting the VM lifecycle from code — create, snapshot, branch, SSH into, and delete
  GPU-accelerated VMs — with the Python SDK.

**API and MCP.** App Sandbox supports automation through a local HTTP API, MCP
server, and Python SDK on Windows and macOS, with the GUI or in headless mode.
See the [API, MCP, and Python SDK documentation](tools/headless-api/README.md)
for setup and usage.

**How it works:** this repo also aims to be a working example of creating full desktop VMs
programmatically with the Windows HCS/HCN APIs and Apple's Virtualization.framework. On
Windows, App Sandbox submits a hand-built HCS machine document to `computecore.dll` /
`computenetwork.dll` — the HCS/HCN layer that also underlies WSL2 and Windows Sandbox —
rather than going through Hyper-V Manager. GPU acceleration uses GPU paravirtualization
(GPU-PV) to share the host's installed GPU with the guest — the same WSL2 path, not a
dedicated passthrough (no VFIO/IOMMU, no second GPU). Windows guests get DirectX 12, OpenGL,
Vulkan, CUDA, and OpenCL; Ubuntu guests the same minus DirectX; macOS guests Metal. A custom
**IddCx** indirect display driver and a virtual audio device carry the screen and sound, and
guest↔host clipboard, audio, input, and SSH run over **Hyper-V sockets**. Guest disks are
built by an in-repo tool with support for ext4, squashfs, qcow2, and VHDX. On macOS, App
Sandbox uses Apple's **Virtualization.framework** (`VZVirtualMachine`, `VZMacOSInstaller`)
over **virtio-vsock**. On Windows, Linux (Ubuntu) guests reach the GPU through a custom
DRM/KMS kernel module (`asb_drm`), Microsoft's WSL2 `dxgkrnl`, and a custom Mesa build. The
apps use native C / Objective-C backends. The Windows sandbox manager uses WinUI 3, and the macOS manager uses HTML and JavaScript hosted in WKWebView.

Windows guests on macOS use **QEMU 11.1.3** with HVF acceleration, built from our
public [asb-qemu fork](https://github.com/jamesstringer90/asb-qemu/tree/asb-ivshmem-11.1.3).
It preserves our four ivshmem changes, including support on macOS and the optional
`x-device-id` override. QEMU, its libraries, and firmware ship inside the macOS app.
See the [QEMU build notes](vendor/qemu-ivshmem/README.md) for the pinned source and
rebuild instructions.

# Tips:
The default username is `user` and the default password is `test123`

New Windows VMs receive the **AppSandbox Guest Add-on** during setup. To update
an existing VM, use the Guest Add-on from the current release for the guest's
architecture and follow the [VM upgrade guide](VM-UPGRADE.md).

When your VM is running and open, the viewer's title bar has **Power** and **View** menus. Power sends Ctrl+Alt+Del (Windows guests), shuts down or force-stops the VM, or closes the window. View holds the display modes (such as **Resize Display to Window**, where your VM display dynamically resizes to your viewer's size), fullscreen, clipboard sharing, hotkey transmission, mute audio and the log. Right-clicking the title bar shows the standard window menu.

## Windows 11 guest display settings

Use the VM's pencil editor to change **Show VM information on the guest
desktop**. The setting is on by default and can be changed while the VM is
running. AppSandbox saves the preference and sends it again when the guest
reconnects.

The Guest Add-on receives VM and host details while this setting is enabled.
Storage reports the host allocation of the active virtual disk and its backing
files against the virtual capacity. On macOS, this uses the filesystem's
reported allocation for the raw disk image. Uptime measures the current VM run
and refreshes each minute in the first hour and hourly thereafter.

Stop the VM and use its pencil editor to set **Windowed resolution**. It defaults
to 1920x1080; choose a preset or **Custom…** and enter integer width and height.
Supported dimensions are 640x480 through 7680x4320, inclusive. Invalid active
values block saving. Two advisory warnings do not block saving: the selection
exceeds the supported mode dimensions of every connected desktop monitor, or its
width is below 1280 or height is below 720. Both warnings may appear together.
If monitor detection fails, inputs stay intact and the editor reports that limits
could not be checked. Unavailable saved sizes remain Custom rather than being
clamped. These resolution controls apply to Windows 11 guests on Windows hosts.

**Use custom fullscreen resolution** starts off. Automatic fullscreen chooses the
target monitor's highest supported mode within the app's bounds, ranked by pixel
count, then width and height. This can exceed the monitor's current desktop
resolution; it does not change the host's display mode. Enable the override to
use a saved fullscreen preset or Custom size instead, initially 1920x1080.
Turning the override off preserves that custom pair. The borderless viewer fills
the monitor and preserves the guest's aspect ratio, including letterboxing.

Use the viewer's **View** menu for **Resize Display to Window** and **Fullscreen**
(the title bar's Fullscreen button also enters it). Resize Display to Window is a
windowed, viewing-session choice; switching back to **Fixed Resolution** restores
the saved windowed resolution. Fullscreen temporarily takes precedence. Exiting
restores the previous window placement and the windowed policy, including Resize
Display to Window if it was on. Reopening the viewer starts with the saved
windowed resolution.

A native **Before entering fullscreen** reminder appears before entry. Enter
fullscreen confirms; Cancel, Escape, or closing the reminder leaves the viewer
windowed. **Don't show this again for this VM** starts unchecked and is saved
only after a successful confirmed entry. In fullscreen, hold the pointer at the
top-center screen edge for half a second to reveal **Viewer options** and
**Exit fullscreen**. The Windows exit button uses the BackToWindow icon. Viewer
options opens the same **Power** and **View** menus as submenus. **View > Pin
Fullscreen Controls** keeps both buttons visible; unpinning restores edge reveal. Pinning and reminder suppression persist per VM,
independently of other VMs, alongside existing display preferences.

Existing Windows guests require the matching updated display driver for the
expanded range and CPU-frame resizing. Updating only the host does not update a
guest. See [the guest upgrade instructions](VM-UPGRADE.md). A rejected or timed-out
size keeps the last working guest display and is reported in the viewer log.

## Guest windows on the host taskbar

On Windows hosts, guest windows shown on the host desktop carry a badge on their
taskbar buttons. The badge is a circle in your Windows accent color with the
Fluent **Remote** icon in the matching light or dark foreground color. It updates
when you change the accent color or display scaling. To change it, stop the VM
and open its pencil editor. **Guest windows on the host** has **Badge taskbar
buttons** (on by default) and **Grayscale badge** (off by default), which draws
the badge in grays of the same lightness. Changes apply when the VM next starts.

[Windows] Need a high performance remote desktop to remotely access your VM? [Phaze](https://phaze.app) works well  

[Windows] You can check if the GPU-PV driver setup is working by running gpu-test.exe inside your App Sandbox Windows VM, gpu-test.exe will show a box with 6 rotating cubes, each using a different rendering engine (D3D9, D3D10, D3D11, D3D12, OpenGL and Vulkan).  If one or more fail, they will not correctly show a rotating cube for that rendering API.  [gpu-test.zip](https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.2/gpu-test.zip). Note: The rendering API succeeding means that the GPU-PV worked, but sometimes games or apps are coded in such a way that they will not detect the GPU-PV system correctly and still show an error.

## Sharing fixes and features

Thank you for sharing fixes and ideas! Pull requests, including AI-assisted changes
from your own fork, are welcome as suggestions. They are unlikely to be formally
reviewed or merged, but contributions that help shape a change will be credited.
See the [contribution guidelines](CONTRIBUTING.md) for details.

## License

AppSandbox is licensed under the [MIT License](LICENSE) — Copyright (c) 2026 James Stringer.

Guest drivers and bundled third-party components retain their own licenses,
including [asb-dxgkrnl](https://github.com/jamesstringer90/asb-dxgkrnl),
[asb-mesa](https://github.com/jamesstringer90/asb-mesa), and QEMU.
AppSandbox's Linux DRM module (`tools/linux/asb_drm/`) is dual-licensed MIT OR
GPL-2.0. See [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) for component
licenses and source links.

## Acknowledgements

Beyond my own experience building [Easy-GPU-PV](https://github.com/jamesstringerparsec/Easy-GPU-PV), I found [NanaBox](https://github.com/M2Team/NanaBox) to be a really helpful resource for understanding HCS.

## Author

[James Stringer](https://www.linkedin.com/in/jamesstringerphotography/) — author of [Easy-GPU-PV](https://github.com/jamesstringerparsec/Easy-GPU-PV).
