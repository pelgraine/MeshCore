# Leaves out of the build the RadioLib source files that an LR2021 board does
# not use. Ported from Meck's radiolib_sx126x_only.py (T-Deck Max builds).
#
# PlatformIO compiles every source file of a library. For RadioLib that means
# the drivers for every radio chip it supports and all of its protocol
# add-ons, even though the linker then leaves the unused ones out of the
# firmware. This script takes them out of the compile list. The firmware does
# not change; the build has fewer files to compile.
#
# Used by LilyGo_TBeam_1W2_companion_radio_ble_garmin in
# variants/lilygo_tbeam_1w2/platformio.ini
# (extra_scripts = pre:variants/lilygo_tbeam_1w2/radiolib_lr2021_only.py).
# The T-Beam 1W2's radio is an LR2021 (RADIO_CLASS=TBeam1W2Radio).
#
# Still compiled: RadioLib's top-level files, hal/Arduino, utils,
# modules/LR2021, protocols/PhysicalLayer, and modules/LR11x0/LR_common.cpp
# (the LR2021 driver uses the LR_common code that RadioLib keeps in the
# LR11x0 folder). A folder that a later RadioLib release adds is compiled
# until it is listed here. If the firmware ever needs one of the listed
# folders or files, the link step fails with "undefined reference": take it
# off the list.
#
# To switch this off, delete the "pre:...radiolib_lr2021_only.py" line from
# the build file.

Import("env")

# Folder names under RadioLib's src folder (layout of the RadioLib commit
# pinned in platformio.ini, 6d89348).
UNUSED_RADIOLIB_FOLDERS = (
    "hal/ESP-IDF",
    "hal/RPi",
    "hal/RPiPico",
    "hal/Stm32duino",
    "modules/CC1101",
    "modules/LLCC68",
    "modules/RF69",
    "modules/RFM2x",
    "modules/SX123x",
    "modules/SX126x",
    "modules/SX127x",
    "modules/SX128x",
    "modules/Si443x",
    "modules/nRF24",
    "protocols/ADSB",
    "protocols/AFSK",
    "protocols/APRS",
    "protocols/AX25",
    "protocols/BellModem",
    "protocols/ExternalRadio",
    "protocols/FSK4",
    "protocols/Hellschreiber",
    "protocols/LoRaWAN",
    "protocols/Morse",
    "protocols/Pager",
    "protocols/Print",
    "protocols/RTTY",
    "protocols/SSTV",
)

# In the LR11x0 folder only LR_common.cpp is needed.
LR11X0_FOLDER = "modules/LR11x0"
LR11X0_KEEP = "LR_common.cpp"


def skip_unused_radiolib(node):
    # Returning None takes the file out of the build; returning the node
    # keeps it.
    path = node.srcnode().get_abspath().replace("\\", "/")
    if "RadioLib" in path:
        for folder in UNUSED_RADIOLIB_FOLDERS:
            if "/src/" + folder + "/" in path:
                return None
        if "/src/" + LR11X0_FOLDER + "/" in path and not path.endswith("/" + LR11X0_KEEP):
            return None
    return node


env.AddBuildMiddleware(skip_unused_radiolib, "*RadioLib*")
