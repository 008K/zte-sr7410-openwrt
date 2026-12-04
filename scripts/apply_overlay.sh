#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Apply SR7410 V5R13 userspace overlay to a target rootfs directory and
# enforce strict file permissions (zero world-writable files so rpcd/ucode.so
# never rejects LuCI scripts).
set -eu

if [ "$#" -ne 1 ] || [ ! -d "$1" ]; then
    echo "Usage: $0 <target-rootfs-dir>" >&2
    exit 1
fi

ROOT="$1"
SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
REPO_DIR="$(dirname -- "$SCRIPT_DIR")"
SRC="$REPO_DIR/files"

cp -a "$SRC/." "$ROOT/"

# Enforce executable permissions on scripts/init/hotplug/uci-defaults
for rel in     bin/genwancfg     sbin/tempinfo     lib/netifd/proto/ppp.sh     usr/libexec/zx279133-wan-ports     usr/libexec/zte-mesh/attach     usr/libexec/zte-mesh/wlan-sync     usr/libexec/rpcd/luci.zte-mesh     usr/sbin/sr7410-status-led     usr/sbin/sr7410-switch-stock     usr/sbin/sr7410-wifi-watchdog     etc/board.d/99-z-sr7410-physical-ports     etc/uci-defaults/98-sr7410-ppu5-eth0-migrate     etc/hotplug.d/iface/01-dialcheck     etc/hotplug.d/iface/01-mvifcreate     etc/hotplug.d/iface/95-sr7410-pppoe-rps     etc/hotplug.d/iface/99-sr7410-openclash-wan     etc/init.d/done     etc/init.d/sr7410-cpufreq     etc/init.d/sr7410-feature-guard     etc/init.d/sr7410-irq-balance     etc/init.d/sr7410-status-led     etc/init.d/sr7410-wifi-watchdog     etc/init.d/syncdial     etc/init.d/turboacc     etc/init.d/zte-mesh     etc/rc.local
do
    [ -f "$ROOT/$rel" ] && chmod 0755 "$ROOT/$rel"
done

# Ensure syncdial and sr7410-wifi-watchdog init are enabled
if [ -f "$ROOT/etc/init.d/syncdial" ]; then
    mkdir -p "$ROOT/etc/rc.d"
    ln -sf "../init.d/syncdial" "$ROOT/etc/rc.d/S99syncdial"
fi
if [ -f "$ROOT/etc/init.d/sr7410-wifi-watchdog" ]; then
    mkdir -p "$ROOT/etc/rc.d"
    ln -sf "../init.d/sr7410-wifi-watchdog" "$ROOT/etc/rc.d/S99sr7410-wifi-watchdog"
fi

# Restrict sensitive config files
for rel in     etc/config/wireless     etc/config/network
do
    [ -f "$ROOT/$rel" ] && chmod 0600 "$ROOT/$rel"
done

# Enforce 0644 on LuCI/rpcd/ucode assets
for rel in     lib/preinit/80_mount_root     etc/board.json     etc/sr7410-feature-kernel.json     usr/share/rpcd/ucode/sr7410_hw     usr/share/rpcd/ucode/sr7410_system     usr/share/rpcd/ucode/luci     usr/share/ucode/luci/controller/admin/uci.uc     usr/share/rpcd/acl.d/luci-mod-status-index-sr7410.json     usr/share/rpcd/acl.d/luci-app-zte-mesh.json     usr/share/rpcd/acl.d/luci-app-sr7410-system.json     usr/share/luci/menu.d/luci-app-sr7410-system.json     usr/share/ucitrack/luci-app-syncdial.json     www/luci-static/resources/view/status/include/15_sr7410_hw.js     www/luci-static/resources/view/status/include/29_ports.js     www/luci-static/resources/view/network/zte-mesh.js     www/luci-static/resources/view/system/switch-stock.js
do
    [ -f "$ROOT/$rel" ] && chmod 0644 "$ROOT/$rel"
done

# Strip group/world write bits across entire rootfs (critical for rpcd/ucode.so)
find "$ROOT" -type f -perm -0002 -exec chmod go-w {} +

# Verify shell syntax on core scripts
for rel in     bin/genwancfg     sbin/tempinfo     lib/netifd/proto/ppp.sh     usr/libexec/zx279133-wan-ports     usr/sbin/sr7410-switch-stock     usr/sbin/sr7410-wifi-watchdog     lib/preinit/80_mount_root     etc/init.d/sr7410-feature-guard     etc/init.d/sr7410-wifi-watchdog     etc/board.d/99-z-sr7410-physical-ports     etc/uci-defaults/98-sr7410-ppu5-eth0-migrate     etc/init.d/done     etc/init.d/syncdial
do
    [ -f "$ROOT/$rel" ] && sh -n "$ROOT/$rel"
done

WW_COUNT="$(find "$ROOT" -type f -perm -0002 | wc -l)"
if [ "$WW_COUNT" -ne 0 ]; then
    echo "ERROR: Found $WW_COUNT world-writable files in $ROOT" >&2
    exit 1
fi

echo "SR7410 V5R13 overlay applied and verified cleanly."
