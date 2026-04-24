from __future__ import annotations

from pathlib import Path

from PySide6.QtCore import QThread, QTimer, Qt, Signal, Slot
from PySide6.QtWidgets import (
    QFileDialog,
    QHBoxLayout,
    QLabel,
    QMainWindow,
    QMessageBox,
    QPushButton,
    QSlider,
    QToolButton,
    QVBoxLayout,
    QWidget,
)

from exr_player.gl_view import ExrGLWidget
from exr_player.loader import LoadedFrame, SequenceLoader, list_exr_files


class ProgressBar(QLabel):
    def __init__(self) -> None:
        super().__init__("No sequence loaded")
        self.setAlignment(Qt.AlignRight | Qt.AlignVCenter)

    def set_progress(self, loaded: int, total: int) -> None:
        self.setText(f"Loaded {loaded}/{total} frames")


class ExrPlayerWindow(QMainWindow):
    frameRequested = Signal(int)

    def __init__(self) -> None:
        super().__init__()
        self.setWindowTitle("EXR Player")

        self._folder: Path | None = None
        self._frames: list[Path] = []
        self._loaded_frames = 0
        self._current_index = 0
        self._fps = 24
        self._loader_thread: QThread | None = None
        self._loader: SequenceLoader | None = None
        self._prefetch_ahead = 24

        self._viewer = ExrGLWidget()
        self._viewer.set_cache_limit(48)
        self._timer = QTimer(self)
        self._timer.timeout.connect(self._advance_frame)

        self._open_button = QPushButton("Open Folder")
        self._play_button = QPushButton("Play")
        self._pause_button = QPushButton("Pause")
        self._play_button.clicked.connect(self.play)
        self._pause_button.clicked.connect(self.pause)
        self._open_button.clicked.connect(self.open_folder)

        self._timeline = QSlider(Qt.Horizontal)
        self._timeline.setRange(0, 0)
        self._timeline.sliderMoved.connect(self.set_frame)

        self._frame_label = QLabel("Frame 0 / 0")
        self._decode_label = QLabel("Decode -- ms")
        self._folder_label = QLabel("No folder selected")
        self._status_label = ProgressBar()

        fps_layout = QHBoxLayout()
        fps_layout.setSpacing(6)
        fps_layout.addWidget(QLabel("FPS"))
        self._fps_buttons: list[QToolButton] = []
        for fps in (24, 25, 30, 48, 60):
            button = QToolButton()
            button.setText(str(fps))
            button.setCheckable(True)
            button.clicked.connect(lambda checked=False, fps_value=fps: self.set_fps(fps_value))
            self._fps_buttons.append(button)
            fps_layout.addWidget(button)
        fps_layout.addStretch(1)
        self._sync_fps_buttons()

        controls_layout = QHBoxLayout()
        controls_layout.addWidget(self._open_button)
        controls_layout.addWidget(self._play_button)
        controls_layout.addWidget(self._pause_button)
        controls_layout.addLayout(fps_layout)

        info_layout = QHBoxLayout()
        info_layout.addWidget(self._folder_label, 1)
        info_layout.addWidget(self._frame_label)
        info_layout.addWidget(self._decode_label)
        info_layout.addWidget(self._status_label)

        layout = QVBoxLayout()
        layout.addLayout(controls_layout)
        layout.addWidget(self._viewer, 1)
        layout.addWidget(self._timeline)
        layout.addLayout(info_layout)

        container = QWidget()
        container.setLayout(layout)
        self.setCentralWidget(container)

        self.pause()

    @Slot()
    def open_folder(self) -> None:
        folder = QFileDialog.getExistingDirectory(self, "Choose EXR Folder")
        if not folder:
            return

        path = Path(folder)
        files = list_exr_files(path)
        if not files:
            QMessageBox.warning(self, "No EXRs Found", "The selected folder does not contain any .exr files.")
            return

        self.pause()
        self._stop_loader()
        self._folder = path
        self._frames = files
        self._loaded_frames = 0
        self._current_index = 0
        self._folder_label.setText(str(path))
        self._timeline.setRange(0, max(0, len(files) - 1))
        self._timeline.setValue(0)
        self._viewer.clear_frames()
        self._update_frame_label()
        self._status_label.setText("Streaming frames...")
        self._start_loader(path)
        self._request_playback_window(0)

    def _start_loader(self, folder: Path) -> None:
        self._loader_thread = QThread(self)
        self._loader = SequenceLoader(self._frames)
        self._loader.moveToThread(self._loader_thread)
        self._loader_thread.started.connect(self._loader.run)
        self.frameRequested.connect(self._loader.request_frame)
        self._loader.frameLoaded.connect(self._on_frame_loaded)
        self._loader.progressChanged.connect(self._on_progress)
        self._loader.errorRaised.connect(self._on_error)
        self._loader.finished.connect(self._loader_thread.quit)
        self._loader.finished.connect(self._loader.deleteLater)
        self._loader_thread.finished.connect(self._loader_thread.deleteLater)
        self._loader_thread.start()

    def _stop_loader(self) -> None:
        if self._loader is not None:
            self._loader.cancel()
            try:
                self.frameRequested.disconnect(self._loader.request_frame)
            except (RuntimeError, TypeError):
                pass
            self._loader.deleteLater()
        if self._loader_thread is not None:
            self._loader_thread.quit()
            self._loader_thread.wait()
        self._loader = None
        self._loader_thread = None

    @Slot(object)
    def _on_frame_loaded(self, frame: LoadedFrame) -> None:
        self._loaded_frames += 1
        self._viewer.add_frame_texture(frame.index, frame.pixels)
        self._decode_label.setText(f"Decode {frame.decode_ms:.1f} ms")
        if frame.index == 0:
            self.set_frame(0)
        elif frame.index == self._current_index:
            self._viewer.set_current_frame(self._current_index)

    @Slot(int, int)
    def _on_progress(self, loaded: int, total: int) -> None:
        self._loaded_frames = loaded
        self._status_label.set_progress(loaded, total)

    @Slot(str)
    def _on_error(self, message: str) -> None:
        QMessageBox.critical(self, "Load Error", message)
        self._status_label.setText("Load failed")

    def set_fps(self, fps: int) -> None:
        self._fps = fps
        self._sync_fps_buttons()
        if self._timer.isActive():
            self._timer.start(max(1, round(1000 / self._fps)))

    def _sync_fps_buttons(self) -> None:
        for button in self._fps_buttons:
            button.setChecked(button.text() == str(self._fps))

    def play(self) -> None:
        if not self._frames:
            return
        self._request_playback_window(self._current_index)
        self._timer.start(max(1, round(1000 / self._fps)))

    def pause(self) -> None:
        self._timer.stop()

    @Slot(int)
    def set_frame(self, index: int) -> None:
        if not self._frames:
            self._current_index = 0
            self._update_frame_label()
            return
        self._current_index = max(0, min(index, len(self._frames) - 1))
        self._timeline.blockSignals(True)
        self._timeline.setValue(self._current_index)
        self._timeline.blockSignals(False)
        self._request_playback_window(self._current_index)
        if self._viewer.has_frame(self._current_index):
            self._viewer.set_current_frame(self._current_index)
        self._update_frame_label()

    def _advance_frame(self) -> None:
        if not self._frames:
            self.pause()
            return
        next_index = (self._current_index + 1) % len(self._frames)
        self.set_frame(next_index)

    def _update_frame_label(self) -> None:
        total = len(self._frames)
        current = self._current_index + 1 if total else 0
        self._frame_label.setText(f"Frame {current} / {total}")

    def _request_playback_window(self, center_index: int) -> None:
        if not self._frames:
            return
        request_order = [center_index]
        for offset in range(1, self._prefetch_ahead + 1):
            request_order.append((center_index + offset) % len(self._frames))
        for index in request_order:
            if not self._viewer.has_frame(index):
                self.frameRequested.emit(index)

    def closeEvent(self, event) -> None:  # noqa: N802
        self._stop_loader()
        super().closeEvent(event)
