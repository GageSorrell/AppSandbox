# Agent notes for AppSandbox

Guidance for coding agents that work in this repository.

## Orientation

- Test runners and manual validation steps are described in
  [tools/tests/README.md](tools/tests/README.md).

## Keybindings

- Every default AppSandbox keybind starts with `Ctrl+;`. For example, `Ctrl+;+P`
  opens the command palette: hold Ctrl and `;`, then press P. This is one held
  combo, not a sequential chord.
- Each new default keybind needs an app-wide setting. Where it makes sense, it
  also needs a per-guest override.
- Each new default keybind must respect the "works while capturing input"
  setting. When that setting is off, the keys go to the guest while it captures
  host input.
- `Ctrl+Shift+F6` (focus the viewer controls) is an existing binding that
  predates this rule. Do not use it as a precedent for new defaults.
