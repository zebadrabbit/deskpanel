"""Start with Windows: one value under the signed-in user's Run key, which Windows runs at sign-in. No service, no
scheduled task, nothing that needs admin rights; switching it off removes the value."""
import os
import sys
import winreg

RUN_KEY = r"Software\Microsoft\Windows\CurrentVersion\Run"
NAME = "DeskpanelCompanion"


def command() -> str:
    """What Windows should run: the .exe itself, or from source pythonw (no console window) with companion.py."""
    if getattr(sys, "frozen", False):
        return f'"{sys.executable}"'
    pythonw = os.path.join(os.path.dirname(sys.executable), "pythonw.exe")
    script = os.path.join(os.path.dirname(os.path.abspath(__file__)), "companion.py")
    return f'"{pythonw if os.path.exists(pythonw) else sys.executable}" "{script}"'


def enabled(key: str = RUN_KEY) -> bool:
    """True when Windows will start this copy. An entry for a copy somewhere else reads as off, so switching it
    on points the entry here."""
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key) as k:
            return winreg.QueryValueEx(k, NAME)[0] == command()
    except OSError:
        return False


def set(on: bool, key: str = RUN_KEY) -> None:
    with winreg.CreateKey(winreg.HKEY_CURRENT_USER, key) as k:
        if on:
            winreg.SetValueEx(k, NAME, 0, winreg.REG_SZ, command())
            return
        try:
            winreg.DeleteValue(k, NAME)
        except FileNotFoundError:
            pass
