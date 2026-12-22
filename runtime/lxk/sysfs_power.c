// Emulated /sys/class/{power_supply,thermal,backlight,net} for UPower / GNOME Settings / Phosh. The tree is written as
// real files and symlinks under <root>/sys (devices/... plus class symlinks, as on Linux), so getdents, stat and
// readlink need no special casing. Values come from lx_power_hook (weak: the app overrides it with real iOS data,
// e.g. UIDevice batteryLevel/batteryState); defaults are plausible static values. Rewritten via lx_sysfs_put on init and when a
// guest opens a path under /sys/class/power_supply or /sys/class/thermal (levels change). Changes of the battery,
// mains and backlight are sent to uevent sockets (netlink.c), after the files are written.
#include "lxk.h"
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Fill *p. Return 0 if real data was supplied. Defaults: 80%, discharging, 25.0 C, brightness 50%.
__attribute__((weak)) int lx_power_hook(struct lx_power *p) { (void)p; return -1; }

static void put(const char *path, const char *fmt, ...) {
	char v[512];
	va_list a; va_start(a, fmt); vsnprintf(v, sizeof v, fmt, a); va_end(a);
	lx_sysfs_put(path, v);
}
#define lnk(t, p) lx_sysfs_link(p, t)

static int up;  // set in the process that ran lx_sysfs_init (others have no /sys base: stale values)

static struct lx_power cur = {.capacity = 80, .charging = 0, .ac_online = 0, .temp_mc = 25000, .brightness = 128};

// From the host UI when the battery changes (maybe before the guest starts): kept, so a refresh shows it too.
void lxk_battery_update(int capacity, int status) {
	if (capacity < 0) return;
	cur.capacity = capacity;
	cur.charging = status == 1;
	cur.ac_online = status == 1 || status == 3;
	if (up) lx_sysfs_power_init();
}

// uevent and subsystem link: libudev finds a device's subsystem only by the link (UPower, gsd-power, mutter)
static void device(const char *dir, const char *cls, const char *root_up, const char *uevent) {
	char p[200], t[100];
	if (uevent) { snprintf(p, sizeof p, "%s/uevent", dir); lx_sysfs_put(p, uevent); }
	snprintf(p, sizeof p, "%s/subsystem", dir);
	snprintf(t, sizeof t, "%sclass/%s", root_up, cls);
	lx_sysfs_link(p, t);
}

#define BAT "/devices/platform/fairyland-battery/power_supply/BAT0"
#define AC "/devices/platform/fairyland-ac/power_supply/AC"
static void power_init(void);

// The host's update and the guests' refreshes come on different threads.
void lx_sysfs_power_init(void) {
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	pthread_mutex_lock(&lock);
	power_init();
	pthread_mutex_unlock(&lock);
}

