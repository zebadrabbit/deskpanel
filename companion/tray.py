"""The Companion's tray icon and menu. All glue: pystray draws it, the callbacks do the work."""
import logging
import os
import threading
from typing import Callable

import pystray
from PIL import Image, ImageDraw, ImageFont

import autostart

log = logging.getLogger("tray")


def _icon() -> Image.Image:  # drawn here: no image file to ship
    img = Image.new("RGBA", (64, 64), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle((2, 2, 61, 61), radius=14, fill=(22, 27, 34, 255), outline=(88, 166, 255, 255), width=3)
    try:
        font = ImageFont.truetype("segoeuib.ttf", 40)
    except OSError:
        font = ImageFont.load_default()
    d.text((32, 31), "D", font=font, fill=(230, 237, 243, 255), anchor="mm")
    return img


def run(status: Callable[[], list[str]], on_reload: Callable[[], None], settings_path: str, log_path: str,
        max_lines: int = 4) -> None:
    """Show the icon and block until Quit. The status lines and the icon's tooltip follow status()."""
    def line(i):
        def text(_item):
            lines = status()
            return lines[i] if i < len(lines) else ""
        return pystray.MenuItem(text, None, enabled=False, visible=lambda _item: i < len(status()))

    def opener(path):
        return lambda _icon, _item: os.startfile(path) if os.path.exists(path) else None

    def start_with_windows(_icon, _item):
        try:
            autostart.set(not autostart.enabled())
        except OSError as e:  # a PC whose registry the user may not write
            log.warning("Start with Windows: %s", e)

    menu = pystray.Menu(
        *(line(i) for i in range(max_lines)),
        pystray.Menu.SEPARATOR,
        pystray.MenuItem("Start with Windows", start_with_windows, checked=lambda _item: autostart.enabled()),
        pystray.MenuItem("Open settings file", opener(settings_path)),
        pystray.MenuItem("Open log", opener(log_path)),
        pystray.MenuItem("Reload settings", lambda _icon, _item: on_reload()),
        pystray.MenuItem("Quit", lambda icon, _item: icon.stop()),
    )
    icon = pystray.Icon("DeskpanelCompanion", _icon(), "Deskpanel Companion", menu)
    done = threading.Event()

    def follow():  # pystray builds the menu once: rebuild it, and the tooltip, when the status changes
        shown = None
        while not done.wait(2):
            lines = status()
            if lines != shown:
                shown = lines
                icon.title = "Deskpanel Companion\n" + "\n".join(lines)
                icon.update_menu()

    threading.Thread(target=follow, daemon=True).start()
    try:
        icon.run()
    finally:
        done.set()
