// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * excalibur-wmi.c — WMI driver for Excalibur gaming laptops
 *
 * Provides per-zone RGB keyboard control, fan speed monitoring, and power
 * plan management via the ACPI/WMI interface.
 *
 * Based on the casper-wmi patch by Mustafa Ekşi:
 * https://lore.kernel.org/all/20240806205001.191551-1-mustafa.eskieksi@gmail.com/
 *
 * Copyright (C) 2024 Mustafa Ekşi <mustafa.eskieksi@gmail.com>
 * Copyright (C) 2024 Kayra Sari <thekayrasari@gmail.com>
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/acpi.h>
#include <linux/bitfield.h>
#include <linux/byteorder/generic.h>
#include <linux/dmi.h>
#include <linux/device.h>
#include <linux/hwmon.h>
#include <linux/led-class-multicolor.h>
#include <linux/leds.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_profile.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/version.h>
#include <linux/wmi.h>

MODULE_AUTHOR("Kayra Sari <thekayrasari@gmail.com>");
MODULE_DESCRIPTION("Excalibur Laptop WMI driver");
MODULE_LICENSE("GPL v2");

#define EXCALIBUR_WMI_GUID		"644C5791-B7B0-4123-A90B-E93876E0DAAD"

/* WMI command codes */
#define EXCALIBUR_READ			0xfa00
#define EXCALIBUR_WRITE			0xfb00
#define EXCALIBUR_GET_HARDWAREINFO	0x0200
#define EXCALIBUR_GET_BIOSINFO		0x0201
#define EXCALIBUR_SET_LED		0x0100
#define EXCALIBUR_POWERPLAN		0x0300

#define EXCALIBUR_NEW_POWERPLAN_MIN_BIOS 262

/* ================================================================
 * Keyboard RGB lighting — hardware protocol
 *
 * excalibur_set() takes (zone_id, data_word). The 32-bit data word
 * packs all LED attributes into four nibble/byte fields:
 *
 *   Bits [31:28]  mode      — animation mode  (nibble 0–7, see enum)
 *   Bits [27:24]  alpha     — brightness level 0–2
 *   Bits [23:16]  red       — 0–255
 *   Bits [15: 8]  green     — 0–255
 *   Bits [ 7: 0]  blue      — 0–255
 *
 * Zone IDs (zone_id arg to excalibur_set):
 *   0x05  left keyboard zone  (firmware labels reversed vs. physical layout)
 *   0x04  middle keyboard zone
 *   0x03  right keyboard zone (firmware labels reversed vs. physical layout)
 *   0x06  all keyboard zones simultaneously (firmware broadcast)
 *   0x07  corner LEDs (independent brightness from keyboard zones)
 *
 * Animation modes (mode nibble values) — confirmed on G870 hardware:
 *   0x0  off        — LEDs off entirely
 *   0x1  static     — solid color, no animation
 *   0x2  blink      — on/off flashing
 *   0x3  fade       — smooth breathing (fade out then fade in)
 *   0x4  heartbeat  — double-pulse pattern
 *   0x5  wave       — color sweeps left to right (jumpy, not smooth)
 *   0x6  random     — random color per zone every ~1 second
 *   0x7  rainbow    — smooth rainbow cycle across all zones
 *   0x8+ overflow back into rainbow; 0x7 is the real ceiling
 *
 * Firmware notes:
 *   - Setting brightness on any keyboard zone propagates to all three.
 *   - Corner LED brightness is fully independent.
 *   - Firmware has no read-back for LED state; driver must cache it.
 * ================================================================ */

/* LED data word bit-fields */
#define EXCALIBUR_LED_MODE		GENMASK(31, 28)
#define EXCALIBUR_LED_ALPHA		GENMASK(27, 24)
#define EXCALIBUR_LED_RED		GENMASK(23, 16)
#define EXCALIBUR_LED_GREEN		GENMASK(15, 8)
#define EXCALIBUR_LED_BLUE		GENMASK(7, 0)

/* Zone identifiers */
#define EXCALIBUR_ZONE_LEFT		0x05
#define EXCALIBUR_ZONE_MIDDLE		0x04
#define EXCALIBUR_ZONE_RIGHT		0x03
#define EXCALIBUR_ZONE_ALL_KBD		0x06
#define EXCALIBUR_ZONE_CORNERS		0x07

#define EXCALIBUR_KBD_ZONE_COUNT	3  /* left, middle, right */
#define EXCALIBUR_ZONE_COUNT		4  /* keyboard zones + corners */
#define EXCALIBUR_KBD_MAX_BRIGHTNESS	255

/* Hardware brightness nibble values (bits [27:24]) */
#define EXCALIBUR_HW_ALPHA_OFF		0
#define EXCALIBUR_HW_ALPHA_LOW		1
#define EXCALIBUR_HW_ALPHA_HIGH		2
#define EXCALIBUR_HW_ALPHA_LOW_MAX	(EXCALIBUR_KBD_MAX_BRIGHTNESS / 2)

/* Legacy power plan values (10th-gen Intel and older) */
enum excalibur_old_power_plan {
	EXCALIBUR_OLD_PLAN_HIGH_POWER	= 1,
	EXCALIBUR_OLD_PLAN_GAMING	= 2,
	EXCALIBUR_OLD_PLAN_TEXT_MODE	= 3,
	EXCALIBUR_OLD_PLAN_LOW_POWER	= 4,
};

