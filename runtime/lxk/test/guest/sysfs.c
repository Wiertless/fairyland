// /sys power/thermal/backlight/net emulation: files readable, class symlinks resolve, dirs listable.
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
	DIR *d = opendir("/sys/class/power_supply");
	int n = 0;
	for (struct dirent *e; d && (e = readdir(d));) n += e->d_name[0] != '.';
	if (n != 2) { printf("FAIL entries %d\n", n); return 1; }
	puts("sysfs ok");
	return 0;
}
