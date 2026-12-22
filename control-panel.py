#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
control-panel.py — GTK4 + Libadwaita control app for the excalibur-wmi kernel driver.

Requires system packages (no pip/venv needed):
    Fedora:         sudo dnf install python3-gobject gtk4 libadwaita
    Arch/CachyOS:   sudo pacman -S python-gobject gtk4 libadwaita
    Debian/Ubuntu:  sudo apt install python3-gi gir1.2-gtk-4.0 gir1.2-adw-1
    openSUSE:       sudo zypper install python3-gobject typelib-1_0-Gtk-4_0 typelib-1_0-Adw-1

Run as your normal user (udev rules grant group write access to sysfs):
    python3 control-panel.py
"""

from __future__ import annotations

import glob
import os
import sys
from dataclasses import dataclass, field
from pathlib import Path

import gi

gi.require_version("Gdk", "4.0")
gi.require_version("Gtk", "4.0")
gi.require_version("Adw", "1")

from gi.repository import Adw, Gdk, Gio, GLib, Gtk  # noqa: E402

# ─────────────────────────────────────────────────────────────────────────────
# Constants & Sysfs helpers
# ─────────────────────────────────────────────────────────────────────────────

APP_ID = "io.github.thekayrasari.Excalibur"
APP_ICON = APP_ID
APP_VERSION = "1.0"
LOCAL_ICON_DIR = Path(__file__).resolve().parent / "icons"
LED_BASE = "/sys/class/leds"
HWMON_BASE = "/sys/class/hwmon"
PLATFORM_PROFILE_BASE = "/sys/class/platform-profile"
ZONE_NAMES = ("left", "middle", "right", "corners")
ZONE_LABELS = {
    "all": "All Zones",
    "left": "Left",
    "middle": "Middle",
    "right": "Right",
    "corners": "Corners",
}
ZONE_OPTIONS = ("all", "left", "middle", "right", "corners")

# Matched to platform_profile names in excalibur.c
LEGACY_POWER_PLANS: tuple[tuple[int, str], ...] = (
    (1, "Performance"),
    (2, "Gaming"),
    (3, "Balanced"),
    (4, "Power Saver"),
)

NEW_POWER_PLANS: tuple[tuple[int, str], ...] = (
    (0, "Performance"),
    (1, "Balanced"),
    (2, "Power Saver"),
)

COLOR_PRESETS: tuple[tuple[str, str], ...] = (
    ("White", "FFFFFF"),
    ("Red", "FF0000"),
    ("Orange", "FF8000"),
    ("Yellow", "FFFF00"),
    ("Green", "00FF00"),
    ("Cyan", "00FFFF"),
    ("Blue", "0000FF"),
    ("Magenta", "FF00FF"),
    ("Purple", "800080"),
    ("Pink", "FF69B4"),
    ("Off", "000000"),
)

CUSTOM_CSS = """
.rpm-value {
    font-weight: 600;
    font-variant-numeric: tabular-nums;
}
.rpm-stopped { color: alpha(currentColor, 0.45); }
.rpm-low     { color: @success_color; }
.rpm-mid     { color: @warning_color; }
.rpm-high    { color: @error_color; }

