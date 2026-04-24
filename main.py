from __future__ import annotations

import sys
from pathlib import Path

from PySide6.QtWidgets import QApplication

from exr_player.app import ExrPlayerWindow


def main() -> int:
    app = QApplication(sys.argv)
    app.setApplicationName("EXR Player")
    window = ExrPlayerWindow()
    window.resize(1280, 820)
    window.show()
    return app.exec()


if __name__ == "__main__":
    raise SystemExit(main())
