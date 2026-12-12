#ifndef LX_UNTAR_H
#define LX_UNTAR_H
#include <stddef.h>
// Extracts the tar stream on `fd` into `dest`. Returns the number of regular files, or -1 with a message in err.
int lx_untar(int fd, const char *dest, char *err, size_t errlen);
#endif
