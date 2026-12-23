# flow-input

Push the pointer through a screen edge to control an Android tablet with your
laptop's mouse and keyboard. Push back to return. No app, account or root on the
tablet: it only needs `adb` debugging.

    nix run path:.                  # tablet to the right of the laptop
    nix run path:. -- --edge left   # or left, top, bottom
    nix run path:. -- --selftest    # check the tablet link only

**Ctrl+Alt+Escape always gives control back to the laptop.** It also comes back
by itself if the tablet stops answering for about 2.5 seconds.

## Settings

`~/.config/flow-input/config`; command-line options of the same name win.

    edge = right         # side of the laptop the tablet is on
    speed = 1.0          # 1.0: crossing the laptop also crosses the tablet
    push = 40            # how hard to push to cross; raise if it triggers by accident
    natural-scroll = no  # touchpad; yes = content follows the fingers
    flip-swipes = no     # 3+ finger swipes: horizontal, vertical or both
    detach-after = 60    # seconds until the virtual keyboard unplugs; 0 = never
    # output = eDP-2     # monitor to use; default is the outermost one
    # tablet-id = ...    # `adb shell getprop ro.serialno`; finds it on Wi-Fi
    # serial = ...       # adb device; default is the only non-emulator one
    # entry-gain = 2.72  # change if --selftest says the position is off

## NixOS service

    # flake input
    flow-input.url = "path:/home/you/code/flow-input";
    # in a module
    imports = [ flow-input.nixosModules.default ];
    programs.flow-input.enable = true;

The compositor must start it, because the service needs its environment. Mango:

    exec_once=systemctl --user import-environment WAYLAND_DISPLAY MANGO_INSTANCE_SIGNATURE && systemctl --user restart flow-input

## How it works

More detail: [docs/how-it-works.md](docs/how-it-works.md).

- An invisible 1 px layer-shell strip sits on the screen edge. Pushing against
  it takes the keyboard, then locks the pointer (in that order: Mango drops the
  lock when keyboard focus changes).
- `adb shell dd of=/dev/uhid` creates a real mouse and keyboard on the tablet.
  When the link closes, the kernel removes them, so no key can stay stuck.
- `dumpsys input` reports the tablet's true cursor position, which is how the
  return edge is detected.

- While you are on the tablet, its pointer acceleration is switched off
  (`mouse_pointer_acceleration_enabled`), since the laptop's is already applied.
  The previous value is restored when the virtual mouse unplugs.
- Two-finger scrolling, 3+ finger swipes and pinches are replayed on a virtual touchpad made with
  Android's `uinput` tool, so Android runs its own gestures.
- Mango would also run your `gesturebind`s, so it is put in an empty key mode
  named `flow-input`, and back in `default` on return, even after a crash.
- Small empty reports are sent constantly while on the tablet: its Wi-Fi radio
  otherwise dozes and adds up to 200 ms.

## Limits

- `natural-scroll` assumes natural scrolling is off in the tablet's own touchpad
  settings (`touchpad_natural_scrolling`). If it is on, use the opposite value.
- A mouse wheel moves in whole steps and follows the laptop's direction.
- Mango bindings in the `common` key mode still run alongside gestures.
- Keys are sent by position, so choose the keyboard layout on the tablet.
- With `tablet-id` set, a changed wireless-debugging port is found through
  avahi. The laptop must be paired once (`adb pair`), and wireless debugging
  must be on; Android may switch it off after a reboot or on another network.
- Needs a compositor with layer-shell, pointer-constraints and relative-pointer.
  Tested on Mango 0.19.16.

## Tests

    nix develop path:. -c make build/flow-input build/driver
    tests/all.sh build/flow-input build/driver

They run in a private headless Mango with a simulated tablet, so your session
and devices are not touched. Needs `mango`, `mmsg` and `python3` in `PATH`.
