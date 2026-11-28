# Options that decide CommonLibSSE-NG's ABI. Build the shared CommonLibSSE-NG install with the same values,
# or the plugin and the library disagree on struct layouts. The plugins target AE runtimes (1.6.x / 1.7.x).
set(ENABLE_SKYRIM_SE OFF CACHE BOOL "")
set(ENABLE_SKYRIM_VR OFF CACHE BOOL "")
set(BUILD_TESTS OFF CACHE BOOL "")
set(COMMONLIB_ENABLE_IPO OFF CACHE BOOL "")
set(SKSE_SUPPORT_PATCH_SAFETY OFF CACHE BOOL "")
