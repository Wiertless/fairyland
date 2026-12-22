// TXM probe: does the device tree's /chosen/memory-map have a "TXM" entry (StikJIT's run-time test for a
// Trusted Execution Monitor device, docs/JIT.md)? Logs every key of that node. IOKit has no iOS SDK headers: dlsym.
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include "run.h"

typedef mach_port_t io_registry_entry_t;
static void key(const void *k, const void *v, void *ctx) {
	(void)v;
	char b[256];
	if (CFStringGetCString((CFStringRef)k, b, sizeof b, kCFStringEncodingUTF8)) {
		char *acc = ctx;
		if (strlen(acc) + strlen(b) + 2 < 4000) { strcat(acc, b); strcat(acc, " "); }
	}
}

void spike_txm(spike_log_fn log) {
	void *io = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
	io_registry_entry_t (*from_path)(mach_port_t, const char *) = io ? dlsym(io, "IORegistryEntryFromPath") : NULL;
	kern_return_t (*props)(io_registry_entry_t, CFMutableDictionaryRef *, CFAllocatorRef, uint32_t) =
	    io ? dlsym(io, "IORegistryEntryCreateCFProperties") : NULL;
	if (!from_path || !props) { log("%s", "TXM: IOKit symbols missing"); return; }
	const char *paths[] = {"IODeviceTree:/chosen/memory-map", "IODeviceTree:/chosen"};
	for (int i = 0; i < 2; i++) {
		io_registry_entry_t e = from_path(MACH_PORT_NULL, paths[i]);
		char msg[4200];
		if (!e) { snprintf(msg, sizeof msg, "TXM: %s: no entry", paths[i]); log("%s", msg); continue; }
		CFMutableDictionaryRef d = NULL;
		kern_return_t kr = props(e, &d, kCFAllocatorDefault, 0);
		if (kr || !d) { snprintf(msg, sizeof msg, "TXM: %s: properties kr=%d", paths[i], kr); log("%s", msg); continue; }
		char keys[4000] = "";
		CFDictionaryApplyFunction(d, key, keys);
		int txm = i == 0 && CFDictionaryContainsKey(d, CFSTR("TXM"));
		snprintf(msg, sizeof msg, "TXM: %s: %ld keys%s: %s", paths[i], (long)CFDictionaryGetCount(d),
		         i == 0 ? (txm ? " (TXM PRESENT)" : " (TXM absent)") : "", keys);
		log("%s", msg);
		CFRelease(d);
	}
}
