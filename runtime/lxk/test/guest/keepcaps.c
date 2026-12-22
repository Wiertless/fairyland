// prctl(PR_SET_KEEPCAPS), which daemons call before dropping root.
#include <errno.h>
#include <stdio.h>
#include <sys/prctl.h>

int main(void) {
	if (prctl(PR_SET_KEEPCAPS, 1) || prctl(PR_SET_KEEPCAPS, 0) || prctl(PR_GET_KEEPCAPS) != 0 ||
	    prctl(PR_SET_KEEPCAPS, 2) != -1 || errno != EINVAL) {
		printf("FAIL errno %d\n", errno);
		return 1;
	}
	puts("keepcaps ok");
	return 0;
}
