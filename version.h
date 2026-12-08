// The one place Hush's version lives. Used by hush.rc (the exe's version info), hush.cpp (the
// settings footer and the update check) and .github/workflows/release.yml (the tag must match).
// Release: bump these three numbers, commit, then tag vMAJOR.MINOR.PATCH (see README, "Releasing").
#define HUSH_VERSION_MAJOR 2
#define HUSH_VERSION_MINOR 1
#define HUSH_VERSION_PATCH 0

#define HUSH_STR_(x) #x
#define HUSH_STR(x) HUSH_STR_(x)
#define HUSH_VERSION_STRING \
    HUSH_STR(HUSH_VERSION_MAJOR) "." HUSH_STR(HUSH_VERSION_MINOR) "." HUSH_STR(HUSH_VERSION_PATCH)