/* New power plan values (11th-gen Intel and newer, BIOS >= 262) */
enum excalibur_new_power_plan {
	EXCALIBUR_NEW_PLAN_HIGH_PERF	= 0,
	EXCALIBUR_NEW_PLAN_GAMING	= 1,
	EXCALIBUR_NEW_PLAN_OFFICE	= 2,
};

/*
 * Animation mode nibble values — confirmed by hardware brute-force on G870.
 * 0x0 turns LEDs off entirely.
 * Values 0x8–0xf overflow back into rainbow; 0x7 is the real ceiling.
 */
enum excalibur_led_mode {
	EXCALIBUR_MODE_OFF		= 0,
	EXCALIBUR_MODE_STATIC		= 1,
	EXCALIBUR_MODE_BLINK		= 2,
	EXCALIBUR_MODE_FADE		= 3,
	EXCALIBUR_MODE_HEARTBEAT	= 4,
	EXCALIBUR_MODE_WAVE		= 5, /* jumpy left-to-right color sweep */
	EXCALIBUR_MODE_RANDOM		= 6,
	EXCALIBUR_MODE_RAINBOW		= 7,
};

static const char * const excalibur_mode_names[] = {
	[EXCALIBUR_MODE_OFF]		= "off",
	[EXCALIBUR_MODE_STATIC]		= "static",
	[EXCALIBUR_MODE_BLINK]		= "blink",
	[EXCALIBUR_MODE_FADE]		= "fade",
	[EXCALIBUR_MODE_HEARTBEAT]	= "heartbeat",
	[EXCALIBUR_MODE_WAVE]		= "wave",
	[EXCALIBUR_MODE_RANDOM]		= "random",
	[EXCALIBUR_MODE_RAINBOW]	= "rainbow",
};

/* ================================================================
 * Data structures
 * ================================================================ */

/*
 * struct excalibur_wmi_args - WMI block I/O layout
 *
 * u16 a0, a1 sit at bytes 0–3 (no padding: 2+2 = 4, naturally aligned
 * for the following u32 a2 at offset 4).  __packed is not needed, but
 * the struct size must stay exactly sizeof(struct excalibur_wmi_args)
 * to satisfy wmidev_block_set()'s acpi_buffer length check.
 */
struct excalibur_wmi_args {
	u16 a0, a1;
	u32 a2, a3, a4, a5, a6, rev0, rev1;
};

/**
 * struct excalibur_zone - per-zone LED state cache
 * @mc_cdev: multicolor LED class device (brightness, multi_index, multi_intensity)
 * @subleds: RGB sub-LED descriptors (0=red, 1=green, 2=blue, 0–255 each)
 * @zone_id: hardware zone identifier (EXCALIBUR_ZONE_*)
 * @mode:    cached animation mode (excalibur_led_mode nibble 0–7)
 *
 * The mc_cdev.led_cdev.brightness field (0–255) caches the current brightness.
 * All fields are protected by excalibur_wmi_data.lock.
 */
struct excalibur_zone {
	struct led_classdev_mc	mc_cdev;
	struct mc_subled	subleds[3];
	u8			zone_id;
	u8			mode;
};

/**
 * struct excalibur_wmi_data - driver state container
 * @wdev:                WMI device handle
 * @has_raw_fanspeed:    false on older models that need byte-swap
 * @has_new_power_plans: true on 11th-gen+ models (EC modes 0..2),
 *                       false on older models (EC modes 1..4)
 * @lock:                mutex protecting all zone state + HW access
 * @zones:               0=left 1=middle 2=right 3=corners
 * @ppdev:               platform_profile class device (kernel >= 6.14)
 */
struct excalibur_wmi_data {
	struct wmi_device	*wdev;
	bool			 has_raw_fanspeed;
	bool			 has_new_power_plans;
	struct mutex		 lock;
	struct excalibur_zone	 zones[EXCALIBUR_ZONE_COUNT];
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 14, 0)
	struct device		*ppdev;
#else
	struct platform_profile_handler pprof;
#endif
};

static const u8 excalibur_zone_ids[EXCALIBUR_ZONE_COUNT] = {
	EXCALIBUR_ZONE_LEFT,
	EXCALIBUR_ZONE_MIDDLE,
	EXCALIBUR_ZONE_RIGHT,
	EXCALIBUR_ZONE_CORNERS,
};

static const char * const excalibur_zone_names[EXCALIBUR_ZONE_COUNT] = {
	"excalibur::kbd_backlight-left",
	"excalibur::kbd_backlight-middle",
	"excalibur::kbd_backlight-right",
	"excalibur::kbd_backlight-corners",
};

/* ================================================================
 * Per-model quirks
 *
 * Passed via wmi_device_id.context (and mirrored in the DMI table's
 * driver_data) so each field is determined at probe() time from the
 * matched entry — no mutable file-scope globals, no TOCTOU window,
 * and safe for .no_singleton.
 *
 * has_raw_fanspeed:    true  → firmware reports RPM as-is (newer gen)
 *                      false → firmware reports RPM big-endian (older gen,
 *                              10th-gen Intel CPUs); probe swaps with swab16()
 * has_new_power_plans: true  → 11th-gen+ EC power plans (0=High Perf,
 *                              1=Gaming, 2=Office)
 *                      false → legacy EC power plans (1=High Power,
 *                              2=Gaming, 3=Text Mode, 4=Low Power)
 * ================================================================ */

