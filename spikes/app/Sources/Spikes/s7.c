// S7 (and the S5 memory probe): how much memory can this process really touch?
#include "run.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <os/proc.h>
#else
static size_t os_proc_available_memory(void) { return 0; }
#endif

#define CHUNK (64u << 20)

// Allocates and touches 64 MiB chunks until fewer than 2 chunks remain available, then frees everything.
// Stops early instead of waiting for jetsam. Returns MiB touched.
size_t spike_mem_probe(const char *who) {
	char line[200];
	size_t avail0 = os_proc_available_memory(), touched = 0;
	snprintf(line, sizeof line, "%s: os_proc_available_memory = %zu MiB", who, avail0 >> 20);
	spike_note(line);
	void *chunks[256]; int n = 0;
	while (n < 256 && os_proc_available_memory() > 2 * (size_t)CHUNK) {
		void *p = malloc(CHUNK);
		if (!p) break;
		memset(p, 0xa5, CHUNK);  // touch every page so it counts against the footprint
		chunks[n++] = p;
		touched += CHUNK >> 20;
	}
	snprintf(line, sizeof line, "%s: touched %zu MiB before the 128 MiB safety margin (available now %zu MiB)",
	         who, touched, os_proc_available_memory() >> 20);
	spike_note(line);
	while (n) free(chunks[--n]);
	return touched;
}