static void power_init(void) {
	up = 1;
	struct lx_power p = cur;
	lx_power_hook(&p);
	if (p.capacity < 0) p.capacity = 0;
	if (p.capacity > 100) p.capacity = 100;
	const long full = 32000000, volt = 4200000;  // uWh / uV; iPad Pro 11" ~32 Wh
	const char *st = p.capacity == 100 && p.ac_online ? "Full" : p.charging ? "Charging" : "Discharging";

	// battery
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/type", "Battery\n");
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/status", "%s\n", st);
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/present", "1\n");
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/technology", "Li-ion\n");
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/capacity", "%d\n", p.capacity);
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/capacity_level", "%s\n",
	    p.capacity >= 100 ? "Full" : p.capacity > 95 ? "High" : p.capacity > 10 ? "Normal" : p.capacity > 5 ? "Low" : "Critical");
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/voltage_now", "%ld\n", volt - 400000L * (100 - p.capacity) / 100);
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/voltage_min_design", "3400000\n");
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/voltage_max_design", "%ld\n", volt);
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/energy_full", "%ld\n", full);
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/energy_full_design", "%ld\n", full);
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/energy_now", "%ld\n", full / 100 * p.capacity);
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/charge_full", "%ld\n", full / 3800);
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/charge_full_design", "%ld\n", full / 3800);
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/charge_now", "%ld\n", full / 3800 / 100 * p.capacity);
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/power_now", "%d\n", p.charging ? 0 : 6000000);
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/current_now", "%d\n", p.charging ? 0 : 1500000);
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/cycle_count", "100\n");
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/model_name", "iPad battery\n");
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/manufacturer", "Apple\n");
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/serial_number", "0\n");
	put("/sys/devices/platform/fairyland-battery/power_supply/BAT0/scope", "System\n");
	char bat[256], ac[128];
	snprintf(bat, sizeof bat,
	    "POWER_SUPPLY_NAME=BAT0\nPOWER_SUPPLY_TYPE=Battery\nPOWER_SUPPLY_STATUS=%s\nPOWER_SUPPLY_PRESENT=1\n"
	    "POWER_SUPPLY_TECHNOLOGY=Li-ion\nPOWER_SUPPLY_CAPACITY=%d\n", st, p.capacity);
	lx_sysfs_put("/sys" BAT "/uevent", bat);
	lnk("../../devices/platform/fairyland-battery/power_supply/BAT0", "/sys/class/power_supply/BAT0");
	device("/sys/devices/platform/fairyland-battery/power_supply/BAT0", "power_supply", "../../../../../", NULL);

	// mains
	put("/sys/devices/platform/fairyland-ac/power_supply/AC/type", "Mains\n");
	put("/sys/devices/platform/fairyland-ac/power_supply/AC/online", "%d\n", p.ac_online);
	put("/sys/devices/platform/fairyland-ac/power_supply/AC/scope", "System\n");
	snprintf(ac, sizeof ac, "POWER_SUPPLY_NAME=AC\nPOWER_SUPPLY_TYPE=Mains\nPOWER_SUPPLY_ONLINE=%d\n", p.ac_online);
	lx_sysfs_put("/sys" AC "/uevent", ac);
	lnk("../../devices/platform/fairyland-ac/power_supply/AC", "/sys/class/power_supply/AC");
	device("/sys/devices/platform/fairyland-ac/power_supply/AC", "power_supply", "../../../../../", NULL);

	// thermal
	put("/sys/devices/virtual/thermal/thermal_zone0/type", "soc-thermal\n");
	put("/sys/devices/virtual/thermal/thermal_zone0/temp", "%d\n", p.temp_mc);
	put("/sys/devices/virtual/thermal/thermal_zone0/policy", "step_wise\n");
	put("/sys/devices/virtual/thermal/thermal_zone0/mode", "enabled\n");
	put("/sys/devices/virtual/thermal/thermal_zone0/trip_point_0_temp", "95000\n");
	put("/sys/devices/virtual/thermal/thermal_zone0/trip_point_0_type", "critical\n");
	lnk("../../devices/virtual/thermal/thermal_zone0", "/sys/class/thermal/thermal_zone0");
	device("/sys/devices/virtual/thermal/thermal_zone0", "thermal", "../../../../", "");

	// shortcut: net has loopback only, the host's interfaces show through netlink (netlink.c), upgrade if a tool lists here
	put("/sys/devices/virtual/net/lo/address", "00:00:00:00:00:00\n");
	put("/sys/devices/virtual/net/lo/addr_len", "6\n");
	put("/sys/devices/virtual/net/lo/mtu", "65536\n");
	put("/sys/devices/virtual/net/lo/type", "772\n");
	put("/sys/devices/virtual/net/lo/flags", "0x9\n");
	put("/sys/devices/virtual/net/lo/ifindex", "1\n");
	put("/sys/devices/virtual/net/lo/operstate", "unknown\n");
	put("/sys/devices/virtual/net/lo/carrier", "1\n");
	lnk("../../devices/virtual/net/lo", "/sys/class/net/lo");
	device("/sys/devices/virtual/net/lo", "net", "../../../../", "INTERFACE=lo\nIFINDEX=1\n");

	// events: only what differs from the last write (none for the first)
	static int cap = -1, online;
	static const char *status;
	if (cap >= 0 && (cap != p.capacity || strcmp(status, st))) lx_uevent_change(BAT, "power_supply", bat);
	if (cap >= 0 && online != p.ac_online) lx_uevent_change(AC, "power_supply", ac);
	cap = p.capacity, status = st, online = p.ac_online;
}