struct excalibur_quirk {
	bool has_raw_fanspeed;
	bool has_new_power_plans;
};

/* Quirk instances — referenced by both DMI and WMI id tables */
static const struct excalibur_quirk excalibur_quirk_old_gen = {
	.has_raw_fanspeed    = false,
	.has_new_power_plans = false,
};

static const struct excalibur_quirk excalibur_quirk_new_gen = {
	.has_raw_fanspeed    = true,
	.has_new_power_plans = true,
};

/* ================================================================
 * DMI matching
 * ================================================================ */

static int dmi_matched(const struct dmi_system_id *dmi)
{
	pr_info("identified model '%s'\n", dmi->ident);
	return 1;
}

static const struct dmi_system_id excalibur_dmi_list[] = {
	{
		.callback    = dmi_matched,
		.ident       = "EXCALIBUR G650",
		.matches     = {
			DMI_MATCH(DMI_SYS_VENDOR,   "CASPER BILGISAYAR SISTEMLERI"),
			DMI_MATCH(DMI_PRODUCT_NAME, "EXCALIBUR G650"),
		},
		.driver_data = (void *)&excalibur_quirk_old_gen,
	},
	{
		.callback    = dmi_matched,
		.ident       = "EXCALIBUR G750",
		.matches     = {
			DMI_MATCH(DMI_SYS_VENDOR,   "CASPER BILGISAYAR SISTEMLERI"),
			DMI_MATCH(DMI_PRODUCT_NAME, "EXCALIBUR G750"),
		},
		.driver_data = (void *)&excalibur_quirk_old_gen,
	},
	{
		.callback    = dmi_matched,
		.ident       = "EXCALIBUR G670",
		.matches     = {
			DMI_MATCH(DMI_SYS_VENDOR,   "CASPER BILGISAYAR SISTEMLERI"),
			DMI_MATCH(DMI_PRODUCT_NAME, "EXCALIBUR G670"),
		},
		.driver_data = (void *)&excalibur_quirk_old_gen,
	},
	{
		.callback    = dmi_matched,
		.ident       = "EXCALIBUR G900",
		.matches     = {
			DMI_MATCH(DMI_SYS_VENDOR,   "CASPER BILGISAYAR SISTEMLERI"),
			DMI_MATCH(DMI_PRODUCT_NAME, "EXCALIBUR G900"),
			DMI_MATCH(DMI_BIOS_VERSION, "CP131"),
		},
		.driver_data = (void *)&excalibur_quirk_old_gen,
	},
	{
		.callback    = dmi_matched,
		.ident       = "EXCALIBUR G870",
		.matches     = {
			DMI_MATCH(DMI_SYS_VENDOR,   "CASPER BILGISAYAR SISTEMLERI"),
			DMI_MATCH(DMI_PRODUCT_NAME, "EXCALIBUR G870"),
			DMI_MATCH(DMI_BIOS_VERSION, "CQ141"),
		},
		.driver_data = (void *)&excalibur_quirk_new_gen,
	},
	{
		.callback    = dmi_matched,
		.ident       = "EXCALIBUR G770",
		.matches     = {
			DMI_MATCH(DMI_SYS_VENDOR,   "CASPER BILGISAYAR SISTEMLERI"),
			DMI_MATCH(DMI_PRODUCT_NAME, "EXCALIBUR G770"),
			DMI_MATCH(DMI_BIOS_VERSION, "CP221"),
		},
		.driver_data = (void *)&excalibur_quirk_new_gen,
	},
	{
		.callback    = dmi_matched,
		.ident       = "EXCALIBUR G911",
		.matches     = {
			DMI_MATCH(DMI_SYS_VENDOR,   "CASPER BILGISAYAR SISTEMLERI"),
			DMI_MATCH(DMI_PRODUCT_NAME, "EXCALIBUR G911"),
			DMI_MATCH(DMI_BIOS_VERSION, "CP132"),
		},
		.driver_data = (void *)&excalibur_quirk_new_gen,
	},
	{ }
};

/* ================================================================
 * WMI low-level helpers
 * ================================================================ */

static int excalibur_set(struct excalibur_wmi_data *drv, u16 cmd,
			 u8 zone_id, u32 data)
{
	struct excalibur_wmi_args args = {
		.a0 = EXCALIBUR_WRITE,
		.a1 = cmd,
		.a2 = zone_id,
		.a3 = data,
	};
	struct acpi_buffer input = { sizeof(args), &args };

	if (ACPI_FAILURE(wmidev_block_set(drv->wdev, 0, &input)))
		return -EIO;
	return 0;
}

static int excalibur_query(struct excalibur_wmi_data *drv, u16 cmd,
			   struct excalibur_wmi_args *out)
{
	struct excalibur_wmi_args args = {
		.a0 = EXCALIBUR_READ,
		.a1 = cmd,
	};
	struct acpi_buffer input = { sizeof(args), &args };
	union acpi_object *obj;

	if (ACPI_FAILURE(wmidev_block_set(drv->wdev, 0, &input)))
		return -EIO;

	obj = wmidev_block_query(drv->wdev, 0);
	if (!obj)
		return -EIO;

