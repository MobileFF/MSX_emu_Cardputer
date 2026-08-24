# Inherit the port's default manifest — critically, this freezes
# $(PORT_DIR)/modules, which includes _boot.py (the script that mounts or
# first-time-formats the "vfs" flash partition at boot; see main.c's
# boardctrl_startup()). Omitting this include left the filesystem
# perpetually unformatted (root mounted but every write failed with
# ENODEV) since nothing ever called inisetup.setup().
include("$(PORT_DIR)/boards/manifest.py")

# --- MSX emulator application code, frozen for a plug-and-play out-of-
# box experience -----------------------------------------------------
#
# Everything under mp/ (this project's own Python code) gets frozen into
# the firmware image, so a fresh flash + a microSD card with BIOS/ROMs
# is enough to boot straight into the emulator — no `mpremote fs cp`
# step required. mp/entry/main.py is frozen under the literal module
# path "main.py" so MicroPython auto-runs it after boot (see that file's
# own docstring).
#
# During development, override any individual file by copying a real
# one to the filesystem with `mpremote fs cp <file> :<file>` — MicroPython
# resolves filesystem modules before frozen ones, so a filesystem copy
# always takes priority over its frozen counterpart without needing a
# firmware rebuild.
#
# NOTE: adjust MSX_CARDPUTER_MP below to wherever you've cloned this
# repository if it differs from the path used when this file was
# committed.
_MSX_CARDPUTER_MP = "/mnt/chromeos/GoogleDrive/MyDrive/M5Stack/msx_emu_cardputer/mp"

freeze(
    _MSX_CARDPUTER_MP,
    (
        "cardputer_audio.py",
        "cardputer_battery.py",
        "cardputer_keyboard.py",
        "cardputer_menu.py",
        "cardputer_msx_keymap.py",
        "cardputer_text.py",
        "main_cardputer.py",
        "msx_keymap.py",
        "msx_sd.py",
        "sdcard.py",
        "st7789_cardputer.py",
    ),
)
freeze(_MSX_CARDPUTER_MP + "/entry", ("main.py",))
