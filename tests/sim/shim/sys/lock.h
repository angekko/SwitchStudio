// Host stand-in for newlib's <sys/lock.h>, only so the real libnx headers compile on a PC.
#pragma once
#include <stdint.h>
typedef uint32_t _LOCK_T;
typedef struct { _LOCK_T lock; uint32_t thread_tag; uint32_t counter; } _LOCK_RECURSIVE_T;
typedef uint32_t _COND_T;
