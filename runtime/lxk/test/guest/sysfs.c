// /sys power/thermal/backlight/net emulation: files readable, class symlinks resolve, dirs listable.
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static void rd(const char *p, char *b, int n) {
	FILE *f = fopen(p, "r");
	if (!f || !fgets(b, n, f)) { printf("FAIL open %s\n", p); exit(1); }
	fclose(f);
}
int main(void) {
	char b[128];
	rd("/sys/class/power_supply/BAT0/capacity", b, sizeof b);
	int c = atoi(b);
	if (c < 0 || c > 100) { puts("FAIL capacity"); return 1; }
	rd("/sys/class/power_supply/BAT0/type", b, sizeof b);
	if (strcmp(b, "Battery\n")) { puts("FAIL type"); return 1; }
	rd("/sys/class/power_supply/AC/type", b, sizeof b);
	if (strcmp(b, "Mains\n")) { puts("FAIL ac"); return 1; }
	rd("/sys/class/thermal/thermal_zone0/temp", b, sizeof b);
	rd("/sys/class/backlight/apple-panel/max_brightness", b, sizeof b);
	rd("/sys/class/net/lo/operstate", b, sizeof b);
	// libudev takes a device's subsystem from this link, and wants a uevent file
	const char *const cls[][2] = {{"power_supply", "BAT0"}, {"power_supply", "AC"}, {"backlight", "apple-panel"},
	                              {"thermal", "thermal_zone0"}, {"net", "lo"}};
	for (int i = 0; i < 5; i++) {
		char p[128], r[4096], want[64];
		snprintf(p, sizeof p, "/sys/class/%s/%s/subsystem", cls[i][0], cls[i][1]);
		snprintf(want, sizeof want, "/sys/class/%s", cls[i][0]);
		if (!realpath(p, r) || strcmp(r, want)) { printf("FAIL %s\n", p); return 1; }
		snprintf(p, sizeof p, "/sys/class/%s/%s/uevent", cls[i][0], cls[i][1]);
		if (access(p, R_OK)) { printf("FAIL %s\n", p); return 1; }
	}
	DIR *d = opendir("/sys/class/power_supply");
	int n = 0;
	for (struct dirent *e; d && (e = readdir(d));) n += e->d_name[0] != '.';
	if (n != 2) { printf("FAIL entries %d\n", n); return 1; }
	puts("sysfs ok");
	return 0;
}