button.color-swatch {
    min-width: 24px;
    min-height: 24px;
    padding: 0;
    border-radius: 9999px;
    border: 2px solid alpha(currentColor, 0.16);
    box-shadow: none;
    background-image: none;
}
button.color-swatch:hover {
    border-color: alpha(currentColor, 0.55);
}
button.color-swatch.selected-swatch {
    border: 2px solid @accent_color;
    outline: 2px solid alpha(@accent_color, 0.35);
    outline-offset: 1px;
}
.hex-label {
    font-family: monospace;
    font-variant-numeric: tabular-nums;
}
""" + "\n".join(
    f"button.swatch-{hex_color.lower()} {{ background-color: #{hex_color}; }}"
    for _name, hex_color in COLOR_PRESETS
)


def _read(path: str) -> str | None:
    try:
        return Path(path).read_text().strip()
    except OSError:
        return None


def _write(path: str, value: str) -> tuple[bool, str]:
    try:
        Path(path).write_text(value)
        return True, ""
    except PermissionError:
        p = Path(path)
        return False, f"Permission denied: {p.parent.name}/{p.name}"
    except FileNotFoundError:
        p = Path(path)
        return False, f"Missing attribute: {p.parent.name}/{p.name}"
    except OSError as exc:
        return False, str(exc)


def find_hwmon_path() -> str | None:
    for name_path in glob.glob(f"{HWMON_BASE}/hwmon*/name"):
        if _read(name_path) == "excalibur_wmi":
            return str(Path(name_path).parent)
    return None


def led_path(zone: str, attr: str) -> str:
    return f"{LED_BASE}/excalibur::kbd_backlight-{zone}/{attr}"


def has_led_nodes() -> bool:
    return bool(glob.glob(f"{LED_BASE}/excalibur::kbd_backlight-*"))


def has_custom_led_attrs(zone: str = "left") -> bool:
    return (
        os.path.exists(led_path(zone, "color"))
        and os.path.exists(led_path(zone, "mode"))
    )


def get_available_modes(zone: str = "left") -> list[str]:
    raw = _read(led_path(zone, "available_modes"))
    if raw:
        return raw.split()
    return ["off", "static", "blink", "fade", "heartbeat", "wave", "random", "rainbow"]


def get_max_brightness(zone: str = "left") -> int:
    raw = _read(led_path(zone, "max_brightness"))
    if raw:
        try:
            val = int(raw)
            if val > 0:
                return val
        except ValueError:
            pass
    return 255


def detect_new_power_plans(hwmon_path: str | None) -> bool:
    for name_path in glob.glob(f"{PLATFORM_PROFILE_BASE}/platform-profile-*/name"):
        if _read(name_path) == "excalibur-wmi":
            choices = _read(str(Path(name_path).parent / "choices"))
            if choices:
                return "balanced-performance" not in choices.split()

    acpi_choices = _read("/sys/firmware/acpi/platform_profile_choices")
    if acpi_choices:
        return "balanced-performance" not in acpi_choices.split()

    if hwmon_path and _read(f"{hwmon_path}/pwm1") == "0":
        return True

    return False


def has_write_access(hwmon_path: str | None) -> bool:
    candidates: list[str] = []
    if hwmon_path:
        p = f"{hwmon_path}/pwm1"
        if os.path.exists(p):
            candidates.append(p)
    for zone in ZONE_NAMES:
        for attr in ("color", "multi_intensity", "mode", "brightness"):
            p = led_path(zone, attr)
            if os.path.exists(p):
                candidates.append(p)
    if not candidates:
        return True
    return all(os.access(path, os.W_OK) for path in candidates)


def hex_to_rgba(hex_color: str) -> Gdk.RGBA:
    rgba = Gdk.RGBA()
    cleaned = hex_color.lstrip("#")
    if len(cleaned) != 6 or not rgba.parse(f"#{cleaned}"):
        rgba.parse("#FFFFFF")
    return rgba


def rgba_to_hex(rgba: Gdk.RGBA) -> str:
    r = max(0, min(255, round(rgba.red * 255)))
    g = max(0, min(255, round(rgba.green * 255)))
    b = max(0, min(255, round(rgba.blue * 255)))
    return f"{r:02X}{g:02X}{b:02X}"


# ─────────────────────────────────────────────────────────────────────────────
# State
# ─────────────────────────────────────────────────────────────────────────────

@dataclass
class ZoneState:
    color: str = "FFFFFF"
    mode: str = "static"
    brightness: int = 255


@dataclass
class AppState:
    hwmon_path: str | None = None
    led_present: bool = False
    has_custom_attrs: bool = False
    new_power_plans: bool = False
    modes: list[str] = field(default_factory=list)
    max_brightness: int = 255
    zones: dict[str, ZoneState] = field(default_factory=dict)
    power_plan: int | None = None

    def refresh_driver_info(self) -> None:
        self.hwmon_path = find_hwmon_path()
        self.led_present = has_led_nodes()
        self.has_custom_attrs = has_custom_led_attrs()
        self.modes = get_available_modes()
        self.max_brightness = get_max_brightness()
        self.new_power_plans = detect_new_power_plans(self.hwmon_path)

        if not self.zones:
            self.zones = {
                z: ZoneState(brightness=self.max_brightness) for z in ZONE_NAMES
            }

        for z in ZONE_NAMES:
            mode = _read(led_path(z, "mode"))
            if mode and mode in self.modes:
                self.zones[z].mode = mode
            raw_b = _read(led_path(z, "brightness"))
            if raw_b:
                try:
                    self.zones[z].brightness = max(0, min(self.max_brightness, int(raw_b)))
                except ValueError:
                    pass
            raw_rgb = _read(led_path(z, "multi_intensity"))
            if raw_rgb:
                parts = raw_rgb.split()
                if len(parts) == 3:
                    try:
                        r, g, b = (max(0, min(255, int(v))) for v in parts)
                        self.zones[z].color = f"{r:02X}{g:02X}{b:02X}"
                    except ValueError:
                        pass

    @property
    def driver_loaded(self) -> bool:
        return bool(self.hwmon_path or self.led_present)

    @property
    def power_plans(self) -> tuple[tuple[int, str], ...]:
        return NEW_POWER_PLANS if self.new_power_plans else LEGACY_POWER_PLANS


# ─────────────────────────────────────────────────────────────────────────────
# Main Window
# ─────────────────────────────────────────────────────────────────────────────

class ExcaliburWindow(Adw.ApplicationWindow):
    def __init__(self, app: Adw.Application) -> None:
        super().__init__(application=app, title="Excalibur")
        self.set_default_size(460, 560)
        self.set_size_request(360, 440)

        self._state = AppState()
        self._state.refresh_driver_info()
        self._selected_hex = "FFFFFF"
        self._selected_zone = "all"
        self._syncing_plan = False
        self._syncing_lighting = False
        self._poll_source_id: int | None = None
        self._swatch_buttons: dict[str, Gtk.Button] = {}

        self._build_ui()
        self._update_banner()
        self._sync_lighting_controls()
        self._tick_fans()
        self._load_power_plan()

        self._poll_source_id = GLib.timeout_add_seconds(1, self._on_poll_tick)
        self.connect("close-request", self._on_close_request)

    def _build_ui(self) -> None:
        self._toast_overlay = Adw.ToastOverlay()
        self.set_content(self._toast_overlay)

        toolbar_view = Adw.ToolbarView()
        self._toast_overlay.set_child(toolbar_view)

        header = Adw.HeaderBar()
        header.set_title_widget(Adw.WindowTitle(title="Excalibur"))

        menu = Gio.Menu()
        menu.append("Refresh", "win.refresh")
        menu.append("About", "app.about")
        menu.append("Quit", "app.quit")

        menu_btn = Gtk.MenuButton(
            icon_name="open-menu-symbolic",
            tooltip_text="Menu",
            menu_model=menu,
        )
        header.pack_end(menu_btn)
        toolbar_view.add_top_bar(header)

        self._banner = Adw.Banner(button_label="Recheck")
        self._banner.connect("button-clicked", lambda *_: self.refresh_all())
        toolbar_view.add_top_bar(self._banner)

        page = Adw.PreferencesPage()
        page.add(self._build_power_group())
        page.add(self._build_fans_group())
        page.add(self._build_lighting_group())
        toolbar_view.set_content(page)

        refresh_action = Gio.SimpleAction.new("refresh", None)
        refresh_action.connect("activate", lambda *_: self.refresh_all())
        self.add_action(refresh_action)

    def _build_power_group(self) -> Adw.PreferencesGroup:
        group = Adw.PreferencesGroup(title="Power Profile")

        self._plan_toggle_group = Adw.ToggleGroup(homogeneous=True, hexpand=True)
        for plan_id, label in self._state.power_plans:
            toggle = Adw.Toggle(name=str(plan_id), label=label)
            self._plan_toggle_group.add(toggle)
        self._plan_toggle_group.connect("notify::active-name", self._on_plan_toggle_changed)

        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        box.set_margin_top(8)
        box.set_margin_bottom(8)
        box.set_margin_start(10)
        box.set_margin_end(10)
        box.append(self._plan_toggle_group)

        group.add(self._make_custom_row(box))
        return group

    def _build_fans_group(self) -> Adw.PreferencesGroup:
        group = Adw.PreferencesGroup(title="Fans")

        self._cpu_rpm_label = self._make_rpm_label()
        cpu_row = Adw.ActionRow(title="CPU")
        cpu_row.add_suffix(self._cpu_rpm_label)
        group.add(cpu_row)

        self._gpu_rpm_label = self._make_rpm_label()
        gpu_row = Adw.ActionRow(title="GPU")
        gpu_row.add_suffix(self._gpu_rpm_label)
        group.add(gpu_row)

        return group

    def _build_lighting_group(self) -> Adw.PreferencesGroup:
        group = Adw.PreferencesGroup(
            title="Keyboard Lighting",
            description="Brightness applies to left, middle, and right together; corners are independent.",
        )

        # Zone
        self._zone_row = Adw.ComboRow(
            title="Zone",
            model=Gtk.StringList.new([ZONE_LABELS[z] for z in ZONE_OPTIONS]),
        )
        self._zone_row.set_selected(ZONE_OPTIONS.index(self._selected_zone))
        self._zone_row.connect("notify::selected", self._on_zone_changed)
        group.add(self._zone_row)

        # Mode
        self._mode_row = Adw.ComboRow(
            title="Mode",
            model=Gtk.StringList.new([m.capitalize() for m in self._state.modes]),
        )
        group.add(self._mode_row)

        # Color picker + hex readout
        color_row = Adw.ActionRow(title="Color")
        self._hex_label = Gtk.Label(label="#FFFFFF", valign=Gtk.Align.CENTER)
        self._hex_label.add_css_class("hex-label")
        self._hex_label.add_css_class("dim-label")

        dialog = Gtk.ColorDialog(title="Choose Color", with_alpha=False)
        self._color_button = Gtk.ColorDialogButton(
            dialog=dialog,
            valign=Gtk.Align.CENTER,
        )
        self._color_button.set_rgba(hex_to_rgba(self._selected_hex))
        self._color_button.connect("notify::rgba", self._on_color_dialog_changed)

        color_row.add_suffix(self._hex_label)
        color_row.add_suffix(self._color_button)
        group.add(color_row)

        # Compact preset swatches
        swatch_box = Gtk.FlowBox(
            selection_mode=Gtk.SelectionMode.NONE,
            homogeneous=False,
            max_children_per_line=11,
            min_children_per_line=6,
            column_spacing=8,
            row_spacing=8,
        )
        swatch_box.set_margin_top(10)
        swatch_box.set_margin_bottom(10)
        swatch_box.set_margin_start(12)
        swatch_box.set_margin_end(12)
        swatch_box.set_halign(Gtk.Align.CENTER)

        for name, hex_color in COLOR_PRESETS:
            btn = Gtk.Button(tooltip_text=f"{name} (#{hex_color})")
            btn.add_css_class("color-swatch")
            btn.add_css_class(f"swatch-{hex_color.lower()}")
            btn.connect("clicked", self._on_swatch_clicked, hex_color)
            self._swatch_buttons[hex_color] = btn
            swatch_box.append(btn)

        group.add(self._make_custom_row(swatch_box))

        # Brightness slider
        self._brightness_adj = Gtk.Adjustment(
            value=self._state.max_brightness,
            lower=0,
            upper=self._state.max_brightness,
            step_increment=1,
            page_increment=max(1, self._state.max_brightness // 10),
        )
        self._brightness_scale = Gtk.Scale(
            orientation=Gtk.Orientation.HORIZONTAL,
            adjustment=self._brightness_adj,
            draw_value=False,
            hexpand=True,
            valign=Gtk.Align.CENTER,
        )
        self._brightness_scale.set_size_request(140, -1)
        self._brightness_scale.connect("value-changed", self._on_brightness_changed)

        self._brightness_value_label = Gtk.Label(
            xalign=1.0,
            width_chars=4,
            valign=Gtk.Align.CENTER,
        )
        self._brightness_value_label.set_margin_start(8)
        self._brightness_value_label.set_margin_end(4)
        self._brightness_value_label.add_css_class("dim-label")
        self._brightness_value_label.add_css_class("hex-label")

        bright_controls = Gtk.Box(
            orientation=Gtk.Orientation.HORIZONTAL,
            spacing=4,
            valign=Gtk.Align.CENTER,
            hexpand=True,
        )
        bright_controls.append(self._brightness_scale)
        bright_controls.append(self._brightness_value_label)

        bright_row = Adw.ActionRow(title="Brightness")
        bright_row.add_suffix(bright_controls)
        group.add(bright_row)

        # Single Apply button
        apply_btn = Gtk.Button(label="Apply")
        apply_btn.add_css_class("suggested-action")
        apply_btn.add_css_class("pill")
        apply_btn.set_halign(Gtk.Align.END)
        apply_btn.set_margin_top(14)
        apply_btn.set_size_request(120, -1)
        apply_btn.connect("clicked", lambda *_: self._apply_lighting())
        group.add(apply_btn)

        self._update_brightness_label()
        self._update_swatch_selection()
        return group

    @staticmethod
    def _make_rpm_label() -> Gtk.Label:
        lbl = Gtk.Label(label="Stopped", xalign=1.0, valign=Gtk.Align.CENTER)
        lbl.add_css_class("rpm-value")
        lbl.add_css_class("rpm-stopped")
        return lbl

    @staticmethod
    def _make_custom_row(child: Gtk.Widget) -> Gtk.ListBoxRow:
        row = Gtk.ListBoxRow(activatable=False, selectable=False)
        row.set_child(child)
        return row

    # ── Status & Polling ─────────────────────────────────────────────────────

    def _update_banner(self) -> None:
        if not self._state.driver_loaded:
            self._banner.set_title("excalibur-wmi driver is not loaded")
            self._banner.set_revealed(True)
        elif not has_write_access(self._state.hwmon_path):
            self._banner.set_title("Read-only sysfs — check udev rules and wheel/sudo group")
            self._banner.set_revealed(True)
        elif self._state.led_present and not self._state.has_custom_attrs:
            self._banner.set_title(
                "Loaded driver omits color/mode attrs — rebuild & reload module for modes"
            )
            self._banner.set_revealed(True)
        else:
            self._banner.set_revealed(False)

    def _show_toast(self, message: str, timeout: int = 2) -> None:
        self._toast_overlay.add_toast(Adw.Toast(title=message, timeout=timeout))

    def _on_poll_tick(self) -> bool:
        if self._poll_source_id is None:
            return GLib.SOURCE_REMOVE
        self._tick_fans()
        self._load_power_plan()
        return GLib.SOURCE_CONTINUE

    def _on_close_request(self, _window: Gtk.Window) -> bool:
        if self._poll_source_id is not None:
            GLib.source_remove(self._poll_source_id)
            self._poll_source_id = None
        return False

    def _tick_fans(self) -> None:
        hwmon = self._state.hwmon_path
        if not hwmon:
            self._set_fan_label(self._cpu_rpm_label, 0)
            self._set_fan_label(self._gpu_rpm_label, 0)
            return

        for label, node in (
            (self._cpu_rpm_label, "fan1_input"),
            (self._gpu_rpm_label, "fan2_input"),
        ):
            raw = _read(f"{hwmon}/{node}")
            try:
                rpm = int(raw) if raw else 0
            except ValueError:
                rpm = 0
            self._set_fan_label(label, rpm)

    @staticmethod
    def _set_fan_label(label: Gtk.Label, rpm: int) -> None:
        for cls in ("rpm-stopped", "rpm-low", "rpm-mid", "rpm-high"):
            label.remove_css_class(cls)

        if rpm <= 0:
            label.set_label("Stopped")
            label.add_css_class("rpm-stopped")
        elif rpm < 2000:
            label.set_label(f"{rpm:,} RPM")
            label.add_css_class("rpm-low")
        elif rpm < 4000:
            label.set_label(f"{rpm:,} RPM")
            label.add_css_class("rpm-mid")
        else:
            label.set_label(f"{rpm:,} RPM")
            label.add_css_class("rpm-high")

    def _load_power_plan(self) -> None:
        hwmon = self._state.hwmon_path
        if not hwmon:
            return
        raw = _read(f"{hwmon}/pwm1")
        if raw is None:
            return
        try:
            plan = int(raw)
        except ValueError:
            return
        if plan != self._state.power_plan:
            self._state.power_plan = plan
            self._sync_plan_ui(plan)

    def _sync_plan_ui(self, plan: int) -> None:
        self._syncing_plan = True
        try:
            self._plan_toggle_group.set_active_name(str(plan))
        finally:
            self._syncing_plan = False

    def refresh_all(self) -> None:
        self._state.refresh_driver_info()
        self._update_banner()
        self._sync_lighting_controls()
        self._tick_fans()
        self._load_power_plan()

    # ── Handlers ─────────────────────────────────────────────────────────────

    def _on_plan_toggle_changed(self, group: Adw.ToggleGroup, _param: object) -> None:
        if self._syncing_plan:
            return
        active = group.get_active_name()
        if active is None:
            return
        try:
            plan_id = int(active)
        except ValueError:
            return

        hwmon = self._state.hwmon_path
        if not hwmon:
            self._update_banner()
            self._show_toast("Driver not loaded")
            return

        ok, err = _write(f"{hwmon}/pwm1", str(plan_id))
        if not ok:
            self._update_banner()
            self._show_toast(err, timeout=4)
            if self._state.power_plan is not None:
                self._sync_plan_ui(self._state.power_plan)
            return

        self._state.power_plan = plan_id

    def _on_zone_changed(self, row: Adw.ComboRow, _param: object) -> None:
        idx = row.get_selected()
        if 0 <= idx < len(ZONE_OPTIONS):
            self._selected_zone = ZONE_OPTIONS[idx]
            self._sync_lighting_controls()

    def _sync_lighting_controls(self) -> None:
        ref_zone = "left" if self._selected_zone == "all" else self._selected_zone
        zstate = self._state.zones.get(ref_zone)
        if not zstate:
            return

        self._syncing_lighting = True
        try:
            self._mode_row.set_sensitive(self._state.has_custom_attrs)
            if zstate.mode in self._state.modes:
                self._mode_row.set_selected(self._state.modes.index(zstate.mode))
            self._selected_hex = zstate.color
            self._color_button.set_rgba(hex_to_rgba(zstate.color))
            self._hex_label.set_label(f"#{zstate.color}")
            self._brightness_adj.set_value(zstate.brightness)
            self._update_brightness_label()
            self._update_swatch_selection()
        finally:
            self._syncing_lighting = False

    def _on_color_dialog_changed(
        self, button: Gtk.ColorDialogButton, _param: object
    ) -> None:
        if self._syncing_lighting:
            return
        self._selected_hex = rgba_to_hex(button.get_rgba())
        self._hex_label.set_label(f"#{self._selected_hex}")
        self._update_swatch_selection()

    def _on_swatch_clicked(self, _button: Gtk.Button, hex_color: str) -> None:
        self._selected_hex = hex_color.upper()
        self._syncing_lighting = True
        try:
            self._color_button.set_rgba(hex_to_rgba(self._selected_hex))
            self._hex_label.set_label(f"#{self._selected_hex}")
        finally:
            self._syncing_lighting = False
        self._update_swatch_selection()

    def _update_swatch_selection(self) -> None:
        current = self._selected_hex.upper()
        for hex_color, btn in self._swatch_buttons.items():
            if hex_color == current:
                btn.add_css_class("selected-swatch")
            else:
                btn.remove_css_class("selected-swatch")

    def _on_brightness_changed(self, _scale: Gtk.Scale) -> None:
        self._update_brightness_label()

    def _update_brightness_label(self) -> None:
        val = int(round(self._brightness_adj.get_value()))
        if self._state.max_brightness > 2:
            pct = round((val / self._state.max_brightness) * 100)
            self._brightness_value_label.set_label(f"{pct}%")
        else:
            self._brightness_value_label.set_label(f"{val}/{self._state.max_brightness}")

    def _apply_lighting(self) -> None:
        if not self._state.led_present:
            self._update_banner()
            self._show_toast("LED nodes not found")
            return

        zone = self._selected_zone
        mode_idx = self._mode_row.get_selected()
        mode = (
            self._state.modes[mode_idx]
            if 0 <= mode_idx < len(self._state.modes)
            else "static"
        )
        color = self._selected_hex.upper()
        brightness = int(round(self._brightness_adj.get_value()))

        targets = list(ZONE_NAMES) if zone == "all" else [zone]

        for z in targets:
            color_file = led_path(z, "color")
            multi_file = led_path(z, "multi_intensity")
            mode_file = led_path(z, "mode")

            if os.path.exists(color_file):
                ok, err = _write(color_file, color)
                if not ok:
                    self._update_banner()
                    self._show_toast(err, timeout=4)
                    return
            elif os.path.exists(multi_file):
                r = int(color[0:2], 16)
                g = int(color[2:4], 16)
                b = int(color[4:6], 16)
                ok, err = _write(multi_file, f"{r} {g} {b}")
                if not ok:
                    self._update_banner()
                    self._show_toast(err, timeout=4)
                    return

            if os.path.exists(mode_file):
                ok, err = _write(mode_file, mode)
                if not ok:
                    self._update_banner()
                    self._show_toast(err, timeout=4)
                    return
                self._state.zones[z].mode = mode

            self._state.zones[z].color = color

        bright_target = "left" if zone == "all" else zone
        ok, err = _write(led_path(bright_target, "brightness"), str(brightness))
        if not ok:
            self._update_banner()
            self._show_toast(err, timeout=4)
            return

        if zone == "all":
            ok, err = _write(led_path("corners", "brightness"), str(brightness))
            if not ok:
                self._update_banner()
                self._show_toast(err, timeout=4)
                return
            for z in ZONE_NAMES:
                self._state.zones[z].brightness = brightness
        elif zone == "corners":
            self._state.zones["corners"].brightness = brightness
        else:
            for z in ("left", "middle", "right"):
                self._state.zones[z].brightness = brightness

        self._show_toast(f"Applied to {ZONE_LABELS[zone]}")


# ─────────────────────────────────────────────────────────────────────────────
# Application
# ─────────────────────────────────────────────────────────────────────────────

class ExcaliburApplication(Adw.Application):
    def __init__(self) -> None:
        super().__init__(application_id=APP_ID, flags=Gio.ApplicationFlags.DEFAULT_FLAGS)
        self._window: ExcaliburWindow | None = None

        quit_action = Gio.SimpleAction.new("quit", None)
        quit_action.connect("activate", lambda *_: self.quit())
        self.add_action(quit_action)

        about_action = Gio.SimpleAction.new("about", None)
        about_action.connect("activate", self._on_about)
        self.add_action(about_action)

        self.set_accels_for_action("app.quit", ["<Primary>q"])
        self.set_accels_for_action("win.refresh", ["<Primary>r", "F5"])

    def do_startup(self) -> None:
        Adw.Application.do_startup(self)
        provider = Gtk.CssProvider()
        provider.load_from_string(CUSTOM_CSS)
        display = Gdk.Display.get_default()
        if display is not None:
            if LOCAL_ICON_DIR.is_dir():
                Gtk.IconTheme.get_for_display(display).add_search_path(
                    str(LOCAL_ICON_DIR)
                )
            Gtk.StyleContext.add_provider_for_display(
                display, provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION
            )
        Gtk.Window.set_default_icon_name(APP_ICON)

    def do_activate(self) -> None:
        if self._window is None:
            self._window = ExcaliburWindow(self)
        self._window.present()

    def _on_about(self, _action: Gio.SimpleAction, _param: object) -> None:
        hwmon = find_hwmon_path() or "Not found"
        dialog = Adw.AboutDialog(
            application_name="Excalibur",
            application_icon=APP_ICON,
            developer_name="Kayra Sari",
            version=APP_VERSION,
            license_type=Gtk.License.GPL_2_0,
            website="https://github.com/thekayrasari/excalibur",
            issue_url="https://github.com/thekayrasari/excalibur/issues",
            comments="Power profiles, fan monitoring, and RGB lighting for Excalibur laptops.",
            debug_info=f"hwmon: {hwmon}\nleds: {LED_BASE}/excalibur::kbd_backlight-*",
        )
        dialog.present(self._window)


def main(argv: list[str] | None = None) -> int:
    app = ExcaliburApplication()
    return app.run(argv if argv is not None else sys.argv)


if __name__ == "__main__":
    raise SystemExit(main())
