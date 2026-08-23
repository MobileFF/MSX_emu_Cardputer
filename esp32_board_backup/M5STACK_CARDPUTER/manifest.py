# Inherit the port's default manifest — critically, this freezes
# $(PORT_DIR)/modules, which includes _boot.py (the script that mounts or
# first-time-formats the "vfs" flash partition at boot; see main.c's
# boardctrl_startup()). Omitting this include left the filesystem
# perpetually unformatted (root mounted but every write failed with
# ENODEV) since nothing ever called inisetup.setup().
include("$(PORT_DIR)/boards/manifest.py")

# This board previously (mistakenly, inherited from an earlier copy-paste
# of the sibling PB-1000_emu_cardputer project's manifest) froze that
# project's Python modules into the firmware image. This MSX emulator
# doesn't use frozen modules at all — mp/*.py is deployed post-build via
# `mpremote fs cp` (see .claude/skills/build-and-flash/SKILL.md and
# README.md's quickstart), so no freeze() is needed here. If frozen
# modules are added later for faster boot / less mpremote juggling, they
# should be this project's own mp/*.py files, not another project's.