	if (obj->type != ACPI_TYPE_BUFFER ||
	    obj->buffer.length < sizeof(*out) ||
	    !obj->buffer.pointer) {
		kfree(obj);
		return -EIO;
	}

	memcpy(out, obj->buffer.pointer, sizeof(*out));
	kfree(obj);
	return 0;
}

/* ================================================================
 * Keyboard LED — core commit
 *
 * Assembles the 32-bit data word from a zone's full cached state
 * (mode + brightness + RGB) and sends it to hardware.
 * Must be called with drv->lock held.
 * ================================================================ */

static int excalibur_commit_zone(struct excalibur_wmi_data *drv,
				 struct excalibur_zone *zone)
{
	unsigned int brightness = zone->mc_cdev.led_cdev.brightness;
	u8 alpha, r, g, b;
	u32 data;

	if (brightness == 0 || zone->mode == EXCALIBUR_MODE_OFF) {
		alpha = EXCALIBUR_HW_ALPHA_OFF;
		r = 0;
		g = 0;
		b = 0;
	} else if (zone->mode == EXCALIBUR_MODE_RANDOM ||
		   zone->mode == EXCALIBUR_MODE_RAINBOW) {
		/*
		 * Firmware ignores RGB in random/rainbow modes and only
		 * respects the 2-step hardware alpha nibble.
		 */
		alpha = brightness <= EXCALIBUR_HW_ALPHA_LOW_MAX ?
			EXCALIBUR_HW_ALPHA_LOW : EXCALIBUR_HW_ALPHA_HIGH;
		r = zone->subleds[0].intensity;
		g = zone->subleds[1].intensity;
		b = zone->subleds[2].intensity;
	} else {
		/*
		 * Split-range hybrid dimming:
		 *   1..127   -> hardware alpha=1 (Low), RGB scaled across 1..255
		 *   128..255 -> hardware alpha=2 (High), RGB scaled across 128..255
		 */
		unsigned int scaled;

		if (brightness <= EXCALIBUR_HW_ALPHA_LOW_MAX) {
			alpha = EXCALIBUR_HW_ALPHA_LOW;
			scaled = DIV_ROUND_CLOSEST(brightness * EXCALIBUR_KBD_MAX_BRIGHTNESS,
						   EXCALIBUR_HW_ALPHA_LOW_MAX);
		} else {
			alpha = EXCALIBUR_HW_ALPHA_HIGH;
			scaled = brightness;
		}
		led_mc_calc_color_components(&zone->mc_cdev, scaled);
		r = zone->subleds[0].brightness;
		g = zone->subleds[1].brightness;
		b = zone->subleds[2].brightness;
	}

	data = FIELD_PREP(EXCALIBUR_LED_MODE,  zone->mode) |
	       FIELD_PREP(EXCALIBUR_LED_ALPHA, alpha)      |
	       FIELD_PREP(EXCALIBUR_LED_RED,   r)          |
	       FIELD_PREP(EXCALIBUR_LED_GREEN, g)          |
	       FIELD_PREP(EXCALIBUR_LED_BLUE,  b);

	return excalibur_set(drv, EXCALIBUR_SET_LED, zone->zone_id, data);
}

/* ================================================================
 * LED class device helpers
 * ================================================================ */

static struct excalibur_wmi_data *lcdev_to_drv(struct led_classdev *cdev)
{
	/* The LED core sets dev->parent to the device we registered under. */
	return dev_get_drvdata(cdev->dev->parent);
}

static struct excalibur_zone *lcdev_to_zone(struct led_classdev *cdev)
{
	return container_of(lcdev_to_mccdev(cdev), struct excalibur_zone, mc_cdev);
}

/* ================================================================
 * LED brightness callbacks
 *
 * Keyboard zones: hardware propagates brightness to all three zones
 * whenever any one zone is written. Commit each keyboard zone with the
 * new brightness so per-zone colors and modes are preserved.
 *
 * Corners: independent, always commit just the corners zone.
 * ================================================================ */

static void excalibur_kbd_brightness_set(struct led_classdev *cdev,
					 enum led_brightness brightness)
{
	struct excalibur_wmi_data *drv = lcdev_to_drv(cdev);
	int i;

	mutex_lock(&drv->lock);

	/*
	 * Sync brightness cache for all keyboard zones and commit each zone
	 * individually so per-zone colors and modes are preserved.
	 */
	for (i = 0; i < EXCALIBUR_KBD_ZONE_COUNT; i++) {
		drv->zones[i].mc_cdev.led_cdev.brightness = brightness;
		excalibur_commit_zone(drv, &drv->zones[i]);
	}

	mutex_unlock(&drv->lock);
}

static enum led_brightness excalibur_kbd_brightness_get(struct led_classdev *cdev)
{
	/* Firmware has no read-back; return cached value. */
	return lcdev_to_zone(cdev)->mc_cdev.led_cdev.brightness;
}

static void excalibur_corner_brightness_set(struct led_classdev *cdev,
					    enum led_brightness brightness)
{
	struct excalibur_wmi_data *drv = lcdev_to_drv(cdev);
	struct excalibur_zone *zone = lcdev_to_zone(cdev);

	mutex_lock(&drv->lock);
	zone->mc_cdev.led_cdev.brightness = brightness;
	excalibur_commit_zone(drv, zone);
	mutex_unlock(&drv->lock);
}

