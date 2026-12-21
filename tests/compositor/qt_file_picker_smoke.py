#!/usr/bin/env python3
"""Interactive wlroots integration reproducer.

Launch under WayDisplay's WAYLAND_DISPLAY:
    QT_QPA_PLATFORM=wayland python3 tests/compositor/qt_file_picker_smoke.py
Requires PySide6 or PyQt6. Runs repeated native Qt file-dialog open/close
cycles (including parent toplevel changes); must not abort the compositor.
"""
import os
import sys

if os.environ.get('QT_QPA_PLATFORM') != 'wayland' or not os.environ.get('WAYLAND_DISPLAY'):
    sys.exit('Run with QT_QPA_PLATFORM=wayland and WAYLAND_DISPLAY set for WayDisplay')

try:
    from PySide6.QtWidgets import QApplication, QFileDialog, QWidget
    from PySide6.QtCore import QTimer
except ImportError:
    from PyQt6.QtWidgets import QApplication, QFileDialog, QWidget
    from PyQt6.QtCore import QTimer

app = QApplication(sys.argv)
parent = QWidget()
parent.setWindowTitle('XDG Qt file-picker regression')
parent.resize(440, 280)
parent.show()
cycles = 30


def next_dialog():
    global cycles
    if not cycles:
        app.quit()
        return
    cycles -= 1
    dialog = QFileDialog(parent)
    dialog.setWindowTitle(f'Qt file picker cycle {cycles}')
    dialog.setOption(QFileDialog.Option.DontUseNativeDialog, False)
    dialog.setModal(False)
    dialog.show()
    QTimer.singleShot(150, dialog.reject)
    QTimer.singleShot(220, next_dialog)


QTimer.singleShot(250, next_dialog)
sys.exit(app.exec())
