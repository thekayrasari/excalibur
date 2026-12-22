# excalibur wmi driver

Linux kernel WMI driver for Casper Excalibur gaming laptops.  
Provides per-zone RGB keyboard control, fan speed monitoring, power profile management (`platform_profile` + `hwmon`), and a native GTK4 + Libadwaita control panel via the ACPI/WMI interface.

---

## Table of Contents

- [Supported Models](#supported-models)
- [Prerequisites](#prerequisites)
- [Installation](#installation)
- [Driver Architecture](#driver-architecture)
- [Hardware Protocol](#hardware-protocol)
- [Sysfs Interface](#sysfs-interface)
- [Keyboard Lighting](#keyboard-lighting)
- [Fan Monitoring](#fan-monitoring)
- [Power Plans](#power-plans)
- [Profile Scripts](#profile-scripts)
- [Persistent Boot Configuration](#persistent-boot-configuration)
- [Control Panel](#control-panel)
- [Debugging](#debugging)
- [Adding New Models](#adding-new-models)
- [Known Limitations](#known-limitations)
- [Credits and License](#credits-and-license)

---

## Supported Models

| Model | BIOS | `has_raw_fanspeed` | `has_new_power_plans` | Status |
|---|---|---|---|---|
| EXCALIBUR G650 | any | `false` | `false` | Supported |
| EXCALIBUR G670 | any | `false` | `false` | Supported |
| EXCALIBUR G750 | any | `false` | `false` | Supported |
| EXCALIBUR G900 | CP131 | `false` | `false` | Supported |
| EXCALIBUR G870 | CQ141 | `true` | `true` | Supported |
| EXCALIBUR G770 | CP221 | `true` | `true` | Supported |
| EXCALIBUR G911 | CP132 | `true` | `true` | Supported |

If your model is not listed, the driver still loads and warns in `dmesg`, defaulting `has_raw_fanspeed` to `true` and probing `has_new_power_plans` from `EXCALIBUR_GET_BIOSINFO` (`BIOS >= 262`, falling back to `true` if unavailable). See [Adding New Models](#adding-new-models).

- `has_raw_fanspeed`: Older models (10th-gen Intel and earlier) return fan RPM in big-endian byte order and need `swab16()`; newer models report native little-endian values.
- `has_new_power_plans`: Older models expose 4 EC power plans (`1–4`); 11th-gen and newer models expose 3 EC power plans (`0–2`).

---

## Prerequisites

**Kernel version:** 5.15 minimum. `devm_mutex_init()` requires 6.4+ (on older kernels, use `mutex_init()` and call `mutex_destroy()` in a `remove` callback). On kernels 6.14+, the driver uses `devm_platform_profile_register()`; older kernels fall back to `platform_profile_register()`.

**Build tools:**

```bash
# Ubuntu / Debian
sudo apt install build-essential linux-headers-$(uname -r)

# Arch / Manjaro
sudo pacman -S base-devel linux-headers

# Fedora
sudo dnf install make gcc kernel-devel

# openSUSE
sudo zypper install make gcc kernel-devel
```

**Clang-built kernels (CachyOS, some Arch configs):**

`install.sh` detects the compiler from `/proc/version` and passes `CC=clang LLVM=1 LLVM_IAS=1` automatically. For manual builds:

```bash
make CC=clang LLVM=1 LLVM_IAS=1
```

You need `clang` and `llvm` installed alongside `make`. Mixing `gcc` with a clang-built kernel is unsupported.

**Verify WMI GUID is exposed by firmware:**

```bash
ls /sys/bus/wmi/devices/ | grep 644C5791
```

If nothing is returned, the firmware does not expose the WMI interface and the driver will not bind.

---

## Installation

### Arch-based distros (CachyOS, Manjaro, EndeavourOS)

Install the headers matching your kernel variant before running the installer:

| `uname -r` contains | Headers package |
|---|---|
| `cachyos` | `linux-cachyos-headers` |
| `cachyos-lts` | `linux-cachyos-lts-headers` |
| `cachyos-bore` | `linux-cachyos-bore-headers` |
| `cachyos-hardened` | `linux-cachyos-hardened-headers` |
| `manjaro` | `linux-headers` (via Manjaro Settings Manager) |

```bash
# Example for the default CachyOS kernel
sudo pacman -S linux-cachyos-headers
```

### Installer (`install.sh`)

```bash
git clone https://github.com/thekayrasari/excalibur
cd excalibur

# Interactive wizard (recommended)
sudo ./install.sh

# Non-interactive DKMS install (auto-rebuilds on kernel upgrades)
sudo ./install.sh dkms-install

# Non-interactive manual install
sudo ./install.sh install
```

The installer can set up:
- **Kernel module:** built via DKMS (`/usr/src/excalibur-wmi-1.0.0`) or installed manually to `/lib/modules/$(uname -r)/extra/excalibur.ko`, plus `/etc/modules-load.d/excalibur.conf` for boot auto-load.
- **udev rules:** `/etc/udev/rules.d/99-excalibur.rules` granting `wheel`/`sudo` write access to LED and `hwmon` sysfs attributes.
- **Control panel:** `/usr/local/lib/excalibur-control-panel.py` and launcher `/usr/local/bin/excalibur-panel`, plus system GTK4/Libadwaita bindings if missing.
- **App icon:** `/usr/share/icons/hicolor/scalable/apps/io.github.thekayrasari.Excalibur.svg`.
- **Desktop entry:** `/usr/share/applications/io.github.thekayrasari.Excalibur.desktop` (removes any legacy `excalibur-panel.desktop`).

### Temporary (current session only, safe for testing)

```bash
make
sudo insmod excalibur.ko
```

The module is unloaded on reboot and nothing is written to `/lib/modules/`.

### Uninstall

```bash
# Manual install
sudo ./install.sh uninstall

# DKMS install
sudo ./install.sh dkms-uninstall
```

Or remove the module manually:

```bash
sudo rmmod excalibur
sudo rm /lib/modules/$(uname -r)/extra/excalibur.ko
sudo rm /etc/modules-load.d/excalibur.conf
sudo depmod -a
```

---

## Driver Architecture

### State Container

All mutable driver state lives in `struct excalibur_wmi_data`, allocated with `devm_kzalloc` during probe and attached to the WMI device via `dev_set_drvdata`. No mutable file-scope globals are used.

```c
struct excalibur_wmi_data {
    struct wmi_device     *wdev;
    bool                   has_raw_fanspeed;
    bool                   has_new_power_plans;
    struct mutex           lock;                       /* protects zones[] + HW access */
    struct excalibur_zone  zones[EXCALIBUR_ZONE_COUNT]; /* left, middle, right, corners */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 14, 0)
    struct device         *ppdev;
#else
    struct platform_profile_handler pprof;
#endif
};
```

### Per-Zone LED State

Each of the four hardware zones embeds a `struct led_classdev_mc` (multicolor LED class device) with three RGB sub-LED descriptors (`red`, `green`, `blue`, each `0–255`):

```c
struct excalibur_zone {
    struct led_classdev_mc  mc_cdev;    /* brightness (0–255), multi_index, multi_intensity */
    struct mc_subled        subleds[3]; /* R, G, B descriptors */
    u8                      zone_id;    /* hardware zone ID (0x03–0x07) */
    u8                      mode;       /* animation mode nibble (0–7) */
};
```

The custom sysfs attribute group (`color`, `mode`, `available_modes`, `raw`) is attached via `devm_device_add_group()` after `devm_led_classdev_multicolor_register()` so it coexists with the standard multicolor attributes (`multi_index`, `multi_intensity`).

### Commit Path & Split-Range Dimming

Every change to color, mode, or brightness goes through `excalibur_commit_zone()` under `drv->lock`, packing `mode`, hardware `alpha`, and `R/G/B` with `FIELD_PREP` and sending the word via `excalibur_set()` (`wmidev_block_set()`):

- `brightness == 0` or `mode == off`: `alpha = 0`, RGB = `(0, 0, 0)`.
- `mode == random` or `rainbow`: `alpha = 1` for `1..127`, `alpha = 2` for `128..255` (firmware ignores RGB).
- All other modes (split-range hybrid dimming):
  - `1..127` → `alpha = 1`, RGB scaled across `1..255` via `led_mc_calc_color_components()`.
  - `128..255` → `alpha = 2`, RGB scaled across `128..255`.

Because firmware propagates brightness across all three keyboard zones whenever any one is written, `excalibur_kbd_brightness_set()` updates the cached brightness on `left`, `middle`, and `right` and commits each individually so per-zone colors and modes are preserved. Corner LEDs commit independently.

### WMI Transport

`excalibur_set()` writes a command to the WMI block; `excalibur_query()` writes a read command and fetches the buffer via `wmidev_block_query()`.

```c
struct excalibur_wmi_args {
    u16 a0;   /* direction: 0xfa00 READ, 0xfb00 WRITE */
    u16 a1;   /* 0x0100 SET_LED, 0x0200 GET_HARDWAREINFO, 0x0201 GET_BIOSINFO, 0x0300 POWERPLAN */
    u32 a2;   /* zone_id (for LED) or plan value (for POWERPLAN) */
    u32 a3;   /* data word (for SET_LED) */
    u32 a4;   /* CPU fan speed (in query response) */
    u32 a5;   /* GPU fan speed (in query response) */
    u32 a6, rev0, rev1;
};
```

---

## Hardware Protocol

### WMI GUID

```
644C5791-B7B0-4123-A90B-E93876E0DAAD
```

### LED Data Word Layout

```
 31      28 27      24 23    16 15     8 7      0
 ┌─────────┬──────────┬────────┬────────┬────────┐
 │  mode   │  alpha   │  red   │ green  │  blue  │
 │ [31:28] │ [27:24]  │[23:16] │ [15:8] │  [7:0] │
 └─────────┴──────────┴────────┴────────┴────────┘
   nibble    nibble     byte     byte     byte
```

`alpha` is the hardware brightness nibble (`0x0` = off, `0x1` = low, `0x2` = high), derived from the `0–255` sysfs `brightness` value.

Example — red, full brightness, static mode: `mode=0x1, alpha=0x2, R=0xFF, G=0x00, B=0x00` → `0x12FF0000`.

### Zone IDs

Firmware labels the left and right keyboard zones in reverse relative to the physical layout; the driver maps them to the correct physical names:

| ID | Zone |
|---|---|
| `0x05` | Left keyboard zone (`excalibur::kbd_backlight-left`) |
| `0x04` | Middle keyboard zone (`excalibur::kbd_backlight-middle`) |
| `0x03` | Right keyboard zone (`excalibur::kbd_backlight-right`) |
| `0x06` | All keyboard zones broadcast (firmware-side; unused by the commit path) |
| `0x07` | Corner LEDs (`excalibur::kbd_backlight-corners`) |

### Animation Mode Nibble Values

Confirmed by hardware brute-force on G870 (BIOS CQ141):

| Nibble | Name | Behavior |
|---|---|---|
| `0x0` | `off` | LEDs off |
| `0x1` | `static` | Solid color |
| `0x2` | `blink` | On/off flashing |
| `0x3` | `fade` | Smooth breathing |
| `0x4` | `heartbeat` | Double-pulse |
| `0x5` | `wave` | Left-to-right color sweep (discrete steps) |
| `0x6` | `random` | Random color per zone every ~1 second |
| `0x7` | `rainbow` | Smooth rainbow cycle across all zones |
| `0x8–0xf` | — | Overflow; hardware falls back to rainbow |

> **Note:** Mode `0x7` (rainbow) was discovered on the G870 and extends earlier references that stopped at `0x6`.

### Power Plan Values

Sent as `a2` in an `EXCALIBUR_POWERPLAN` (`0x0300`) write command.

**Legacy models (10th-gen Intel and older, `has_new_power_plans = false`):**

| Value | EC Plan | `platform_profile` | Control Panel |
|---|---|---|---|
| `1` | High Power | `performance` | Performance |
| `2` | Gaming | `balanced-performance` | Gaming |
| `3` | Text Mode | `balanced` | Balanced |
| `4` | Low Power | `low-power` | Power Saver |

**Newer models (11th-gen Intel and newer / BIOS >= 262, `has_new_power_plans = true`):**

| Value | EC Plan | `platform_profile` | Control Panel |
|---|---|---|---|
| `0` | High Performance | `performance` | Performance |
| `1` | Gaming | `balanced` | Balanced |
| `2` | Office | `low-power` | Power Saver |

### Fan Speed Encoding

Fan speeds are returned in `a4` (CPU) and `a5` (GPU) of a `GET_HARDWAREINFO` query response, in RPM.

```c
static u16 excalibur_decode_fanspeed(struct excalibur_wmi_data *drv, u32 raw)
{
    u16 val = (u16)raw;

    if (!drv->has_raw_fanspeed)
        val = swab16(val);  /* big-endian → little-endian on older models */
    return val;
}
```

---

## Sysfs Interface

### LED Devices

```
/sys/class/leds/excalibur::kbd_backlight-left/
/sys/class/leds/excalibur::kbd_backlight-middle/
/sys/class/leds/excalibur::kbd_backlight-right/
/sys/class/leds/excalibur::kbd_backlight-corners/
```

| Attribute | Access | Description |
|---|---|---|
| `brightness` | RW | Brightness level: `0–255` |
| `max_brightness` | RO | Always `255` |
| `multi_index` | RO | Sub-LED order: `red green blue` |
| `multi_intensity` | RW | RGB values as three space-separated integers `0–255` (e.g. `255 0 128`) |
| `color` | WO | 6-digit hex RGB: `RRGGBB` (no `#`) |
| `mode` | RW | Animation mode name (`off` … `rainbow`) |
| `available_modes` | RO | Space-separated list of valid mode names |
| `raw` | WO | Debug: send raw 32-bit hex data word directly to hardware |

### hwmon Device

Registered as `excalibur_wmi` under `/sys/class/hwmon/hwmon*/`:

| File | Access | Description |
|---|---|---|
| `fan1_input` | RO | CPU fan speed in RPM |
| `fan1_label` | RO | `cpu_fan` |
| `fan2_input` | RO | GPU fan speed in RPM |
| `fan2_label` | RO | `gpu_fan` |
| `pwm1` | RW | Raw EC power plan (`0–2` on 11th-gen+, `1–4` on legacy); triggers `platform_profile_notify()` |

### Platform Profile

Exposed as `excalibur-wmi` via the standard ACPI `platform_profile` interface (`/sys/firmware/acpi/platform_profile` and `/sys/firmware/acpi/platform_profile_choices`, plus `/sys/class/platform-profile/platform-profile-*/` on kernel 6.14+).

---

## Keyboard Lighting

### Color (`color` or `multi_intensity`)

```bash
# Custom hex attribute (no # prefix)
echo FF0000 | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/color   # red
echo 00FF00 | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/color   # green
echo 0000FF | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/color   # blue
echo FFFFFF | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/color   # white
echo 00FFFF | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/color   # cyan
echo FF00FF | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/color   # magenta

# Standard multicolor LED attribute (used by KDE Kameleon, etc.)
echo "255 0 128" | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/multi_intensity
cat /sys/class/leds/excalibur::kbd_backlight-left/multi_intensity
```

Color has no effect in `rainbow` or `random` mode since the firmware overrides it.

### Brightness

```bash
echo 0   | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/brightness  # off
echo 127 | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/brightness  # medium (alpha=1 max)
echo 255 | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/brightness  # full   (alpha=2 max)
```

Writing brightness to any keyboard zone (`left`, `middle`, `right`) updates all three zones while preserving their individual colors and modes. Corner LED brightness is independent.

### Mode

```bash
echo static    | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/mode
echo fade      | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/mode
echo rainbow   | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/mode

# Read current mode / list all valid modes
cat /sys/class/leds/excalibur::kbd_backlight-left/mode
cat /sys/class/leds/excalibur::kbd_backlight-left/available_modes
```

Valid modes: `off`, `static`, `blink`, `fade`, `heartbeat`, `wave`, `random`, `rainbow`.

### Raw Debug Attribute

Sends an arbitrary 32-bit data word directly to the hardware zone register, bypassing validation and field parsing.

```bash
# Format: 8 hex digits = {mode nibble}{alpha nibble}{RR}{GG}{BB}
# Example: mode=0x7 (rainbow), alpha=0x2 (high), color=white
echo 72FFFFFF | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/raw

# Probe all mode nibbles
for mode in 0 1 2 3 4 5 6 7 8 9 a b c d e f; do
    echo "${mode}2FF0000" | sudo tee /sys/class/leds/excalibur::kbd_backlight-left/raw > /dev/null
    read -p "Mode 0x$mode — what do you see? " answer
    echo "0x$mode = $answer"
done
```

`raw_store()` logs via `dev_dbg()` (enable dynamic debug or raise the console log level to inspect):

```
excalibur-wmi: raw: zone=0x05 data=0x72FFFFFF ret=0
```

---

## Fan Monitoring

```bash
# Read CPU and GPU fan speeds in RPM
cat /sys/class/hwmon/hwmon*/fan1_input   # CPU
cat /sys/class/hwmon/hwmon*/fan2_input   # GPU

# Live monitoring
watch -n 1 "cat /sys/class/hwmon/hwmon*/fan1_input /sys/class/hwmon/hwmon*/fan2_input"

# Using lm-sensors
sensors
```

Fan speed cannot be set directly; firmware ties fan curves to the active power plan.

---

## Power Plans

### Via `power-profiles-daemon` / `platform_profile` (Recommended)

Works automatically across both legacy and newer models, and integrates with GNOME and KDE power sliders:

```bash
cat /sys/firmware/acpi/platform_profile_choices
powerprofilesctl list

cat /sys/firmware/acpi/platform_profile
powerprofilesctl get

powerprofilesctl set performance
powerprofilesctl set balanced
powerprofilesctl set power-saver
```

### Via `hwmon` `pwm1`

```bash
cat /sys/class/hwmon/hwmon*/pwm1

# 11th-gen and newer (G770 CP221, G870, G911, ...)
echo 0 | sudo tee /sys/class/hwmon/hwmon*/pwm1   # High Performance
echo 1 | sudo tee /sys/class/hwmon/hwmon*/pwm1   # Gaming
echo 2 | sudo tee /sys/class/hwmon/hwmon*/pwm1   # Office

# 10th-gen and older (G650, G670, G750, G900 CP131)
echo 1 | sudo tee /sys/class/hwmon/hwmon*/pwm1   # High Power
echo 2 | sudo tee /sys/class/hwmon/hwmon*/pwm1   # Gaming
echo 3 | sudo tee /sys/class/hwmon/hwmon*/pwm1   # Text Mode
echo 4 | sudo tee /sys/class/hwmon/hwmon*/pwm1   # Low Power
```

---

## Profile Scripts

These examples use `powerprofilesctl` (generation-agnostic) and the current `0–255` brightness scale.

**Gaming** — performance profile, red static at full brightness:

```bash
#!/bin/bash
powerprofilesctl set performance
for zone in left middle right corners; do
    echo FF0000 | tee /sys/class/leds/excalibur::kbd_backlight-$zone/color
    echo static | tee /sys/class/leds/excalibur::kbd_backlight-$zone/mode
done
echo 255 | tee /sys/class/leds/excalibur::kbd_backlight-left/brightness
echo 255 | tee /sys/class/leds/excalibur::kbd_backlight-corners/brightness
```

**Battery** — power-saver profile, dim blue fade:

```bash
#!/bin/bash
powerprofilesctl set power-saver
for zone in left middle right corners; do
    echo 0000FF | tee /sys/class/leds/excalibur::kbd_backlight-$zone/color
    echo fade   | tee /sys/class/leds/excalibur::kbd_backlight-$zone/mode
done
echo 127 | tee /sys/class/leds/excalibur::kbd_backlight-left/brightness
echo 127 | tee /sys/class/leds/excalibur::kbd_backlight-corners/brightness
```

**Rainbow** — balanced profile, full rainbow:

```bash
#!/bin/bash
powerprofilesctl set balanced
for zone in left middle right corners; do
    echo rainbow | tee /sys/class/leds/excalibur::kbd_backlight-$zone/mode
done
echo 255 | tee /sys/class/leds/excalibur::kbd_backlight-left/brightness
echo 255 | tee /sys/class/leds/excalibur::kbd_backlight-corners/brightness
```

**RGB Split** — three-zone red/green/blue:

```bash
#!/bin/bash
echo FF0000 | tee /sys/class/leds/excalibur::kbd_backlight-left/color
echo 00FF00 | tee /sys/class/leds/excalibur::kbd_backlight-middle/color
echo 0000FF | tee /sys/class/leds/excalibur::kbd_backlight-right/color
for zone in left middle right; do
    echo static | tee /sys/class/leds/excalibur::kbd_backlight-$zone/mode
done
echo 255 | tee /sys/class/leds/excalibur::kbd_backlight-left/brightness
```

**Off** — LEDs off, power-saver profile:

```bash
#!/bin/bash
powerprofilesctl set power-saver
for zone in left middle right corners; do
    echo off | tee /sys/class/leds/excalibur::kbd_backlight-$zone/mode
done
```

---

## Persistent Boot Configuration

Create a profile script and a systemd oneshot service to apply it at boot:

```bash
sudo nano /usr/local/bin/excalibur-profile.sh
# paste profile content, save

sudo chmod +x /usr/local/bin/excalibur-profile.sh

sudo tee /etc/systemd/system/excalibur.service > /dev/null <<EOF
[Unit]
Description=Excalibur laptop profile
After=multi-user.target

[Service]
Type=oneshot
ExecStart=/usr/local/bin/excalibur-profile.sh

[Install]
WantedBy=multi-user.target
EOF

sudo systemctl enable --now excalibur.service
```

---

## Control Panel

A native GTK4 + Libadwaita app (`control-panel.py`) with application ID `io.github.thekayrasari.Excalibur`.

**Requirements (system packages):**

```bash
# Arch / CachyOS / Manjaro
sudo pacman -S python-gobject gtk4 libadwaita

# Fedora
sudo dnf install python3-gobject gtk4 libadwaita

# Debian / Ubuntu
sudo apt install python3-gi gir1.2-gtk-4.0 gir1.2-adw-1

# openSUSE
sudo zypper install python3-gobject typelib-1_0-Gtk-4_0 typelib-1_0-Adw-1
```

**Running:**

```bash
python3 control-panel.py
```

Or launch `excalibur-panel` (or **Excalibur Control Center** from your app launcher) after running `install.sh`. Run it as your normal user — the installer adds udev rules granting `wheel`/`sudo` group write access. Never run the GTK app with `sudo`.

The custom app icon lives at `icons/hicolor/scalable/apps/io.github.thekayrasari.Excalibur.svg` and is loaded automatically both when running from the repo and after installation to `/usr/share/icons/hicolor/scalable/apps/`.

**Features:**

- **Power Profile:** Segmented toggle matching `platform_profile` names — **Performance**, **Balanced**, and **Power Saver** on 11th-gen+ models (plus **Gaming** on legacy 4-plan models).
- **Fans:** Live 1 s CPU and GPU RPM readouts with color-coded thresholds (stopped, `< 2000`, `2000–3999`, `≥ 4000`).
- **Keyboard Lighting:** Zone selector (`All Zones`, `Left`, `Middle`, `Right`, `Corners`), animation mode dropdown (populated from `available_modes`), native `Gtk.ColorDialogButton` with hex readout and 11 quick swatches, brightness slider (uses `max_brightness`: `0–255`), and a single `Apply` button. Falls back to `multi_intensity` if `color`/`mode` attributes are absent on an older loaded module.
- **Status Banner:** Warns when the driver isn't loaded, sysfs nodes are read-only, or custom attributes are missing while keeping read-only monitoring active.

**Keyboard Shortcuts:**

| Shortcut | Action |
|---|---|
| `Ctrl+R` / `F5` | Refresh driver status, fans, and power profile |
| `Ctrl+Q` | Quit |

**Sysfs Nodes Used:**

- `/sys/class/leds/excalibur::kbd_backlight-{zone}/{color,multi_intensity,mode,brightness,available_modes,max_brightness}`
- `/sys/class/hwmon/hwmon*/{fan1_input,fan2_input,pwm1}`
- `/sys/class/platform-profile/platform-profile-*/{name,choices}` and `/sys/firmware/acpi/platform_profile_choices`

---

## Debugging

```bash
# Check module is loaded and inspect logs
lsmod | grep excalibur
sudo dmesg | grep excalibur
sudo dmesg -w | grep excalibur

# Verify WMI GUID and created sysfs nodes
ls /sys/bus/wmi/devices/ | grep 644C5791
find /sys/class/leds/excalibur* -maxdepth 1 2>/dev/null
find /sys/class/hwmon/hwmon* -maxdepth 1 \( -name "fan*" -o -name "pwm*" \) 2>/dev/null

# Live status dashboard
watch -n 1 '
hwmon=$(grep -l "^excalibur_wmi$" /sys/class/hwmon/hwmon*/name 2>/dev/null | head -n1 | xargs -r dirname)
echo "=== Excalibur Status ==="
printf "Profile    : "; cat /sys/firmware/acpi/platform_profile 2>/dev/null || echo "n/a"
if [ -n "$hwmon" ]; then
    printf "Raw pwm1   : "; cat "$hwmon/pwm1"
    printf "CPU Fan    : %s RPM\n" "$(cat "$hwmon/fan1_input")"
    printf "GPU Fan    : %s RPM\n" "$(cat "$hwmon/fan2_input")"
fi
echo ""
echo "=== Keyboard Zones ==="
for zone in left middle right corners; do
    printf "%-8s mode=%-10s brightness=%s\n" "$zone" \
        "$(cat /sys/class/leds/excalibur::kbd_backlight-$zone/mode)" \
        "$(cat /sys/class/leds/excalibur::kbd_backlight-$zone/brightness)"
done
'
```

- **Module loads but no LED sysfs nodes appear:** The WMI GUID matched, but `probe` failed. Check `dmesg` for the error code.
- **"Unrecognised model" warning in `dmesg`:** Your model is not in `excalibur_dmi_list[]`. `has_raw_fanspeed` defaults to `true`, and `has_new_power_plans` is probed from `EXCALIBUR_GET_BIOSINFO` (`>= 262`, else `true`). See [Adding New Models](#adding-new-models).
- **Build fails on `devm_mutex_init`:** Kernel is older than 6.4; replace with `mutex_init(&drv->lock)` and add a `remove` callback calling `mutex_destroy(&drv->lock)`.
- **Build fails on `wmidev_block_set`:** Kernel uses the older `wmi_set_block` API; replace `wmidev_block_set(drv->wdev, 0, &input)` with `wmi_set_block(EXCALIBUR_WMI_GUID, 0, &input)`.

---

## Adding New Models

1. Read your DMI strings:

```bash
sudo dmidecode -s system-manufacturer
sudo dmidecode -s system-product-name
sudo dmidecode -s bios-version
```

2. Add an entry to `excalibur_dmi_list[]` in `excalibur.c`:

```c
{
    .callback    = dmi_matched,
    .ident       = "EXCALIBUR GXXX",
    .matches     = {
        DMI_MATCH(DMI_SYS_VENDOR,   "CASPER BILGISAYAR SISTEMLERI"),
        DMI_MATCH(DMI_PRODUCT_NAME, "EXCALIBUR GXXX"),
        DMI_MATCH(DMI_BIOS_VERSION, "XXXXX"),   /* omit if not needed */
    },
    .driver_data = (void *)&excalibur_quirk_new_gen, /* or &excalibur_quirk_old_gen */
},
```

- Use `&excalibur_quirk_old_gen` for 10th-gen Intel and older (`has_raw_fanspeed = false`, `has_new_power_plans = false`).
- Use `&excalibur_quirk_new_gen` for 11th-gen Intel and newer (`has_raw_fanspeed = true`, `has_new_power_plans = true`).
- If a model mixes those two flags, define a dedicated `static const struct excalibur_quirk`.

3. If your model's animation mode nibbles differ, probe them using the `raw` attribute (see [Raw Debug Attribute](#raw-debug-attribute)).

4. Rebuild, test, and open a pull request with your findings.

---

## Known Limitations

- **No LED state or brightness read-back:** Firmware does not report current LED state. Changes made via hardware hotkeys make the driver cache stale until the next sysfs write.
- **No per-key RGB:** Hardware exposes three keyboard zones and one corner zone.
- **No direct fan speed control:** Fan curves are firmware-managed and tied to the active power plan.
- **Mode nibble values may vary by model:** Confirmed on the G870 (BIOS CQ141); use `raw` to verify on untested hardware.

---

## Credits and License

Based on the [`casper-wmi` patch](https://lore.kernel.org/all/20240806205001.191551-1-mustafa.eskieksi@gmail.com/) by Mustafa Ekşi.

Licensed under GPL-2.0-or-later. See [LICENSE](LICENSE).