static enum led_brightness excalibur_corner_brightness_get(struct led_classdev *cdev)
{
	return lcdev_to_zone(cdev)->mc_cdev.led_cdev.brightness;
}

/* ================================================================
 * Per-zone sysfs attributes: color, mode, available_modes
 *
 * These appear under each zone's LED device directory:
 *   /sys/class/leds/excalibur::kbd_backlight-{left|middle|right|corners}/
 *
 * color (write-only):
 *   Accepts a 6-digit RRGGBB hex string.
 *   Example: echo FF0080 > color
 *
 * mode (read-write):
 *   Accepts an animation mode name string.
 *   Example: echo fade > mode
 *   Reading returns the current mode name.
 *
 * available_modes (read-only):
 *   Lists all valid mode names separated by spaces.
 * ================================================================ */

static ssize_t color_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct excalibur_wmi_data *drv = lcdev_to_drv(cdev);
	struct excalibur_zone *zone = lcdev_to_zone(cdev);
	unsigned int rgb;
	int ret;

	ret = kstrtouint(skip_spaces(buf), 16, &rgb);
	if (ret)
		return ret;
	if (rgb > 0xFFFFFF)
		return -ERANGE;

	mutex_lock(&drv->lock);
	zone->subleds[0].intensity = (rgb >> 16) & 0xFF;
	zone->subleds[1].intensity = (rgb >>  8) & 0xFF;
	zone->subleds[2].intensity =  rgb        & 0xFF;
	ret = excalibur_commit_zone(drv, zone);
	mutex_unlock(&drv->lock);

	return ret ? ret : count;
}

static DEVICE_ATTR_WO(color);

static ssize_t mode_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct excalibur_zone *zone = lcdev_to_zone(cdev);

	if (zone->mode > EXCALIBUR_MODE_RAINBOW)
		return sysfs_emit(buf, "unknown\n");

	return sysfs_emit(buf, "%s\n", excalibur_mode_names[zone->mode]);
}

static ssize_t mode_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct excalibur_wmi_data *drv = lcdev_to_drv(cdev);
	struct excalibur_zone *zone = lcdev_to_zone(cdev);
	char name[16];
	int i, ret;

	strscpy(name, skip_spaces(buf), sizeof(name));
	name[strcspn(name, " \n\t")] = '\0';

	for (i = EXCALIBUR_MODE_OFF; i <= EXCALIBUR_MODE_RAINBOW; i++) {
		if (strcmp(name, excalibur_mode_names[i]) != 0)
			continue;
		mutex_lock(&drv->lock);
		zone->mode = i;
		ret = excalibur_commit_zone(drv, zone);
		mutex_unlock(&drv->lock);
		return ret ? ret : count;
	}

	return -EINVAL;
}

static DEVICE_ATTR_RW(mode);

static ssize_t available_modes_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	int i, len = 0;

	for (i = EXCALIBUR_MODE_OFF; i <= EXCALIBUR_MODE_RAINBOW; i++)
		len += sysfs_emit_at(buf, len, "%s%s",
				     excalibur_mode_names[i],
				     i < EXCALIBUR_MODE_RAINBOW ? " " : "\n");
	return len;
}

static DEVICE_ATTR_RO(available_modes);

/*
 * raw (debug, write-only):
 *
 *   Sends a full 32-bit hex data word straight to this zone's hardware
 *   register, bypassing all field parsing. Use this to probe unknown
 *   mode/layout values on new hardware.
 *
 *   Format: 8 hex digits, e.g. "12FF0000"
 *     [31:28] mode nibble
 *     [27:24] brightness nibble
 *     [23:16] red
 *     [15: 8] green
 *     [ 7: 0] blue
 *
 *   Example — probe mode nibble 0x7 with full brightness and red:
 *     echo 72FF0000 | sudo tee .../raw
 */
static ssize_t raw_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct excalibur_wmi_data *drv = lcdev_to_drv(cdev);
	struct excalibur_zone *zone = lcdev_to_zone(cdev);
	u32 data;
	int ret;

	ret = kstrtou32(skip_spaces(buf), 16, &data);
	if (ret)
		return ret;

	mutex_lock(&drv->lock);
	ret = excalibur_set(drv, EXCALIBUR_SET_LED, zone->zone_id, data);
	mutex_unlock(&drv->lock);

	dev_dbg(dev, "raw: zone=0x%02x data=0x%08x ret=%d\n",
		 zone->zone_id, data, ret);

	return ret ? ret : count;
}

static DEVICE_ATTR_WO(raw);

static struct attribute *excalibur_zone_attrs[] = {
	&dev_attr_color.attr,
	&dev_attr_mode.attr,
	&dev_attr_available_modes.attr,
	&dev_attr_raw.attr,
	NULL,
};

static const struct attribute_group excalibur_zone_group = {
	.attrs = excalibur_zone_attrs,
};

/* ================================================================
 * Power plan helpers & platform_profile (power-profiles-daemon)
 *
 * Legacy models (10th-gen Intel and older, has_new_power_plans=false):
 *   1 = High Power  <-> performance
 *   2 = Gaming      <-> balanced-performance
 *   3 = Text Mode   <-> balanced
 *   4 = Low Power   <-> low-power
 *
 * Newer models (11th-gen Intel and newer, has_new_power_plans=true):
 *   0 = High Perf   <-> performance
 *   1 = Gaming      <-> balanced
 *   2 = Office      <-> low-power
 * ================================================================ */

