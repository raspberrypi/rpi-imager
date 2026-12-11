#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Raspberry Pi Ltd
#
# Imager's Wi-Fi detection and output against the real tools on simulated
# radios. Setup and usage: README.md.

set -u

TOOLS=${1:?TOOLS_DIR (holds customisation_dump and wifi_akm_probe)}
ROOTS=${2:?ROOTS_DIR (holds the ci, preseed and client Trixie roots)}
WIFI_PASS="correct horse"
WORK=$(mktemp -d /tmp/wifi-sim.XXXXXX)
FAILS=0
RUNAS=${SUDO_USER:-root}

say()  { printf '%s\n' "$*"; }
ok()   { say "ok      $*"; }
bad()  { say "FAIL    $*"; FAILS=$((FAILS + 1)); }
check() {
    if [ "$1" = "$2" ]; then ok "$3 ($2)"; else bad "$3: expected $1, got $2"; fi
}

[ "$(id -u)" = 0 ] || { say "run as root"; exit 2; }
for t in hostapd wpa_supplicant wpa_cli nmcli iw; do
    command -v "$t" >/dev/null || { say "missing $t"; exit 2; }
done
systemctl is-active -q NetworkManager || { say "NetworkManager is not running"; exit 2; }

# wlan0/wlan1: routers (netns ap). wlan2: this machine's NetworkManager for
# detection, then Raspberry Pi OS's in a container. wlan3: wpa_supplicant (netns sta).

cleanup() {
    pkill -F "$WORK/ap0.pid" 2>/dev/null; pkill -F "$WORK/ap1.pid" 2>/dev/null
    [ -n "${STA:-}" ] && pkill -F "$STA/run/sta.pid" 2>/dev/null
    machinectl terminate wifisim-client 2>/dev/null; sleep 1
    systemctl reset-failed wifisim-client 2>/dev/null
    for m in "$WORK"/ov-*/merged; do [ -d "$m" ] && umount -R "$m" 2>/dev/null; done
    ip netns del ap 2>/dev/null; ip netns del sta 2>/dev/null
    modprobe -r mac80211_hwsim 2>/dev/null
    if [ -n "${WIFI_SIM_KEEP:-}" ]; then say "# kept $WORK"; else rm -rf "$WORK"; fi
}
trap cleanup EXIT

modprobe -r mac80211_hwsim 2>/dev/null
modprobe mac80211_hwsim radios=4 || { say "no mac80211_hwsim"; exit 2; }
sleep 1
ip netns add ap; ip netns add sta
for i in 0 1; do iw phy "$(cat /sys/class/net/wlan$i/phy80211/name)" set netns name ap; done
iw phy "$(cat /sys/class/net/wlan3/phy80211/name)" set netns name sta
for _ in $(seq 20); do nmcli -t -f DEVICE,STATE device | grep -q '^wlan2:disconnected' && break; sleep 0.5; done

start_ap() {
    local conf="$WORK/ap$1.conf"
    pkill -F "$WORK/ap$1.pid" 2>/dev/null; sleep 0.5
    {
        printf 'interface=wlan%s\ndriver=nl80211\nssid=%s\nhw_mode=g\nchannel=%s\ncountry_code=GB\n' "$1" "$2" "$4"
        case "$3" in
            wpa3)  printf 'wpa=2\nwpa_key_mgmt=SAE\nrsn_pairwise=CCMP\nieee80211w=2\nsae_pwe=2\nwpa_passphrase=%s\n' "$WIFI_PASS" ;;
            mixed) printf 'wpa=2\nwpa_key_mgmt=WPA-PSK SAE\nrsn_pairwise=CCMP\nieee80211w=1\nsae_pwe=2\nwpa_passphrase=%s\n' "$WIFI_PASS" ;;
            sae-long) printf 'wpa=2\nwpa_key_mgmt=SAE\nrsn_pairwise=CCMP\nieee80211w=2\nsae_pwe=2\nsae_password=%s\n' "$WIFI_PASS" ;;
            wpa2)  printf 'wpa=2\nwpa_key_mgmt=WPA-PSK\nrsn_pairwise=CCMP\nwpa_passphrase=%s\n' "$WIFI_PASS" ;;
            open)  ;;
        esac
    } >"$conf"
    ip netns exec ap hostapd -B -P "$WORK/ap$1.pid" -f "$WORK/ap$1.log" "$conf" >/dev/null
    for _ in $(seq 20); do grep -q 'AP-ENABLED' "$WORK/ap$1.log" 2>/dev/null && return 0; sleep 0.5; done
    bad "hostapd $3 did not start"; return 1
}
stop_aps() { pkill -F "$WORK/ap0.pid" 2>/dev/null; pkill -F "$WORK/ap1.pid" 2>/dev/null; sleep 0.5; }

NMC=""   # empty: this machine's nmcli; then nsenter into the client container
nmc() { $NMC nmcli "$@"; }
wait_seen() {
    for _ in $(seq 30); do
        nmc device wifi rescan ifname wlan2 >/dev/null 2>&1
        [ "$(nmc -t -f SSID device wifi list ifname wlan2 | grep -cx "$1")" -ge "$2" ] && return 0
        sleep 1
    done
    return 1
}

