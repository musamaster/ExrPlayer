from __future__ import annotations

from collections import deque
from dataclasses import dataclass
from pathlib import Path
from threading import Condition
from time import perf_counter

import numpy as np
import OpenEXR
from PySide6.QtCore import QObject, Signal, Slot


@dataclass(slots=True)
class LoadedFrame:
    index: int
    path: Path
    pixels: np.ndarray
    decode_ms: float


def list_exr_files(folder: Path) -> list[Path]:
    return sorted(
        [path for path in folder.iterdir() if path.is_file() and path.suffix.lower() == ".exr"]
    )


def load_exr_rgba(path: Path) -> np.ndarray:
    exr_file = OpenEXR.File(str(path), separate_channels=False)
    part = exr_file.parts[0]
    channels = part.channels

    if "RGBA" in channels:
        rgba = channels["RGBA"].pixels
        return np.ascontiguousarray(rgba.astype(np.float16, copy=False))

    if "RGB" in channels:
        rgb = np.ascontiguousarray(channels["RGB"].pixels.astype(np.float16, copy=False))
        alpha = np.ones((rgb.shape[0], rgb.shape[1], 1), dtype=np.float16)
        return np.concatenate((rgb, alpha), axis=-1)

    if not {"R", "G", "B"}.issubset(channels):
        raise ValueError("Expected RGB or RGBA channels")

    r = np.ascontiguousarray(channels["R"].pixels.astype(np.float16, copy=False))
    g = np.ascontiguousarray(channels["G"].pixels.astype(np.float16, copy=False))
    b = np.ascontiguousarray(channels["B"].pixels.astype(np.float16, copy=False))
    if "A" in channels:
        a = np.ascontiguousarray(channels["A"].pixels.astype(np.float16, copy=False))
    else:
        a = np.ones((r.shape[0], r.shape[1]), dtype=np.float16)

    return np.stack((r, g, b, a), axis=-1)


class SequenceLoader(QObject):
    frameLoaded = Signal(object)
    progressChanged = Signal(int, int)
    errorRaised = Signal(str)
    finished = Signal()

    def __init__(self, files: list[Path]) -> None:
        super().__init__()
        self._files = files
        self._cancelled = False
        self._loaded: set[int] = set()
        self._requested: deque[int] = deque()
        self._requested_set: set[int] = set()
        self._cond = Condition()
        self._next_background_index = 0

    @Slot()
    def run(self) -> None:
        try:
            total = len(self._files)
            while True:
                with self._cond:
                    while not self._cancelled and not self._requested and self._next_background_index >= total:
                        self._cond.wait()
                    if self._cancelled:
                        return

                    index = self._pick_next_index_locked()
                    if index is None:
                        self._cond.wait(timeout=0.01)
                        continue

                path = self._files[index]
                started = perf_counter()
                try:
                    pixels = load_exr_rgba(path)
                except Exception as exc:  # noqa: BLE001
                    if not self._cancelled:
                        self.errorRaised.emit(f"{path.name}: {exc}")
                    continue

                decode_ms = (perf_counter() - started) * 1000.0
                with self._cond:
                    self._loaded.add(index)
                    loaded_count = len(self._loaded)

                if not self._cancelled:
                    self.frameLoaded.emit(
                        LoadedFrame(index=index, path=path, pixels=pixels, decode_ms=decode_ms)
                    )
                    self.progressChanged.emit(loaded_count, total)
        finally:
            self.finished.emit()

    def _pick_next_index_locked(self) -> int | None:
        while self._requested:
            index = self._requested.popleft()
            self._requested_set.discard(index)
            if index not in self._loaded:
                return index

        total = len(self._files)
        while self._next_background_index < total:
            index = self._next_background_index
            self._next_background_index += 1
            if index not in self._loaded:
                return index
        return None

    @Slot(int)
    def request_frame(self, index: int) -> None:
        if index < 0 or index >= len(self._files):
            return
        with self._cond:
            if self._cancelled or index in self._loaded or index in self._requested_set:
                return
            self._requested.appendleft(index)
            self._requested_set.add(index)
            self._cond.notify()

    def cancel(self) -> None:
        with self._cond:
            self._cancelled = True
            self._requested.clear()
            self._requested_set.clear()
            self._cond.notify_all()