static bool excalibur_power_plan_valid(const struct excalibur_wmi_data *drv,
				       long val)
{
	if (drv->has_new_power_plans)
		return val >= EXCALIBUR_NEW_PLAN_HIGH_PERF &&
		       val <= EXCALIBUR_NEW_PLAN_OFFICE;

	return val >= EXCALIBUR_OLD_PLAN_HIGH_POWER &&
	       val <= EXCALIBUR_OLD_PLAN_LOW_POWER;
}

static int excalibur_get_power_plan(struct excalibur_wmi_data *drv, u32 *plan)
{
	struct excalibur_wmi_args out = { 0 };
	int ret;

	mutex_lock(&drv->lock);
	ret = excalibur_query(drv, EXCALIBUR_POWERPLAN, &out);
	mutex_unlock(&drv->lock);
	if (ret)
		return ret;

	*plan = out.a2;
	return 0;
}

static int excalibur_set_power_plan(struct excalibur_wmi_data *drv, u32 plan)
{
	int ret;

	if (!excalibur_power_plan_valid(drv, plan))
		return -EINVAL;

	mutex_lock(&drv->lock);
	ret = excalibur_set(drv, EXCALIBUR_POWERPLAN, (u8)plan, 0);
	mutex_unlock(&drv->lock);

	return ret;
}

static int excalibur_platform_profile_get_common(struct excalibur_wmi_data *drv,
						 enum platform_profile_option *profile)
{
	u32 plan;
	int ret;

	ret = excalibur_get_power_plan(drv, &plan);
	if (ret)
		return ret;

	if (drv->has_new_power_plans) {
		switch (plan) {
		case EXCALIBUR_NEW_PLAN_HIGH_PERF:
			*profile = PLATFORM_PROFILE_PERFORMANCE;
			break;
		case EXCALIBUR_NEW_PLAN_GAMING:
			*profile = PLATFORM_PROFILE_BALANCED;
			break;
		case EXCALIBUR_NEW_PLAN_OFFICE:
			*profile = PLATFORM_PROFILE_LOW_POWER;
			break;
		default:
			return -EINVAL;
		}
	} else {
		switch (plan) {
		case EXCALIBUR_OLD_PLAN_HIGH_POWER:
			*profile = PLATFORM_PROFILE_PERFORMANCE;
			break;
		case EXCALIBUR_OLD_PLAN_GAMING:
			*profile = PLATFORM_PROFILE_BALANCED_PERFORMANCE;
			break;
		case EXCALIBUR_OLD_PLAN_TEXT_MODE:
			*profile = PLATFORM_PROFILE_BALANCED;
			break;
		case EXCALIBUR_OLD_PLAN_LOW_POWER:
			*profile = PLATFORM_PROFILE_LOW_POWER;
			break;
		default:
			return -EINVAL;
		}
	}

	return 0;
}

static int excalibur_platform_profile_set_common(struct excalibur_wmi_data *drv,
						 enum platform_profile_option profile)
{
	u32 plan;

	if (drv->has_new_power_plans) {
		switch (profile) {
		case PLATFORM_PROFILE_PERFORMANCE:
			plan = EXCALIBUR_NEW_PLAN_HIGH_PERF;
			break;
		case PLATFORM_PROFILE_BALANCED:
			plan = EXCALIBUR_NEW_PLAN_GAMING;
			break;
		case PLATFORM_PROFILE_LOW_POWER:
			plan = EXCALIBUR_NEW_PLAN_OFFICE;
			break;
		default:
			return -EOPNOTSUPP;
		}
	} else {
		switch (profile) {
		case PLATFORM_PROFILE_PERFORMANCE:
			plan = EXCALIBUR_OLD_PLAN_HIGH_POWER;
			break;
		case PLATFORM_PROFILE_BALANCED_PERFORMANCE:
			plan = EXCALIBUR_OLD_PLAN_GAMING;
			break;
		case PLATFORM_PROFILE_BALANCED:
			plan = EXCALIBUR_OLD_PLAN_TEXT_MODE;
			break;
		case PLATFORM_PROFILE_LOW_POWER:
			plan = EXCALIBUR_OLD_PLAN_LOW_POWER;
			break;
		default:
			return -EOPNOTSUPP;
		}
	}

	return excalibur_set_power_plan(drv, plan);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 14, 0)
static int excalibur_platform_profile_probe(void *drvdata,
					    unsigned long *choices)
{
	struct excalibur_wmi_data *drv = drvdata;

	set_bit(PLATFORM_PROFILE_LOW_POWER, choices);
	set_bit(PLATFORM_PROFILE_BALANCED, choices);
	if (!drv->has_new_power_plans)
		set_bit(PLATFORM_PROFILE_BALANCED_PERFORMANCE, choices);
	set_bit(PLATFORM_PROFILE_PERFORMANCE, choices);

	return 0;
}

static int excalibur_platform_profile_get(struct device *dev,
					  enum platform_profile_option *profile)
{
	struct excalibur_wmi_data *drv = dev_get_drvdata(dev);

	return excalibur_platform_profile_get_common(drv, profile);
}

static int excalibur_platform_profile_set(struct device *dev,
					  enum platform_profile_option profile)
{
	struct excalibur_wmi_data *drv = dev_get_drvdata(dev);

