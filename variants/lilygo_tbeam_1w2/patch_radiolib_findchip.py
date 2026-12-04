# PlatformIO pre-build script, used only by LilyGo_TBeam_1W2_companion_radio_ble_diag.
#
# Applies RadioLib's LR2021 fix from upstream commit eb93a5c71 ("[LRxxxx] Fix findChip
# misinterpreting failed version read", 1 Dec 2026) to this build's own copy of RadioLib
# (.pio/libdeps/<env>/RadioLib). Other builds have their own copies and are not touched.
#
# Without the fix, LR2021::findChip() returns the error code from a failed version read
# as its yes/no answer, which reads as "found", so it never retries. With the fix it waits
# 10 ms and tries again, up to 10 times. Only the LR2021 half of the commit is applied
# (the other half is for the LR11x0 chips, which this board does not use).
#
# RadioLib must already be downloaded for this build, so run once before building:
#   pio pkg install -e LilyGo_TBeam_1W2_companion_radio_ble_diag

import glob
import os

Import("env")

OLD = """    // read the version
    int16_t state = getVersion(&fwMajor, &fwMinor);
    RADIOLIB_ASSERT(state);
"""

NEW = """    // read the version
    int16_t state = getVersion(&fwMajor, &fwMinor);
    if(state != RADIOLIB_ERR_NONE) {
      RADIOLIB_DEBUG_BASIC_PRINTLN("Version read failed, code %d (%d of 10 tries)", (int)state, (int)i);
      this->mod->hal->delay(10);
      i++;
      continue;
    }
"""

libdeps = os.path.join(env.subst("$PROJECT_LIBDEPS_DIR"), env.subst("$PIOENV"))
matches = glob.glob(os.path.join(libdeps, "*", "src", "modules", "LR2021", "LR2021.cpp"))

if not matches:
    print("RadioLib findChip patch: RadioLib is not downloaded for this build yet.")
    print("Run this first, then build again:")
    print("  pio pkg install -e " + env.subst("$PIOENV"))
    env.Exit(1)

path = matches[0]
with open(path, "r") as f:
    src = f.read()

if NEW in src:
    print("RadioLib findChip patch: already applied (" + path + ")")
elif src.count(OLD) == 1:
    with open(path, "w") as f:
        f.write(src.replace(OLD, NEW))
    print("RadioLib findChip patch: applied (" + path + ")")
else:
    print("RadioLib findChip patch: LR2021.cpp does not match the expected code, not patched.")
    print("Check the RadioLib version for this build: " + path)
    env.Exit(1)
