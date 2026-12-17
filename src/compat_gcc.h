#pragma once
// MinGW/GCC compatibility shims for code written against MSVC.
//  - _snprintf_s/_vsnprintf_s/strcat_s -> C runtime equivalents
#if defined(__GNUC__) && !defined(_MSC_VER)

#include <cstddef>
#include <cstdio>
#include <cstdarg>
#include <cstring>

#ifndef _TRUNCATE
#define _TRUNCATE ((size_t)-1)
#endif

#define _snprintf_s(buf, size, trunc, ...) snprintf(buf, size, __VA_ARGS__)
#define _vsnprintf_s(buf, size, trunc, fmt, ap) vsnprintf(buf, size, fmt, ap)
#define strcat_s(dst, src) strcat(dst, src)

#endif
