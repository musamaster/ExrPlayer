from __future__ import annotations

from collections import OrderedDict

import numpy as np
from PySide6.QtCore import QRect, Qt
from PySide6.QtGui import QImage, QPainter
from PySide6.QtOpenGLWidgets import QOpenGLWidget


class ExrGLWidget(QOpenGLWidget):
    def __init__(self, parent=None) -> None:
        super().__init__(parent)
        self.setMinimumSize(640, 360)
        self._preview_images: OrderedDict[int, QImage] = OrderedDict()
        self._current_frame = -1
        self._exposure = 0.0
        self._max_cached_frames = 12

    def clear_frames(self) -> None:
        self._preview_images.clear()
        self._current_frame = -1
        self.update()

    def set_cache_limit(self, limit: int) -> None:
        self._max_cached_frames = max(2, limit)
        self._trim_cache()

    def has_frame(self, index: int) -> bool:
        return index in self._preview_images

    def cached_frame_count(self) -> int:
        return len(self._preview_images)

    def add_frame_texture(self, index: int, pixels) -> None:
        self._preview_images[index] = self._make_preview_image(pixels)
        self._preview_images.move_to_end(index)
        if self._current_frame < 0:
            self._current_frame = index
        self._trim_cache()
        self.update()

    def set_current_frame(self, index: int) -> None:
        if index in self._preview_images:
            self._current_frame = index
            self._preview_images.move_to_end(index)
            self.update()

    def set_exposure(self, exposure: float) -> None:
        self._exposure = exposure
        self.update()

    def _trim_cache(self) -> None:
        while len(self._preview_images) > self._max_cached_frames:
            oldest_index = next(iter(self._preview_images.keys()))
            if oldest_index == self._current_frame and len(self._preview_images) > 1:
                self._preview_images.move_to_end(oldest_index)
                continue
            self._preview_images.pop(oldest_index)

    def paintGL(self) -> None:
        painter = QPainter(self)
        painter.fillRect(self.rect(), Qt.black)

        if self._current_frame < 0 or self._current_frame not in self._preview_images:
            painter.end()
            return

        image = self._preview_images[self._current_frame]
        target = self._fit_rect(image.width(), image.height())
        painter.setRenderHint(QPainter.SmoothPixmapTransform, True)
        painter.drawImage(target, image)
        painter.end()

    def _fit_rect(self, image_width: int, image_height: int) -> QRect:
        if image_width <= 0 or image_height <= 0:
            return self.rect()
        widget_width = max(1, self.width())
        widget_height = max(1, self.height())
        scale = min(widget_width / image_width, widget_height / image_height)
        draw_width = max(1, int(image_width * scale))
        draw_height = max(1, int(image_height * scale))
        offset_x = (widget_width - draw_width) // 2
        offset_y = (widget_height - draw_height) // 2
        return QRect(offset_x, offset_y, draw_width, draw_height)

    def _make_preview_image(self, pixels: np.ndarray) -> QImage:
        rgb = pixels[..., :3].astype(np.float32, copy=False)
        exposed = np.maximum(rgb, 0.0) * (2.0 ** self._exposure)
        mapped = exposed / (1.0 + exposed)
        srgb = np.clip(mapped * 255.0, 0.0, 255.0).astype(np.uint8)
        alpha = np.clip(
            pixels[..., 3:4].astype(np.float32, copy=False) * 255.0,
            0.0,
            255.0,
        ).astype(np.uint8)
        rgba8 = np.ascontiguousarray(np.concatenate((srgb, alpha), axis=-1))
        image = QImage(
            rgba8.data,
            rgba8.shape[1],
            rgba8.shape[0],
            rgba8.strides[0],
            QImage.Format_RGBA8888,
        )
        return image.copy()
