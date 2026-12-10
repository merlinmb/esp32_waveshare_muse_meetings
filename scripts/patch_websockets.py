# WebSockets 2.7.x hard-codes WEBSOCKETS_MAX_DATA_SIZE to 15 KB on ESP32 and disconnects (1009) on any
# larger inbound frame. Muse's Noise frames are up to 64 KB, so guard the define with #ifndef and let
# platformio.ini set it. Idempotent; reapplied whenever the library is reinstalled.
Import("env")
import os

hdr = os.path.join(env.subst("$PROJECT_LIBDEPS_DIR"), env.subst("$PIOENV"), "WebSockets", "src", "WebSockets.h")
old = "#define WEBSOCKETS_MAX_DATA_SIZE (15 * 1024)\n#define WEBSOCKETS_USE_BIG_MEM"
new = ("#ifndef WEBSOCKETS_MAX_DATA_SIZE\n#define WEBSOCKETS_MAX_DATA_SIZE (15 * 1024)\n#endif\n"
       "#define WEBSOCKETS_USE_BIG_MEM")
if os.path.isfile(hdr):
    with open(hdr, encoding="utf-8") as f:
        src = f.read()
    if old in src and "#ifndef WEBSOCKETS_MAX_DATA_SIZE" not in src:
        with open(hdr, "w", encoding="utf-8") as f:
            f.write(src.replace(old, new, 1))
        print("patch_websockets: WEBSOCKETS_MAX_DATA_SIZE is now overridable")
else:
    print("patch_websockets: WebSockets.h not found (installed on first build); build again")