	return excalibur_platform_profile_set_common(drv, profile);
}

static const struct platform_profile_ops excalibur_platform_profile_ops = {
	.probe       = excalibur_platform_profile_probe,
	.profile_get = excalibur_platform_profile_get,
	.profile_set = excalibur_platform_profile_set,
};
#else
static int excalibur_platform_profile_get(struct platform_profile_handler *pprof,
					  enum platform_profile_option *profile)
{
	struct excalibur_wmi_data *drv =
		container_of(pprof, struct excalibur_wmi_data, pprof);

	return excalibur_platform_profile_get_common(drv, profile);
}

static int excalibur_platform_profile_set(struct platform_profile_handler *pprof,
					  enum platform_profile_option profile)
{
	struct excalibur_wmi_data *drv =
		container_of(pprof, struct excalibur_wmi_data, pprof);

	return excalibur_platform_profile_set_common(drv, profile);
}

static void excalibur_platform_profile_cleanup(void *data)
{
	platform_profile_remove();
}
#endif

/* ================================================================
 * hwmon — fan speed monitoring + power plan control
 * ================================================================ */

static u16 excalibur_decode_fanspeed(struct excalibur_wmi_data *drv, u32 raw)
{
	u16 val = (u16)raw;

	/*
	 * Older firmware (10th-gen Intel): RPM is reported as a big-endian
	 * u16 at bits [15:0].  Newer firmware reports it little-endian.
	 */
	if (!drv->has_raw_fanspeed)
		val = swab16(val);	/* explicit big→little endian swap */
	return val;
}

static umode_t excalibur_hwmon_is_visible(const void *drvdata,
					  enum hwmon_sensor_types type,
					  u32 attr, int channel)
{
	switch (type) {
	case hwmon_fan:	return 0444;
	case hwmon_pwm:	return 0644;
	default:	return 0;
	}
}

static int excalibur_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
				u32 attr, int channel, long *val)
{
	struct excalibur_wmi_data *drv = dev_get_drvdata(dev->parent);
	struct excalibur_wmi_args out = { 0 };
	u32 plan;
	int ret;

	switch (type) {
	case hwmon_fan:
		if (channel > 1)
			return -EINVAL;
		mutex_lock(&drv->lock);
		ret = excalibur_query(drv, EXCALIBUR_GET_HARDWAREINFO, &out);
		mutex_unlock(&drv->lock);
		if (ret)
			return ret;
		*val = excalibur_decode_fanspeed(drv,
						 channel == 0 ? out.a4 : out.a5);
		return 0;

	case hwmon_pwm:
		if (channel != 0)
			return -EOPNOTSUPP;
		ret = excalibur_get_power_plan(drv, &plan);
		if (ret)
			return ret;
		*val = (long)plan;
		return 0;

	default:
		return -EOPNOTSUPP;
	}
}

static int excalibur_hwmon_read_string(struct device *dev,
				       enum hwmon_sensor_types type, u32 attr,
				       int channel, const char **str)
{
	static const char * const fan_labels[] = { "cpu_fan", "gpu_fan" };

	if (type != hwmon_fan || channel >= ARRAY_SIZE(fan_labels))
		return -EOPNOTSUPP;

	*str = fan_labels[channel];
	return 0;
}

static int excalibur_hwmon_write(struct device *dev, enum hwmon_sensor_types type,
				 u32 attr, int channel, long val)
{
	struct excalibur_wmi_data *drv = dev_get_drvdata(dev->parent);
	int ret;

	if (type != hwmon_pwm || channel != 0)
		return -EOPNOTSUPP;

	if (!excalibur_power_plan_valid(drv, val))
		return -EINVAL;

	ret = excalibur_set_power_plan(drv, (u32)val);
	if (ret)
		return ret;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 14, 0)
	if (drv->ppdev)
		platform_profile_notify(drv->ppdev);
#else
	platform_profile_notify();
#endif

	return 0;
}

static const struct hwmon_ops excalibur_hwmon_ops = {
	.is_visible  = excalibur_hwmon_is_visible,
	.read        = excalibur_hwmon_read,
	.read_string = excalibur_hwmon_read_string,
	.write       = excalibur_hwmon_write,
};

static const struct hwmon_channel_info *const excalibur_hwmon_info[] = {
	HWMON_CHANNEL_INFO(fan,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL),
	HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT),
	NULL
};

static const struct hwmon_chip_info excalibur_hwmon_chip_info = {
	.ops  = &excalibur_hwmon_ops,
	.info = excalibur_hwmon_info,
};

/* ================================================================
 * Driver probe
 * ================================================================ */

