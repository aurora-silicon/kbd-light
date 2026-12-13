#!/bin/bash
# SPDX-License-Identifier: MIT
# dracut module: turn the keyboard backlight on in the initrd, so a disk
# password can be typed in the dark. Once the root file system is up,
# aurora-kbd-light (or systemd-backlight) takes over.
#
# The backlight is a pwm-leds LED on the Apple FPWM controller, whose driver
# pwm-apple is a module that no other module adds, so without this module the
# LED only appears after switch-root.

_aurora_kbd_light_unlock_percent() {
    local percent

    percent=$(sed -n "s/^[[:space:]]*AURORA_KBD_LIGHT_UNLOCK_PERCENT=[\"']\{0,1\}\([0-9]\{1,3\}\)[\"']\{0,1\}[[:space:]]*$/\1/p" \
        "${dracutsysrootdir:-}/etc/default/aurora-kbd-light" 2>/dev/null | tail -n 1)
    percent=${percent:-50}
    if ((10#$percent > 100)); then
        percent=100
    fi
    printf '%d\n' "$((10#$percent))"
}

check() {
    [[ -x ${dracutsysrootdir:-}/usr/lib/aurora-kbd-light/unlock-light ]] || return 1
    (( $(_aurora_kbd_light_unlock_percent) > 0 )) || return 1
    return 0
}

depends() {
    return 0
}

installkernel() {
    (( $(_aurora_kbd_light_unlock_percent) > 0 )) || return 0
    hostonly='' instmods pwm-apple leds-pwm || :
}

install() {
    local percent rulesdir

    percent=$(_aurora_kbd_light_unlock_percent)
    (( percent > 0 )) || return 0

    inst_script /usr/lib/aurora-kbd-light/unlock-light
    rulesdir="${initdir}${udevdir:-/usr/lib/udev}/rules.d"
    mkdir -p "$rulesdir"
    printf 'ACTION=="add", SUBSYSTEM=="leds", KERNEL=="*kbd_backlight", RUN+="/usr/lib/aurora-kbd-light/unlock-light %%S%%p %d"\n' \
        "$percent" >"$rulesdir/90-aurora-kbd-light-unlock.rules"
}