say "# detection"
detect() {
    local out; out=$(runuser -u "$RUNAS" -- "$TOOLS/wifi_akm_probe" "$2")
    check "$1" "$(sed -n 's/.* mode=//p' <<<"$out")" "detect $2 [$out]"
}
for sec in wpa3:wpa3 mixed:secure wpa2:secure open:open; do
    s=${sec%%:*}; want=${sec#*:}
    start_ap 0 "Det-$s" "$s" 6 && wait_seen "Det-$s" 1 && detect "$want" "Det-$s"
    stop_aps
done
# One SSID, WPA3-only on one radio and WPA2 on the other: WPA2 must stay possible.
start_ap 0 Det-split wpa3 1 && start_ap 1 Det-split wpa2 11 && wait_seen Det-split 2 && detect secure Det-split
stop_aps

systemd-run -q --unit=wifisim-client --property=KillMode=mixed systemd-nspawn -q -b --volatile=overlay \
    -D "$ROOTS/client" --private-network --machine=wifisim-client
for _ in $(seq 60); do
    LEADER=$(machinectl show wifisim-client -p Leader --value 2>/dev/null)
    [ -n "$LEADER" ] && nsenter -t "$LEADER" -m -p systemctl is-active -q NetworkManager 2>/dev/null && break
    sleep 1
done
[ -n "${LEADER:-}" ] || { bad "client container did not boot"; exit 1; }
iw phy "$(cat /sys/class/net/wlan2/phy80211/name)" set netns "$LEADER"
NMC="nsenter -t $LEADER -m -u -i -n -p"
for _ in $(seq 20); do nmc -t -f DEVICE,STATE device | grep -q '^wlan2:disconnected' && break; sleep 0.5; done

ov() {
    local d="$WORK/ov-$1"; mkdir -p "$d"/{upper,work,merged}
    mount -t overlay overlay -o "lowerdir=$2,upperdir=$d/upper,workdir=$d/work" "$d/merged"
    mount -t proc proc "$d/merged/proc"; mount -t tmpfs tmpfs "$d/merged/run"
    mount --rbind /dev "$d/merged/dev"
    mkdir -p "$d/merged/boot/firmware"
    printf '%s' "$d/merged"
}

produce() {
    local c=$1 out="$WORK/gen-$1" r f
    mkdir -p "$out" "$WORK/profiles"
    printf '{"wifiSSID":"%s","wifiPassword":"%s","wifiMode":"%s","recommendedWifiCountry":"GB"}\n' \
        "$2" "${4:-$WIFI_PASS}" "$3" >"$out/settings.json"
    "$TOOLS/customisation_dump" "$out/settings.json" "$out" || { bad "$c: customisation_dump"; return; }

    r=$(ov "$c-firstrun" "$ROOTS/ci"); cp "$out/firstrun.sh" "$r/boot/firstrun.sh"; : >"$r/boot/cmdline.txt"
    chroot "$r" sh /boot/firstrun.sh >"$out/firstrun.log" 2>&1
    f="$r/etc/NetworkManager/system-connections/preconfigured.nmconnection"
    [ -f "$f" ] && cp "$f" "$WORK/profiles/$c-firstrun.nmconnection" || bad "$c: firstrun wrote no profile"

    r=$(ov "$c-wpas" "$ROOTS/ci"); cp "$out/firstrun.sh" "$r/boot/firstrun.sh"; : >"$r/boot/cmdline.txt"
    rm -f "$r/usr/lib/raspberrypi-sys-mods/imager_custom"; mkdir -p "$r/etc/wpa_supplicant"
    chroot "$r" sh /boot/firstrun.sh >"$out/wpas.log" 2>&1
    cp "$r/etc/wpa_supplicant/wpa_supplicant.conf" "$WORK/profiles/$c-wpas.conf" 2>/dev/null \
        || bad "$c: firstrun wrote no wpa_supplicant.conf"

    r=$(ov "$c-cloudinit" "$ROOTS/ci"); cp "$out/network-config" "$r/tmp/network-config"
    if chroot "$r" cloud-init devel net-convert -p /tmp/network-config -k yaml -d / -D debian -O netplan \
            >"$out/netconv.log" 2>&1 && chroot "$r" netplan generate >"$out/netplan.log" 2>&1; then
        f=$(ls "$r"/run/NetworkManager/system-connections/netplan-wlan0-*.nmconnection 2>/dev/null | head -1)
        [ -n "$f" ] && cp "$f" "$WORK/profiles/$c-cloudinit.nmconnection" || bad "$c: netplan wrote no wlan0 profile"
    else
        bad "$c: cloud-init/netplan rejected network-config: $(tail -1 "$out/netplan.log" "$out/netconv.log" | tr '\n' ' ')"
    fi

    r=$(ov "$c-preseed" "$ROOTS/preseed"); cp "$out/rpi-preseed.toml" "$r/boot/firmware/rpi-preseed.toml"
    chroot "$r" env RPI_PRESEED_CONFIG=/boot/firmware/rpi-preseed.toml rpi-preseed apply --phase base \
        >"$out/preseed.log" 2>&1
    f=$(grep -l "^ssid=$2\$" "$r"/etc/NetworkManager/system-connections/*.nmconnection 2>/dev/null | head -1)
    [ -n "$f" ] && cp "$f" "$WORK/profiles/$c-preseed.nmconnection" || bad "$c: rpi-preseed wrote no profile"
}

joins_nm() {
    local id; id="wifisim-$(basename "$1" .nmconnection)"
    local dst="/etc/NetworkManager/system-connections/$id.nmconnection"
    sed -e "s/^id=.*/id=$id/" -e '/^interface-name=/d' -e '/^uuid=/d' "$1" \
        | sed "/^\[connection\]/a interface-name=wlan2\nuuid=$(cat /proc/sys/kernel/random/uuid)" \
        | $NMC sh -c "umask 077; cat >'$dst'"
    nmc connection load "$dst" >/dev/null
    nmc connection modify "$id" ipv4.method disabled ipv6.method disabled >/dev/null 2>&1
    if nmc -w 25 connection up "$id" >/dev/null 2>&1; then
        echo "join:$($NMC sh -c 'journalctl -u NetworkManager -n 200 --no-pager' \
            | sed -n "s/.*added 'key_mgmt' value '\(.*\)'.*/\1/p" | tail -1 | tr ' ' ,)"
    else
        echo no
    fi
    nmc connection down "$id" >/dev/null 2>&1; nmc connection delete "$id" >/dev/null 2>&1
}

joins_wpas() {
    local state km
    [ -n "${STA:-}" ] || STA=$(ov sta "$ROOTS/client")
    sed 's|^ctrl_interface=.*|ctrl_interface=/run/sta|' "$1" >"$STA/tmp/sta.conf"
    ip netns exec sta chroot "$STA" wpa_supplicant -B -i wlan3 -c /tmp/sta.conf -P /run/sta.pid -f /tmp/sta.log
    for _ in $(seq 25); do
        state=$(ip netns exec sta chroot "$STA" wpa_cli -p /run/sta -i wlan3 status 2>/dev/null)
        grep -q '^wpa_state=COMPLETED' <<<"$state" && break; state=; sleep 1
    done
    km=$(sed -n 's/^key_mgmt=//p' <<<"$state")
    pkill -F "$STA/run/sta.pid"; sleep 1
    [ -n "$state" ] && echo "join:$km" || echo no
}

verdict() { # the WPA3 tab's output may offer SAE and nothing else
    case "$2" in
        no) echo no ;;
        join:SAE|join:SAE,FT-SAE) echo join ;;
        *) [ "$1" = wpa3 ] && echo join-allowing-wpa2 || echo join ;;
    esac
}