// ---- backlight (Apple panels: raw type, 0..255) ----
// `brightness` is one file for the whole run (never replaced, so the watch and open fds stay valid). A guest write to
// it, from any process, wakes the watch here in the root process, which hands the level to the host's screen.
// shortcut: a bad value is put back instead of failing the write with EINVAL.
#define BL "/sys/devices/platform/fairyland-backlight/backlight/apple-panel"
__attribute__((weak)) void lx_brightness_hook(int level) { (void)level; }  // the app sets the screen's brightness

static char bl_path[1300];
static dispatch_source_t bl_src;
static dispatch_queue_t blq;  // everything below runs here

static void bl_store(void) {  // brightness = cur, in place
	char v[16];
	int n = snprintf(v, sizeof v, "%d\n", cur.brightness), fd = open(bl_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) return;
	(void)!write(fd, v, (size_t)n);
	close(fd);
}

static void bl_event(const char *source) {  // SOURCE: as the kernel's backlight class says who changed it
	lx_uevent_change("/devices/platform/fairyland-backlight/backlight/apple-panel", "backlight", source);
}

static void bl_written(void) {
	char v[16] = "", *end;
	int fd = open(bl_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return;
	ssize_t n = read(fd, v, sizeof v - 1);
	close(fd);
	if (n <= 0) return;  // between a writer's O_TRUNC and its write
	long l = strtol(v, &end, 10);
	if (end == v || l < 0 || l > 255) { bl_store(); return; }
	if (l == cur.brightness) return;  // our own write, or no change
	cur.brightness = (int)l;
	put(BL "/actual_brightness", "%d\n", cur.brightness);
	lx_brightness_hook(cur.brightness);
	bl_event("SOURCE=sysfs\n");
}

void lx_backlight_init(const char *root) {
	static dispatch_once_t once;
	dispatch_once(&once, ^{ blq = dispatch_queue_create("lxk.backlight", DISPATCH_QUEUE_SERIAL); });
	dispatch_sync(blq, ^{
		if (bl_src) { dispatch_source_cancel(bl_src); dispatch_release(bl_src); bl_src = NULL; }  // an earlier run's
		put(BL "/type", "raw\n");
		put(BL "/max_brightness", "255\n");
		put(BL "/actual_brightness", "%d\n", cur.brightness);
		put(BL "/bl_power", "0\n");
		lnk("../../devices/platform/fairyland-backlight/backlight/apple-panel", "/sys/class/backlight/apple-panel");
		device(BL, "backlight", "../../../../../", "");
		snprintf(bl_path, sizeof bl_path, "%s" BL "/brightness", root);
		unlink(bl_path);  // an earlier app version left it read-only
		bl_store();
		int fd = open(bl_path, O_EVTONLY | O_CLOEXEC);
		if (fd < 0) return;
		bl_src = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, (uintptr_t)fd, DISPATCH_VNODE_WRITE | DISPATCH_VNODE_EXTEND, blq);
		dispatch_source_set_event_handler(bl_src, ^{ bl_written(); });
		dispatch_source_set_cancel_handler(bl_src, ^{ close(fd); });
		dispatch_resume(bl_src);
	});
}

// The host's brightness changed (Control Center, auto-brightness; maybe before the guest starts). One step of
// difference is the host's rounding of a level the guest just set.
void lxk_brightness_update(int level) {
	if (level < 0 || level > 255) return;
	if (!blq) { cur.brightness = level; return; }
	dispatch_async(blq, ^{
		if (abs(level - cur.brightness) <= 1) return;
		cur.brightness = level;
		put(BL "/actual_brightness", "%d\n", level);
		bl_store();
		bl_event("SOURCE=hotkey\n");
	});
}

// Called from the openat path: refresh before the guest reads dynamic values.
void lx_sysfs_power_refresh(const char *g) {
	if (up && (!strncmp(g, "/sys/class/power_supply", 23) || !strncmp(g, "/sys/class/thermal", 18) ||
	    !strncmp(g, "/sys/devices/platform/fairyland-battery", 39) ||
	    !strncmp(g, "/sys/devices/platform/fairyland-ac", 34) || !strncmp(g, "/sys/devices/virtual/thermal", 28)))
		lx_sysfs_power_init();
}
