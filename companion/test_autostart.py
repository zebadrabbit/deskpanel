"""Run: python test_autostart.py  (plain asserts; Windows only. It works in a scratch registry key of its own and
never touches the real Run key.)"""
import sys
import winreg

import autostart

KEY = r"Software\DeskpanelCompanionTest"
try:
    assert autostart.enabled(KEY) is False              # no key at all
    autostart.set(True, KEY)
    assert autostart.enabled(KEY)
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, KEY) as k:
        value, kind = winreg.QueryValueEx(k, autostart.NAME)
    assert kind == winreg.REG_SZ and value == autostart.command()
    assert value.startswith('"') and value.endswith('companion.py"'), value   # from source: the interpreter and the script, each quoted

    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, KEY, 0, winreg.KEY_SET_VALUE) as k:
        winreg.SetValueEx(k, autostart.NAME, 0, winreg.REG_SZ, r'"C:\old place\DeskpanelCompanion.exe"')
    assert autostart.enabled(KEY) is False              # a copy somewhere else is registered: not this one
    autostart.set(True, KEY)                            # ... and switching it on points the entry here
    assert autostart.enabled(KEY)

    autostart.set(False, KEY)
    assert autostart.enabled(KEY) is False
    autostart.set(False, KEY)                           # off twice is fine

    sys.frozen = True                                   # as the .exe: itself and nothing else
    try:
        assert autostart.command() == f'"{sys.executable}"'
    finally:
        del sys.frozen
finally:
    try:
        winreg.DeleteKey(winreg.HKEY_CURRENT_USER, KEY)
    except OSError:
        pass
print("ok")
