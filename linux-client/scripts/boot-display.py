#!/usr/bin/env python3
"""Display the IDD's length-prefixed JPEG frames from a restricted SSH session."""
import os
import struct
import subprocess
import sys
import threading
import time
import tempfile
from datetime import datetime

os.environ.setdefault("DISPLAY", ":0")
os.environ.setdefault("XAUTHORITY", os.path.expanduser("~/.Xauthority"))
import gi

gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
from gi.repository import Gdk, GdkPixbuf, GLib, Gtk

POWER_OFF = 0xfffffffe
POWER_ON = 0xffffffff
HANDOVER = 0xfffffffd


class Display:
    def __init__(self):
        self.window = Gtk.Window(title="LAN Extended Display")
        self.window.set_decorated(False)
        self.window.set_accept_focus(False)
        self.window.fullscreen()
        self.area = Gtk.DrawingArea()
        self.window.add(self.area)
        self.area.connect("draw", self.draw)
        self.window.connect("realize", self.hide_cursor)
        self.power_off = False
        self.forced_off = False
        self.last_heartbeat = None
        self.handover = False
        runtime = "/run/user/{}".format(os.getuid())
        self.owner_path = os.path.join(runtime, "led-boot-display.owner")
        self.owner = tempfile.NamedTemporaryFile(dir=runtime, delete=False)
        os.replace(self.owner.name, self.owner_path)
        self.frame = None
        self.first_draw = False
        self.acknowledged = False
        self.lock = threading.Lock()
        self.pending = None
        self.scheduled = False
        GLib.timeout_add_seconds(1, self.check_heartbeat)

    def hide_cursor(self, widget):
        cursor = Gdk.Cursor.new_for_display(widget.get_display(), Gdk.CursorType.BLANK_CURSOR)
        widget.get_window().set_cursor(cursor)

    def show(self):
        if not self.window.get_visible():
            self.window.show_all()
            self.window.get_frame_clock().connect("after-paint", self.after_paint)

    @staticmethod
    def dpms(level):
        try:
            env = dict(os.environ, LC_ALL="C")
            subprocess.run(["xset", "dpms", "force", level], env=env, check=True,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=2)
            status = subprocess.check_output(["xset", "q"], env=env, timeout=2)
            return ("Monitor is " + level.capitalize()).encode() in status
        except (OSError, subprocess.SubprocessError):
            return False

    def check_heartbeat(self):
        if not self.owns_display():
            Gtk.main_quit()
            return False
        if self.last_heartbeat is not None:
            idle = time.monotonic() - self.last_heartbeat
            if idle > 6 and not self.power_off:
                self.set_power(True, "LINK_IDLE")
            if idle > 20:
                Gtk.main_quit()
                return False
        return True

    def owns_display(self):
        try:
            return os.path.samestat(os.fstat(self.owner.fileno()), os.stat(self.owner_path))
        except FileNotFoundError:
            return False

    def heartbeat(self, off):
        initial = self.last_heartbeat is None
        self.last_heartbeat = time.monotonic()
        if initial or off != self.power_off:
            self.set_power(off, "HOST")
        return False

    def set_power(self, off, reason):
        if not self.owns_display():
            return
        self.power_off = off
        if off:
            self.show()
            self.forced_off = self.dpms("off")
            result = "DPMS" if self.forced_off else "BLACK_FALLBACK"
        else:
            result = "DPMS" if self.dpms("on") else "DRAW"
            self.forced_off = False
        self.area.queue_draw()
        try:
            print("POWER", "OFF" if off else "ON", result, reason, flush=True)
        except BrokenPipeError:
            pass
        return False

    def queue(self, jpeg):
        with self.lock:
            self.pending = jpeg
            if not self.scheduled:
                self.scheduled = True
                GLib.idle_add(self.update)

    def update(self):
        with self.lock:
            jpeg = self.pending
            self.pending = None
            self.scheduled = False
        self.frame = None
        if jpeg:
            try:
                loader = GdkPixbuf.PixbufLoader.new_with_type("jpeg")
                loader.write(jpeg)
                loader.close()
                self.frame = loader.get_pixbuf()
            except GLib.Error:
                Gtk.main_quit()
                return False
            self.show()
        self.area.queue_draw()
        return False

    def draw(self, widget, cr):
        cr.set_source_rgb(0, 0, 0)
        cr.paint()
        if self.frame and not self.power_off:
            width, height = widget.get_allocated_width(), widget.get_allocated_height()
            scale = min(width / self.frame.get_width(), height / self.frame.get_height())
            cr.translate((width - self.frame.get_width() * scale) / 2,
                         (height - self.frame.get_height() * scale) / 2)
            cr.scale(scale, scale)
            Gdk.cairo_set_source_pixbuf(cr, self.frame, 0, 0)
            cr.paint()
            self.first_draw = True
        return True

    def after_paint(self, clock):
        if self.first_draw and not self.acknowledged:
            self.acknowledged = True
            print("DISPLAYED", datetime.now().astimezone().isoformat(timespec="milliseconds"), flush=True)

    def read(self):
        source = sys.stdin.buffer
        try:
            while True:
                header = source.read(4)
                if len(header) != 4:
                    break
                size, = struct.unpack("<I", header)
                if size == HANDOVER:
                    self.handover = True
                    break
                if size in (POWER_OFF, POWER_ON):
                    GLib.idle_add(self.heartbeat, size == POWER_OFF)
                    continue
                if size > 1920 * 1080 * 4:
                    break
                jpeg = source.read(size)
                if len(jpeg) != size:
                    break
                self.queue(jpeg)
        finally:
            GLib.idle_add(Gtk.main_quit)


if __name__ == "__main__":
    display = Display()
    threading.Thread(target=display.read, daemon=True).start()
    try:
        Gtk.main()
    finally:
        if display.owns_display():
            if display.handover:
                if display.forced_off:
                    display.dpms("on")
            elif display.last_heartbeat is not None and not display.forced_off:
                # Standby can disconnect SSH before Windows sends POWER_OFF.
                display.dpms("off")
        display.owner.close()
