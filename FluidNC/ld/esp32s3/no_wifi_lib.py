# Builds without Wi-Fi (platformio.ini, [common_wired]): PlatformIO finds the
# Arduino core's WiFi and DNSServer libraries by their header names and would
# compile and link them, used or not. Their source files are left out here; the
# web server library gets esp32/esp32s3/wired/WiFi.h in place of the real one.
Import("env")

for lib in ("WiFi", "DNSServer"):
    env.AddBuildMiddleware(lambda env, node: None, "*libraries/%s/src/*" % lib)

env.Prepend(CPPPATH=[env.subst("$PROJECT_DIR/FluidNC/esp32/esp32s3/wired")])
