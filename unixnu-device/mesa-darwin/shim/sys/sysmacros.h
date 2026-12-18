/* Darwin shim: Linux's <sys/sysmacros.h> (major/minor/makedev) lives in <sys/types.h> on macOS. */
#ifndef _PACOS_SYS_SYSMACROS_SHIM_H_
#define _PACOS_SYS_SYSMACROS_SHIM_H_
#include <sys/types.h>
#endif
