# How flow-input works

There is no virtual display. An invisible window on the screen edge notices the
pointer, and the tablet sees an ordinary mouse, keyboard and touchpad.

## The strip

A 1 px wide, fully transparent layer-shell surface on the overlay layer, named
`flow-input` (see `mmsg get all-layers`). Wayland only sends pointer input to
the surface under the pointer, so something has to be there to notice it.

## Who talks to whom

    Touchpad / keyboard
           |  kernel input events
         Mango
           |  Wayland socket
       flow-input ---- mmsg ----> Mango (pause swipe bindings)
           |  pipes
      adb on the laptop
           |  Wi-Fi (TLS) or USB
     adbd on the tablet
           |-> /dev/uhid       mouse and keyboard
           |-> uinput          touchpad gestures
           '-< dumpsys input   where is the cursor?

## Crossing to the tablet

1. The pointer reaches the strip. It cannot go further, but relative-pointer
   still reports the movement, which is added up until it exceeds `push`.
2. flow-input takes the keyboard, inhibits compositor shortcuts, and then locks
   the pointer.
3. Input is written to the tablet as USB HID reports (`uhid`) and touchpad
   contacts (`uinput`).

## Coming back

The tablet is asked for its real cursor position, more often near the edge.
When the cursor is at the edge facing the laptop and is still being pushed, all
keys are released, the grab ends, and the laptop pointer is placed level with
where the tablet's cursor was.

If flow-input dies, the compositor drops the grab with the surface, and the
tablet's kernel removes the virtual devices when the connection closes.

## Finding the tablet on Wi-Fi

Wireless debugging changes its port. While it is on, Android answers mDNS
queries for `_adb-tls-connect._tcp` with its address, port and serial.
flow-input runs `avahi-browse`, picks the entry matching `tablet-id`, and runs
`adb connect`. Pairing is separate and is only needed once.

mDNS proves nothing about identity: another machine on the same network could
announce the same serial. Stop flow-input and turn wireless debugging off on
networks you do not trust.

## Service environment

systemd does not know the Wayland session, so the compositor must import
`WAYLAND_DISPLAY` and `MANGO_INSTANCE_SIGNATURE` before starting the service.
The README has the line to add.
