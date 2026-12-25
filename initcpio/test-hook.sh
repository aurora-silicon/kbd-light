#!/bin/bash
# Exercise the install hook without touching the machine's initrd or config.
set -eu
source "$(dirname "$0")/aurora-kbd-light"
BUILDROOT=$(mktemp -d)
trap 'rm -rf "$BUILDROOT"' EXIT
mkdir -p "$BUILDROOT/usr/lib/udev/rules.d"
rule=$BUILDROOT/usr/lib/udev/rules.d/90-aurora-kbd-light-unlock.rules
sed() { printf '%s\n' "$setting"; }
add_module() { modules+=("$1"); }
add_file() { :; }

modules=()
setting=0
build
[[ ! -e $rule && ${#modules[@]} == 0 ]]
setting=25
build
grep -q '%S%p 25"' "$rule"
[[ ${modules[*]} == 'pwm-apple? leds-pwm?' ]] || {
  echo "Unexpected optional module list: ${modules[*]}" >&2
  exit 1
}
