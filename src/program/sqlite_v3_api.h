#pragma once

#include <neograph/api.h>

#if defined(NEOGRAPH_STATIC_BUILD)
#define NEOGRAPH_SQLITE_V3_API
#elif defined(_WIN32) || defined(__CYGWIN__)
#if defined(NEOGRAPH_BUILDING_SQLITE_V3)
#define NEOGRAPH_SQLITE_V3_API __declspec(dllexport)
#else
#define NEOGRAPH_SQLITE_V3_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) && __GNUC__ >= 4
#define NEOGRAPH_SQLITE_V3_API __attribute__((visibility("default")))
#else
#define NEOGRAPH_SQLITE_V3_API
#endif
