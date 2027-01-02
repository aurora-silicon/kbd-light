# kbd-light

`aurora-kbd-light` drives an Apple silicon MacBook's keyboard backlight from its ambient light sensor, the way macOS does.
`aurora-display-light` does the same for the built-in display's brightness ([below](#display-brightness)).

- **Follows the room:** the keyboard is at its brightest in the dark and fades out as the room gets brighter. Above `ON_LUX` it stays off; once lit, it stays on until `OFF_LUX`. Changes fade over about half a second.
- **Respects manual changes:** a change made by anyone else wins. Turning the backlight off (for example from the desktop's slider, or the desktop's idle dimming) keeps it off until it is turned on again. Any other level holds until the room's light changes about fourfold. When the desktop restores the last automatic level after idle dimming, automatic control resumes.
- **Lid and display sleep:** with the lid closed, or once every connected display has been powered off for a second (as when the desktop blanks the screens), the backlight is off. It fades back in when a display wakes, to the held level if one was set. The light sensor sits in the lid, so it is not read while the lid is closed or the displays sleep, nor, after the lid opens or a display wakes, until its reading stops rising: the level comes back as it was before.
- **Idle keyboard:** after 30 seconds without keyboard or pointing-device activity, the backlight fades out; it also goes out when the displays sleep or the lid closes. A key press, touching or moving on the trackpad, or moving or clicking a mouse lights it again. A brightness adjustment above zero, a resume from suspend, or opening the lid or waking a display also starts the timer again. Set `AURORA_KBD_LIGHT_BUILTIN_ONLY=1` to count only key presses on the built-in SPI- or internal-host-bus keyboard; external keyboards and pointing devices will not wake the backlight. Only the timing of key and pointer events is used, never their content. Touch screens are left closed and do not count, so that one can power off while nothing else uses it. The timeout is a setting, like macOS's "Turn keyboard backlight off after inactivity" ([below](#turning-off-after-inactivity)); with it set to never, the desktop's own idle dimming is left to work alone.

It reads the light sensor and writes the LED through sysfs, and reads the lid switch (and, for the idle setting, the keyboards and pointing devices) through evdev and its settings file through inotify, so it needs nothing beyond libc. It works with any desktop and runs as a system service. It finds the first LED named `*kbd_backlight` and the first IIO device with `in_illuminance_input` (`aop-sensors-als` on Apple silicon). Without either it exits quietly.

## Turning off after inactivity

How long the keyboard may go without input before the backlight turns off is `IdleSeconds` in
`/etc/aurora-kbd-light.conf`: from 0 to 3600 seconds, or `never` (0). Without the file, or without a valid value in
it, the timeout is 30 seconds. macOS offers 5 s, 10 s, 30 s, 1 min, 5 min and never.

```ini
IdleSeconds=30
```

The service notices when the file changes (`systemctl reload aurora-kbd-light` makes it read the file at once too); a
new timeout counts from the moment it is set. For compatibility, `AURORA_KBD_LIGHT_IDLE_SECONDS` in
`/etc/default/aurora-kbd-light`, if set, overrides the file.

Any desktop user can change it:

- **Command line** (GNOME, Hyprland, Sway, any desktop): `aurora-kbd-light --set-idle 60`, or
  `aurora-kbd-light --set-idle never`. `aurora-kbd-light --get-idle` prints the setting. Run as a user, `--set-idle`
  checks the value and then asks polkit through `pkexec` (action `org.aurorasilicon.kbd-light.set-idle`, installed by
  `make install`): the user at the machine is allowed without a password, as for the backlight's brightness; a remote
  or inactive session needs an administrator's. Only that program with `--set-idle` gets this; the file is replaced
  atomically and other lines in it are kept.
