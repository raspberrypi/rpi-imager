# Wi-Fi simulation harness

`run_wifi_sim.sh` checks Imager's Wi-Fi handling against the real tools, on
simulated radios (`mac80211_hwsim`) with `hostapd` as the router:

1. **Detection.** Imager's NetworkManager code (`wifi_akm_probe`), against this
   machine's NetworkManager, must pick the right wizard tab for WPA3-only, WPA2/WPA3, WPA2-only and open routers, and
   WPA2/WPA3 for one SSID that is WPA3-only on one radio and WPA2 on another.
2. **Generated output.** For the WPA3-only and WPA2/WPA3 tabs, the files Imager
   writes (`customisation_dump`) go through the software a Raspberry Pi OS
   Trixie image runs:
   - `firstrun.sh` with the real `imager_custom` (systemd images);
   - `firstrun.sh` without `imager_custom` (the `wpa_supplicant` fallback);
   - `network-config` through cloud-init and netplan, with `rpi-cloud-init-mods`;
   - `rpi-preseed.toml` through `rpi-preseed`.

   Each resulting profile must join, or fail to join, WPA3-only, WPA2/WPA3 and
   WPA2-only routers as expected. Joining uses Raspberry Pi OS's own
   NetworkManager, booted in a container, and its `wpa_supplicant`. The WPA3-only
   tab's output must offer SAE and nothing else.

   A 128-character passphrase, the WPA3-only tab's limit, must join on every
   path.

It needs root, and loads and unloads `mac80211_hwsim`. Run it on a disposable
Linux machine or VM, not a workstation.

## Setup (Ubuntu 26.04)

Stop NetworkManager taking the machine's own network before installing it:

```sh
sudo mkdir -p /etc/NetworkManager/conf.d
sudo tee /etc/NetworkManager/conf.d/90-wifi-sim.conf <<'EOF'
[main]
dns=none
no-auto-default=*
[keyfile]
unmanaged-devices=*,except:interface-name:wlan*
EOF
sudo apt install hostapd wpasupplicant network-manager iw mmdebstrap
```

Build the three Trixie roots: `ci` and `preseed` to generate profiles (rpi-preseed
conflicts with cloud-init, as on real images), and `client` to join with them. The keyring must be somewhere apt's `_apt` user can read:

```sh
K=/usr/local/share/wifi-sim/raspberrypi-archive-keyring.gpg   # from raspberrypi-archive-keyring
for v in ci:netplan.io,cloud-init,raspberrypi-sys-mods,raspi-config,rpi-cloud-init-mods,uuid,network-manager,systemd \
         preseed:rpi-preseed,network-manager,systemd \
         client:systemd,systemd-sysv,dbus,network-manager,wpasupplicant,iw,iproute2; do
  sudo mmdebstrap --variant=apt --include=${v#*:} --keyring=/usr/share/keyrings --keyring=$K \
    trixie /srv/wifi-sim/${v%%:*} "deb http://deb.debian.org/debian trixie main" \
    "deb [signed-by=$K] http://archive.raspberrypi.com/debian trixie main"
done
```

Build the tools from a tree configured with `-DBUILD_TESTING=ON`:

```sh
cmake --build build --target customisation_dump wifi_akm_probe
```

## Run

```sh
sudo src/test/wifi_sim/run_wifi_sim.sh build/test /srv/wifi-sim
```

It takes about four minutes and exits non-zero on any failure.
`WIFI_SIM_KEEP=1` keeps the generated files and logs.

## Limits

`mac80211_hwsim` is not a Raspberry Pi radio. On a Pi, whether NetworkManager
offers SAE depends on the driver and firmware reporting it, so this cannot
replace a test on hardware.
