"""
Boot-time entry point, frozen into the firmware image under the exact
module path "main.py" (see manifest.py's freeze() call and main.c's
boardctrl_startup(), which looks for a module at that path and runs it
automatically after boot.py — the same mechanism a real filesystem-based
main.py would use, just baked into the firmware instead).

Kept as a one-line dispatcher (rather than freezing main_cardputer.py
itself under this name) so main_cardputer.py keeps its own descriptive
name for direct `mpremote run main_cardputer.py` / `import
main_cardputer` use during development.
"""
import main_cardputer

main_cardputer.run()