- **Plasma:** the System Settings page (*Display & Monitor → Auto-Brightness*, [below](#settings-1)) has a *Keyboard
  Backlight* section with the macOS choices; Apply runs the same command.

## Settings

Set these in `/etc/default/aurora-kbd-light`:

| Variable | Default | Meaning |
| --- | --- | --- |
| `AURORA_KBD_LIGHT_FULL_LUX` | 2 | At or below this, the brightest automatic level |
| `AURORA_KBD_LIGHT_ON_LUX` | 60 | Below this the backlight comes on |
| `AURORA_KBD_LIGHT_OFF_LUX` | 120 | Above this it goes off again |
| `AURORA_KBD_LIGHT_MIN_PERCENT` | 10 | Level just after it comes on |
| `AURORA_KBD_LIGHT_MAX_PERCENT` | 50 | Level in the dark |
| `AURORA_KBD_LIGHT_IDLE_SECONDS` | unset | Overrides `IdleSeconds` in `/etc/aurora-kbd-light.conf` ([above](#turning-off-after-inactivity)) when set: dim after this many seconds without keyboard or pointing-device activity (0: never) |
| `AURORA_KBD_LIGHT_IDLE_PERCENT` | 0 | Level while dimmed, if lower than the current one (0: off) |
| `AURORA_KBD_LIGHT_POLL_SECONDS` | 12 | Steady-state ambient light poll interval in seconds (minimum 0.25) |
| `AURORA_KBD_LIGHT_BUILTIN_ONLY` | unset | Set to `1` to ignore external keyboard activity (recognizes built-in SPI and internal host-bus keyboards) |
| `AURORA_KBD_LIGHT_UNLOCK_PERCENT` | 50 | Level at the disk password prompt, before the service starts (0: off). Read when the initramfs is built |

`aurora-kbd-light -v` logs each level it sets and each change it respects.

## At the disk password prompt

The service starts only after the disk is unlocked. To light the keyboard for the password, `make install` also adds an mkinitcpio hook, `aurora-kbd-light`, enabled by `/etc/mkinitcpio.conf.d/95-aurora-kbd-light.conf`; dracut distributions install the `95aurora-kbd-light` module with `make install-core install-dracut`. Both put the backlight's PWM driver into the initramfs and set the backlight to `AURORA_KBD_LIGHT_UNLOCK_PERCENT` of its maximum as soon as it appears. After changing that setting, rebuild the initramfs (`mkinitcpio -P`, `dracut --regenerate-all --force`, or `update-initramfs -u`).

## Display brightness

`aurora-display-light` sets the built-in display's brightness from the same light sensor. It runs in the user's
session and sets the brightness through the desktop, so the desktop's brightness keys, slider, on-screen indicator and
idle dimming keep working as before.

- **A curve per room:** the brightness follows a curve given at five light levels: a dark room (0 lx), a dim room
  (10 lx), indoor lighting (100 lx), a bright room (500 lx) and daylight (2000 lx). Between them it is interpolated
  on a log scale of light against a perceptual scale of brightness (logarithmic in nits, from the panel's lowest
  level to its highest). There are three built-in profiles, and a custom one:

  | Profile | 0 lx | 10 lx | 100 lx | 500 lx | 2000 lx |
  | --- | --- | --- | --- | --- | --- |
  | Dimmer | 12 | 30 | 100 | 210 | 380 |
  | Balanced (default) | 25 | 60 | 170 | 320 | 500 |
  | Brighter | 50 | 110 | 270 | 440 | 600 |

  Values are in nits and are capped to the panel's maximum.
- **Calm:** the screen follows the light only once the light has moved by a set fraction **and stayed there**:
  a passing shadow, a hand near the sensor, or someone leaning in does not move it. Light is smoothed over about half
  a second before it is compared. Changes then run as smooth transitions on the perceptual scale; dimming waits
  longer and moves more slowly than brightening. Three response settings:

  | Response | Brighten when the light rises by | Dim when it falls by | Wait (brighten / dim) | Transition (brighten / dim) |
  | --- | --- | --- | --- | --- |
  | Calm | 60 % | 70 % | 5 s / 15 s | 3 s / 10 s |
  | Balanced (default) | 35 % | 40 % | 3 s / 8 s | 2 s / 6 s |
  | Quick | 15 % | 20 % | 1 s / 3 s | 1 s / 3 s |

  A target within 5 % of the shown level is left alone.
- **Learns:** a brightness you choose (keys or slider) moves the curve to give that brightness at that light, from
  then on. Only the two points around the current light move, each by at most a quarter of the perceptual range per
  change; points further out move only as far as needed to keep the curve rising with the light. The light level a
  choice is learned at is the median of the last two seconds. What is learned is kept per profile in
  `~/.local/state/aurora-display-light/learned`; the settings page can forget it.
- **Desktops:**
  - **Plasma:** the brightness is set through PowerDevil (`org.kde.ScreenBrightness` on the session bus). A change
    from the keys, the slider or another program arrives with its source, so it is told apart from the service's own
    exactly. Aurora's KWin takes the value as perceived lightness and says so (`perceivedBrightness` on
    `org.kde.KWin`); with any other KWin it is a share of the panel's nits. A change is learned once the level has stayed put for a second. Plasma's idle dimming is applied on top of the
    level set here and is not a brightness change at all. PowerDevil's own levels (a power profile's on AC or battery,
    `profile_brightness`; idle dimming on versions before 6.8, `dimming`) are held, not learned; of its own changes
    only the keys (`brightness_key`) are. A change without a source (one PowerDevil only observed, such as the
    compositor's level changing underneath it, or one made through its older interface) is held too: nothing says a
    person made it. A held level stays until it returns to the automatic one or the light changes threefold.
    Plasma (6.6 and later) also has an automatic brightness of its own, in KWin (Display Configuration, "Automatic
    brightness"); while it is on for the built-in screen (`automaticBrightness` in `~/.config/kwinoutputconfig.json`)
    and KWin has a light sensor, the service leaves the panel to it, since the two would fight. KWin reads the light
    through iio-sensor-proxy; when that has not been running, or has had no light sensor, for ten seconds, Plasma's
    setting does nothing and the service follows the light. It stops, even in the middle of a transition, as soon as
    iio-sensor-proxy starts or gets a light sensor: with one, KWin learns every level the service sets as the user's.
    While the system bus or iio-sensor-proxy doesn't answer, the panel is KWin's. The settings page switches between
    them.
  - **GNOME** has automatic brightness of its own (Settings, Power); the service steps aside there.
  - **Others** (Hyprland, Sway, ...): the brightness is set through logind (`SetBrightness` on the user's session),
    or the sysfs file if that is writable. A change made by something else can't be told apart from idle dimming
    there, so it is held, not learned: the level stays until it returns to the automatic one or the light changes
    threefold.
  - For ten seconds after the service starts, the Mac wakes or the lid opens, any change is held, not learned: it may
    be a level the desktop restores.
- **Lid and display sleep:** with the lid closed (from logind) or every display off, the service leaves the panel
  alone, and starts over from the light when the display is back. The light sensor sits in the lid and climbs back over
  a few seconds, so its readings count again once they stop rising; a level that was held stays held.

It works on every Apple silicon MacBook whose light sensor and panel Linux drives: it looks for the first IIO device
with `in_illuminance_input` and the first `platform` backlight whose parent is an Apple DCP (device tree compatible
`apple,dcp` or `apple,<soc>-dcp`), whose brightness the DCP driver reports in nits. Without either, or on a Mac without
a built-in display, it exits quietly.

### Settings

`~/.config/aurora-display-lightrc` (KConfig format; `/etc/xdg/aurora-display-lightrc` gives system-wide defaults). The
service re-reads it when it changes.

```ini
[General]
Enabled=true
Profile=balanced        # dimmer, balanced, brighter or custom
Response=balanced       # calm, balanced or quick
Learn=true

[Custom]                # nits for Profile=custom
DarkNits=25             # 0 lx
DimNits=60              # 10 lx
IndoorNits=170          # 100 lx
BrightNits=320          # 500 lx
DaylightNits=500        # 2000 lx

[Advanced]
MinNits=1               # the panel's lowest level: the floor of the perceptual scale
Deadband=0.05           # targets closer than this fraction to the shown level are left alone
Backlight=              # a /sys/class/backlight name, if not the Apple panel's
```

The service keeps its state in `$XDG_RUNTIME_DIR/aurora-display-light/status` (light, target, level) for settings pages.

**Plasma settings page:** `kcm/` builds a System Settings module, *Display & Monitor → Auto-Brightness*: which automatic
brightness drives the built-in screen (this one, Plasma's own, or none; choosing one turns the other off, Plasma's
through libkscreen), the
profile (and the custom curve's five points), the response, learning, forgetting what was learned, and a graph of the
curve with the room's light and the screen's level live. When `aurora-kbd-light` is installed, a *Keyboard Backlight*
section sets when the keyboard backlight turns off after inactivity (5 s, 10 s, 30 s, 1 min, 5 min or never; see
[above](#turning-off-after-inactivity)).

```sh
cmake -B kcm/build -S kcm -DCMAKE_INSTALL_PREFIX=/usr
cmake --build kcm/build
DESTDIR=... cmake --install kcm/build
```

### Diagnostics

- `aurora-display-light -v` logs every transition and every change made by others (in the journal:
  `journalctl --user -u aurora-display-light`).
- `aurora-display-light --trace FILE` writes each light sample with the target, the level set, the level the desktop
  reports and the backlight's own sysfs level.
- `aurora-display-light --replay FILE [--profile NAME] [--response NAME]` runs the model over a recorded trace (CSV of
  `t,lux[,picked nits]`) and prints what it would do. `make check` replays the light sequences in `display-light/fixtures` (rebuilt from J815 logs).
- `make check-bus` runs the service on a stand-in for a Mac with Plasma, on private buses, and checks that it sets no
  level once KWin has, or may have, a light sensor (needs `dbus-daemon` and user namespaces; takes 40 seconds).

## Build

```sh
make
make check
make install DESTDIR=... PREFIX=/usr
```

`aurora-kbd-light` needs only libc and runs as a system service, `aurora-kbd-light.service`. `aurora-display-light`
needs libsystemd (sd-bus) and runs as a user service, `aurora-display-light.service`, started with the graphical
session (`systemctl --user enable aurora-display-light.service`).