say "# generated output"
# NetworkManager widens a wpa-psk profile to WPA2 or WPA3, so the WPA2/WPA3 tab
# joins WPA3-only routers too. The WPA3 tab's output must never offer WPA2.
for router in wpa3 mixed wpa2; do
    ssid="Gen-$router"
    start_ap 0 "$ssid" "$router" 6 && wait_seen "$ssid" 1 || continue
    for mode in wpa3 secure; do
        c="$mode-$router"; produce "$c" "$ssid" "$mode"
        for path in firstrun cloudinit preseed; do
            p="$WORK/profiles/$c-$path.nmconnection"; [ -f "$p" ] || continue
            got=$(joins_nm "$p"); want=join
            [ "$mode" = wpa3 ] && [ "$router" = wpa2 ] && want=no
            check "$want" "$(verdict "$mode" "$got")" "$path $c [$got]"
        done
        p="$WORK/profiles/$c-wpas.conf"
        if [ -f "$p" ]; then
            got=$(joins_wpas "$p"); want=join
            [ "$mode" = wpa3 ] && [ "$router" = wpa2 ] && want=no
            check "$want" "$(verdict "$mode" "$got")" "wpa_supplicant $c [$got]"
        fi
    done
    stop_aps
done

# hostapd's wpa_passphrase stops at 63, so this router takes sae_password.
say "# 128-character WPA3 passphrase"
long=$(printf 'Correct horse %.0s' $(seq 10) | head -c 128)
if WIFI_PASS=$long start_ap 0 Long sae-long 6 && wait_seen Long 1; then
    produce long-wpa3 Long wpa3 "$long"
    for path in firstrun cloudinit preseed; do
        p="$WORK/profiles/long-wpa3-$path.nmconnection"; [ -f "$p" ] || continue
        got=$(joins_nm "$p"); check join "$(verdict wpa3 "$got")" "$path long-wpa3 [$got]"
    done
    p="$WORK/profiles/long-wpa3-wpas.conf"
    [ -f "$p" ] && { got=$(joins_wpas "$p"); check join "$(verdict wpa3 "$got")" "wpa_supplicant long-wpa3 [$got]"; }
    stop_aps
else
    bad "long-wpa3: router not seen"
fi

say "# $FAILS failure(s)"
[ "$FAILS" = 0 ]
