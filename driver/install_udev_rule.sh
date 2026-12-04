#!/usr/bin/env bash
# Installs the udev rule that lets DM Imaging open the Leica DMC6200 without
# root (Linux only). Needs sudo; safe to run repeatedly.
set -euo pipefail
rule="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/70-leica-dmc6200.rules"
[[ -f "$rule" ]] || { echo "missing $rule" >&2; exit 1; }
if [[ "$(uname -s)" != "Linux" ]]; then
    echo "Not needed on $(uname -s): the camera is opened directly, with no driver to install."
    exit 0
fi
# already root when started through pkexec from the app
# (a function, not an empty array: "${SUDO[@]}" is an unbound variable under set -u before bash 4.4)
run() { if [[ $EUID -eq 0 ]]; then "$@"; else sudo "$@"; fi; }
run install -m 0644 "$rule" /etc/udev/rules.d/70-leica-dmc6200.rules
# the rule used to be numbered 99, too late for the uaccess tag (see the rule file)
run rm -f /etc/udev/rules.d/99-leica-dmc6200.rules
run udevadm control --reload-rules
run udevadm trigger --subsystem-match=usb
echo "Rule installed. Unplug the camera and plug it back in."
