/* <sys/uio.h> for native Windows, which has none: skalibs's stralloc.h wants
 * struct iovec.  Nothing here reads or writes through it. */
#ifndef FILSYS_WIN_SYS_UIO_H
#define FILSYS_WIN_SYS_UIO_H

#include <sys/types.h>

struct iovec {
    void  *iov_base;
    size_t iov_len;
};

#endif
