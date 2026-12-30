// The one place for the version of the library, the command-line tool and the Windows programs.
#pragma once
#define UWU_VER_MAJOR 3
#define UWU_VER_MINOR 0
#define UWU_VER_PATCH 0
#define UWU_STR2(x) #x
#define UWU_STR(x) UWU_STR2(x)
#define UWU_VERSION UWU_STR(UWU_VER_MAJOR) "." UWU_STR(UWU_VER_MINOR) "." UWU_STR(UWU_VER_PATCH)
#define UWU_WIDE2(x) L##x
#define UWU_WIDE(x) UWU_WIDE2(x)
#define UWU_VERSION_W UWU_WIDE(UWU_STR(UWU_VER_MAJOR)) L"." UWU_WIDE(UWU_STR(UWU_VER_MINOR)) L"." UWU_WIDE(UWU_STR(UWU_VER_PATCH))
