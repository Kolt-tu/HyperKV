#ifndef __KVS_JEMALLOC_COMPAT_H__
#define __KVS_JEMALLOC_COMPAT_H__

#if defined(__has_include) && __has_include(<jemalloc/jemalloc.h>)
#include <jemalloc/jemalloc.h>
#define KVS_HAS_NATIVE_JEMALLOC 1
#else
#define KVS_HAS_NATIVE_JEMALLOC 0
#endif

#endif /* __KVS_JEMALLOC_COMPAT_H__ */