static int excalibur_wmi_probe(struct wmi_device *wdev, const void *context)
{
	const struct excalibur_quirk *quirk = context;
	struct excalibur_wmi_data *drv;
	struct device *hwmon_dev;
	bool model_known;
	int i, ret;

	drv = devm_kzalloc(&wdev->dev, sizeof(*drv), GFP_KERNEL);
	if (!drv)
		return -ENOMEM;

	drv->wdev = wdev;
	dev_set_drvdata(&wdev->dev, drv);

	ret = devm_mutex_init(&wdev->dev, &drv->lock);
	if (ret)
		return ret;

	/*
	 * Resolve model quirks from the pointer carried in context.
	 * context is set by the WMI id_table entry; fall back to DMI if it
	 * is NULL (e.g. the driver was loaded manually against an unknown model).
	 */
	if (quirk) {
		drv->has_raw_fanspeed = quirk->has_raw_fanspeed;
		drv->has_new_power_plans = quirk->has_new_power_plans;
		model_known = true;
	} else {
		const struct dmi_system_id *dmi_id;

		dmi_id = dmi_first_match(excalibur_dmi_list);
		if (dmi_id) {
			quirk = dmi_id->driver_data;
			drv->has_raw_fanspeed = quirk->has_raw_fanspeed;
			drv->has_new_power_plans = quirk->has_new_power_plans;
			model_known = true;
		} else {
			struct excalibur_wmi_args bios_info = { 0 };

			drv->has_raw_fanspeed = true; /* safe default */
			if (excalibur_query(drv, EXCALIBUR_GET_BIOSINFO,
					    &bios_info) == 0 &&
			    bios_info.a0 > 0) {
				drv->has_new_power_plans =
					bios_info.a0 >= EXCALIBUR_NEW_POWERPLAN_MIN_BIOS;
			} else {
				drv->has_new_power_plans = true;
			}
			model_known = false;
		}
	}

	if (!model_known)
		dev_warn(&wdev->dev,
			 "Unrecognised model — defaulting has_raw_fanspeed=true, "
			 "has_new_power_plans=%s. "
			 "If fan speeds or power plans look wrong, see README: Adding New Models.\n",
			 drv->has_new_power_plans ? "true" : "false");

	for (i = 0; i < EXCALIBUR_ZONE_COUNT; i++) {
		struct excalibur_zone *zone = &drv->zones[i];
		struct led_classdev *cdev = &zone->mc_cdev.led_cdev;
		bool is_corner = (i == EXCALIBUR_ZONE_COUNT - 1);

		zone->zone_id                = excalibur_zone_ids[i];
		zone->mode                   = EXCALIBUR_MODE_STATIC;
		zone->subleds[0].color_index = LED_COLOR_ID_RED;
		zone->subleds[0].intensity   = 0xFF; /* default: white */
		zone->subleds[1].color_index = LED_COLOR_ID_GREEN;
		zone->subleds[1].intensity   = 0xFF;
		zone->subleds[2].color_index = LED_COLOR_ID_BLUE;
		zone->subleds[2].intensity   = 0xFF;

		zone->mc_cdev.num_colors     = ARRAY_SIZE(zone->subleds);
		zone->mc_cdev.subled_info    = zone->subleds;

		cdev->name                   = excalibur_zone_names[i];
		cdev->max_brightness         = EXCALIBUR_KBD_MAX_BRIGHTNESS;
		cdev->brightness             = 0;

		if (is_corner) {
			cdev->brightness_set = excalibur_corner_brightness_set;
			cdev->brightness_get = excalibur_corner_brightness_get;
		} else {
			cdev->brightness_set = excalibur_kbd_brightness_set;
			cdev->brightness_get = excalibur_kbd_brightness_get;
		}

		ret = devm_led_classdev_multicolor_register(&wdev->dev,
							    &zone->mc_cdev);
		if (ret)
			return ret;

		/*
		 * led_classdev_multicolor_register_ext() overwrites cdev->groups
		 * with led_multicolor_groups, so attach our custom sysfs group
		 * (color, mode, available_modes, raw) after registration.
		 */
		ret = devm_device_add_group(cdev->dev, &excalibur_zone_group);
		if (ret)
			return ret;
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 14, 0)
	drv->ppdev = devm_platform_profile_register(&wdev->dev, "excalibur-wmi",
						    drv,
						    &excalibur_platform_profile_ops);
	if (IS_ERR(drv->ppdev))
		return PTR_ERR(drv->ppdev);
#else
	drv->pprof.profile_get = excalibur_platform_profile_get;
	drv->pprof.profile_set = excalibur_platform_profile_set;
	set_bit(PLATFORM_PROFILE_LOW_POWER, drv->pprof.choices);
	set_bit(PLATFORM_PROFILE_BALANCED, drv->pprof.choices);
	if (!drv->has_new_power_plans)
		set_bit(PLATFORM_PROFILE_BALANCED_PERFORMANCE,
			drv->pprof.choices);
	set_bit(PLATFORM_PROFILE_PERFORMANCE, drv->pprof.choices);

	ret = platform_profile_register(&drv->pprof);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(&wdev->dev,
				       excalibur_platform_profile_cleanup, NULL);
	if (ret)
		return ret;
#endif

	hwmon_dev = devm_hwmon_device_register_with_info(&wdev->dev,
							 "excalibur_wmi", drv,
							 &excalibur_hwmon_chip_info,
							 NULL);
	return PTR_ERR_OR_ZERO(hwmon_dev);
}

static const struct wmi_device_id excalibur_wmi_id_table[] = {
	{ .guid_string = EXCALIBUR_WMI_GUID },
	{ }
};
MODULE_DEVICE_TABLE(wmi, excalibur_wmi_id_table);

static struct wmi_driver excalibur_wmi_driver = {
	.driver       = { .name = "excalibur-wmi" },
	.id_table     = excalibur_wmi_id_table,
	.probe        = excalibur_wmi_probe,
	.no_singleton = true,
};

module_wmi_driver(excalibur_wmi_driver);
