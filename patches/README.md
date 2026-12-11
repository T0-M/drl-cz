# Patches to upstream

`packaging/build-drl.sh` applies these to the pinned FPC Valkyrie checkout before building DRL.

| Patch | Why |
|---|---|
| `fpcvalkyrie-no-x11.patch` | The SDL3 bindings `use` the `x`/`xlib` units without needing them, which makes the binary link `libX11`. Dropping them keeps the console build free of X11. |
| `fpcvalkyrie-curses-key-repeat.patch` | The curses input driver never set `Key.Repeated`, so the flag held stack garbage and DRL dropped most letter commands (inventory, fire, pick up...) as key repeats. Only the console version is affected. |
