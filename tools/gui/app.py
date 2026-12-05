"""VALID Analyzer — file-mode user interface (spec section 9).

Qt via PySide6, so the layout and display rules port to the C++ Qt app the
appliance will run rather than being throwaway.

Deliberate posture: the window states UNCAL prominently and never hides
that these are raw offsets. A file source cannot observe the capture-path
skew K_cal absorbs (spec section 5.2a), so a confident-looking absolute
number here would be misleading. Colour thresholds, the sign convention
banner and the status glyphs follow spec section 9.

    ./.venv/bin/python -m tools.gui [file]
"""

from __future__ import annotations

import sys
import traceback
from pathlib import Path

import numpy as np
from PySide6 import QtCore, QtGui, QtWidgets

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from tools.characterize import mediaio  # noqa: E402
from tools.decode import analysis  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]

# Spec section 9 colour classes.
COLORS = {
    "green": "#2e7d32",
    "amber": "#e07b00",
    "red": "#c62828",
    "acquiring": "#1565c0",
    "none": "#5a5a5a",
}
BG = "#1b1d21"
PANEL = "#24272c"
TEXT = "#e6e6e6"
MUTED = "#9aa0a6"


class Worker(QtCore.QThread):
    """Analysis runs off the GUI thread so the window stays responsive."""

    progressed = QtCore.Signal(str, float)
    finished_ok = QtCore.Signal(object, object, object)
    failed = QtCore.Signal(str)

    def __init__(self, path: Path, profile: Path | None, method: str):
        super().__init__()
        self.path = path
        self.profile = profile
        self.method = method

    def run(self) -> None:
        try:
            result = analysis.analyze_file(
                self.path, profile_path=self.profile, method=self.method,
                progress=lambda m, f: self.progressed.emit(m, f),
            )
            self.progressed.emit("Decoding preview…", 0.97)
            frames, indices, _ = mediaio.read_preview(self.path, max_width=720, stride=3)
            self.finished_ok.emit(result, frames, indices)
        except Exception:
            self.failed.emit(traceback.format_exc())


class VideoView(QtWidgets.QWidget):
    """Preview frame with the decoder's acquired geometry drawn over it.

    Showing what the decoder locked onto is the fastest way to diagnose a
    bad reading: a mislocated clock or a sampling band sitting off the hand
    is obvious here and invisible in a table of numbers.
    """

    def __init__(self) -> None:
        super().__init__()
        self.setMinimumSize(480, 300)
        self._image: QtGui.QImage | None = None
        self._result: analysis.AnalysisResult | None = None
        self._hand_angle: float | None = None
        self._on_flash = False
        self.show_overlay = True

    def set_frame(
        self, frame: np.ndarray | None, result,
        hand_angle: float | None = None, on_flash: bool = False,
    ) -> None:
        self._result = result
        self._hand_angle = hand_angle
        self._on_flash = on_flash
        if frame is None:
            self._image = None
        else:
            h, w = frame.shape
            buf = np.ascontiguousarray(frame)
            self._image = QtGui.QImage(
                buf.data, w, h, w, QtGui.QImage.Format_Grayscale8
            ).copy()
        self.update()

    def paintEvent(self, _event) -> None:
        p = QtGui.QPainter(self)
        p.fillRect(self.rect(), QtGui.QColor(BG))
        if self._image is None:
            p.setPen(QtGui.QColor(MUTED))
            p.drawText(self.rect(), QtCore.Qt.AlignCenter, "No video loaded")
            return

        iw, ih = self._image.width(), self._image.height()
        scale = min(self.width() / iw, self.height() / ih)
        dw, dh = iw * scale, ih * scale
        ox, oy = (self.width() - dw) / 2, (self.height() - dh) / 2
        p.drawImage(QtCore.QRectF(ox, oy, dw, dh), self._image)

        if not (self.show_overlay and self._result and self._result.geometry):
            return

        g = self._result.geometry
        # Preview is a uniform downscale of the coded raster, so geometry
        # in source pixels maps by one factor.
        k = dw / self._result.width
        cx, cy = ox + g.center_x * k, oy + g.center_y * k

        p.setRenderHint(QtGui.QPainter.Antialiasing)
        pen = QtGui.QPen(QtGui.QColor("#00e5ff"), 1.4)
        p.setPen(pen)
        r = g.ring_radius * k
        p.drawEllipse(QtCore.QPointF(cx, cy), r, r)
        p.drawLine(QtCore.QPointF(cx - 9, cy), QtCore.QPointF(cx + 9, cy))
        p.drawLine(QtCore.QPointF(cx, cy - 9), QtCore.QPointF(cx, cy + 9))

        if self._result.polar_band:
            p.setPen(QtGui.QPen(QtGui.QColor("#ffd54f"), 1.0, QtCore.Qt.DashLine))
            for radius in self._result.polar_band:
                rr = radius * k
                p.drawEllipse(QtCore.QPointF(cx, cy), rr, rr)

        # Static reference: the calibrated event angle, i.e. where the hand
        # is *expected* to point at the epoch. It does not move.
        if self._result.event_angle_deg is not None:
            p.setPen(QtGui.QPen(QtGui.QColor("#ff5252"), 1.4, QtCore.Qt.DashLine))
            a = np.radians(self._result.event_angle_deg)
            p.drawLine(
                QtCore.QPointF(cx, cy),
                QtCore.QPointF(cx + r * np.cos(a), cy + r * np.sin(a)),
            )

        # Live: the tracked hand angle for the frame on screen. This one
        # follows the wheel as you scrub. On a flash frame it should land on
        # the red reference line -- that agreement is the decode rule (spec
        # section 3.4) made visible.
        if self._hand_angle is not None and np.isfinite(self._hand_angle):
            colour = "#69f0ae" if self._on_flash else "#00e676"
            p.setPen(QtGui.QPen(QtGui.QColor(colour), 2.2))
            a = np.radians(self._hand_angle)
            p.drawLine(
                QtCore.QPointF(cx, cy),
                QtCore.QPointF(cx + r * np.cos(a), cy + r * np.sin(a)),
            )

        p.setPen(QtGui.QColor("#00e5ff"))
        f = p.font(); f.setPointSize(9); p.setFont(f)
        p.drawText(
            int(ox + 8), int(oy + 16),
            f"clock ({g.center_x:.1f}, {g.center_y:.1f})  r={g.ring_radius:.1f} px",
        )
        p.drawText(
            int(ox + 8), int(oy + 32),
            "cyan: clock  ·  yellow: sampling band  ·  "
            "red dash: event ref  ·  green: tracked hand",
        )


class ChannelTable(QtWidgets.QTableWidget):
    """16 rows, one per channel (spec section 9)."""

    HEADERS = ["CH", "LEG", "FREQ Hz", "OFFSET ms", "SPREAD", "N", "LEVEL", "STATUS"]

    def __init__(self) -> None:
        super().__init__(0, len(self.HEADERS))
        self.setHorizontalHeaderLabels(self.HEADERS)
        self.verticalHeader().setVisible(False)
        self.setSelectionBehavior(QtWidgets.QAbstractItemView.SelectRows)
        self.setEditTriggers(QtWidgets.QAbstractItemView.NoEditTriggers)
        self.setAlternatingRowColors(True)
        h = self.horizontalHeader()
        h.setSectionResizeMode(QtWidgets.QHeaderView.Stretch)
        h.setSectionResizeMode(0, QtWidgets.QHeaderView.ResizeToContents)
        self.setStyleSheet(
            f"QTableWidget{{background:{PANEL};color:{TEXT};gridline-color:#33373d;"
            f"alternate-background-color:#20232a;}}"
            f"QHeaderView::section{{background:#2c3038;color:{MUTED};"
            f"padding:5px;border:0;font-weight:600;}}"
        )

    def populate(self, result: analysis.AnalysisResult) -> None:
        self.setRowCount(len(result.channels))
        # Name candidates for both platforms (Menlo on macOS, DejaVu/
        # Liberation on Linux); the Monospace style hint substitutes a
        # sensible default if none is installed.
        mono = QtGui.QFont()
        mono.setFamilies(["Menlo", "DejaVu Sans Mono", "Liberation Mono", "Monospace"])
        mono.setStyleHint(QtGui.QFont.Monospace)
        mono.setPointSize(12)

        for row, c in enumerate(result.channels):
            offset = "—" if c.offset_ms is None else f"{c.offset_ms:+.1f}"
            spread = "—" if c.spread_ms is None else f"{c.spread_ms * 1000:.0f} µs"
            freq = "—" if c.freq_hz is None else f"{c.freq_hz:.2f}"
            level = "—" if c.level_dbfs is None else f"{c.level_dbfs:.2f}"
            cells = [
                str(c.channel), (c.leg or "—").upper()[:1] if c.leg else "—",
                freq, offset, spread, str(c.n_events or "—"), level, c.status,
            ]
            colour = QtGui.QColor(COLORS[c.severity])
            for col, text in enumerate(cells):
                item = QtWidgets.QTableWidgetItem(text)
                item.setFont(mono)
                item.setTextAlignment(
                    QtCore.Qt.AlignCenter if col != 3
                    else QtCore.Qt.AlignRight | QtCore.Qt.AlignVCenter
                )
                if col in (3, 7):
                    item.setForeground(colour)
                    f = QtGui.QFont(mono); f.setBold(True); item.setFont(f)
                else:
                    item.setForeground(QtGui.QColor(TEXT if c.offset_ms is not None else MUTED))
                self.setItem(row, col, item)


class MainWindow(QtWidgets.QMainWindow):
    def __init__(self, initial: Path | None = None) -> None:
        super().__init__()
        self.setWindowTitle("VALID Analyzer — file mode")
        self.resize(1280, 800)
        self.setStyleSheet(
            f"QMainWindow{{background:{BG};}} QWidget{{color:{TEXT};}}"
            f"QPushButton{{background:#333941;color:{TEXT};border:1px solid #454c56;"
            "border-radius:4px;padding:6px 14px;}"
            "QPushButton:hover{background:#3d4550;}"
            "QPushButton:disabled{background:#262a30;color:#5a5a5a;"
            "border-color:#33373d;}"
            f"QComboBox{{background:#333941;color:{TEXT};border:1px solid #454c56;"
            "border-radius:4px;padding:4px 8px;}"
            f"QCheckBox{{color:{TEXT};}}"
            f"QSlider::groove:horizontal{{background:#333941;height:5px;"
            "border-radius:2px;}"
            "QSlider::handle:horizontal{background:#00b8d4;width:13px;"
            "margin:-5px 0;border-radius:6px;}"
            f"QProgressBar{{background:{PANEL};border:0;border-radius:3px;"
            f"height:6px;text-align:center;color:{MUTED};}}"
            "QProgressBar::chunk{background:#00b8d4;border-radius:3px;}"
        )

        self.result: analysis.AnalysisResult | None = None
        self.frames: np.ndarray | None = None
        self.indices: list[int] = []
        self.worker: Worker | None = None
        self.profile_path: Path | None = None

        default_profile = ROOT / "docs/profiles/valid8_720p5994.json"
        if default_profile.exists():
            self.profile_path = default_profile

        self._build()
        if initial:
            self.load(initial)

    # ---------------- construction ----------------

    def _build(self) -> None:
        central = QtWidgets.QWidget()
        outer = QtWidgets.QVBoxLayout(central)
        outer.setContentsMargins(10, 10, 10, 10)
        outer.setSpacing(8)

        outer.addLayout(self._toolbar())
        outer.addWidget(self._header_strip())

        split = QtWidgets.QSplitter(QtCore.Qt.Horizontal)
        self.video = VideoView()
        left = QtWidgets.QWidget()
        lv = QtWidgets.QVBoxLayout(left)
        lv.setContentsMargins(0, 0, 0, 0)
        lv.addWidget(self.video, 1)

        self.scrub = QtWidgets.QSlider(QtCore.Qt.Horizontal)
        self.scrub.setEnabled(False)
        self.scrub.valueChanged.connect(self._scrubbed)
        self.frame_label = QtWidgets.QLabel("—")
        self.frame_label.setStyleSheet(f"color:{MUTED};")
        row = QtWidgets.QHBoxLayout()
        row.addWidget(QtWidgets.QLabel("Frame"))
        row.addWidget(self.scrub, 1)
        row.addWidget(self.frame_label)
        lv.addLayout(row)
        lv.addLayout(self._transport())
        split.addWidget(left)

        right = QtWidgets.QWidget()
        rv = QtWidgets.QVBoxLayout(right)
        rv.setContentsMargins(0, 0, 0, 0)

        banner = QtWidgets.QLabel("+ = Audio Late")
        banner.setAlignment(QtCore.Qt.AlignCenter)
        banner.setStyleSheet(
            f"background:#2c3038;color:{TEXT};padding:5px;font-weight:700;"
            "letter-spacing:1px;border-radius:3px;"
        )
        rv.addWidget(banner)

        self.table = ChannelTable()
        rv.addWidget(self.table, 1)

        self.summary = QtWidgets.QLabel("No file loaded")
        self.summary.setStyleSheet(
            f"background:{PANEL};padding:8px;border-radius:3px;font-size:13px;"
        )
        self.summary.setWordWrap(True)
        rv.addWidget(self.summary)
        split.addWidget(right)
        split.setSizes([620, 660])
        outer.addWidget(split, 1)

        self.warnings = QtWidgets.QLabel("")
        self.warnings.setWordWrap(True)
        self.warnings.setStyleSheet(
            "background:#4a3a12;color:#ffd98a;padding:8px;border-radius:3px;"
        )
        self.warnings.hide()
        outer.addWidget(self.warnings)

        self.progress = QtWidgets.QProgressBar()
        self.progress.hide()
        outer.addWidget(self.progress)

        self.setCentralWidget(central)
        self.setAcceptDrops(True)
        self.statusBar().showMessage("Open a file, or drag one in")

    def _toolbar(self) -> QtWidgets.QHBoxLayout:
        bar = QtWidgets.QHBoxLayout()
        open_btn = QtWidgets.QPushButton("Open file…")
        open_btn.clicked.connect(self._open)
        bar.addWidget(open_btn)

        self.profile_btn = QtWidgets.QPushButton("Profile…")
        self.profile_btn.clicked.connect(self._choose_profile)
        bar.addWidget(self.profile_btn)

        self.profile_label = QtWidgets.QLabel()
        self.profile_label.setStyleSheet(f"color:{MUTED};")
        bar.addWidget(self.profile_label, 1)
        self._update_profile_label()

        bar.addWidget(QtWidgets.QLabel("Video epoch:"))
        self.method = QtWidgets.QComboBox()
        self.method.addItems(["hand", "flash"])
        self.method.setToolTip(
            "hand: sub-frame at any frame rate (0.025 ms).\n"
            "flash: quantization-limited (1.1 ms) and unusable for sub-frame\n"
            "work at 50 Hz, where the cycle is frame-commensurate."
        )
        bar.addWidget(self.method)

        self.overlay_box = QtWidgets.QCheckBox("Geometry overlay")
        self.overlay_box.setChecked(True)
        self.overlay_box.toggled.connect(self._toggle_overlay)
        bar.addWidget(self.overlay_box)

        self.reanalyze = QtWidgets.QPushButton("Re-analyze")
        self.reanalyze.setEnabled(False)
        self.reanalyze.clicked.connect(
            lambda: self.load(Path(self.result.path)) if self.result else None
        )
        bar.addWidget(self.reanalyze)
        return bar

    def _transport(self) -> QtWidgets.QHBoxLayout:
        """Prev / play-pause / next frame controls under the scrubber.

        Playback steps the preview, which is decimated (every `stride`th
        source frame), so it advances one preview step per source-frame
        interval times the stride -- i.e. roughly real time. The label
        still reports true source frame numbers.
        """
        self._play_timer = QtCore.QTimer(self)
        # Default CoarseTimer is only ~5% accurate, and on Windows rides the
        # 15.6 ms system tick: 1x playback would stutter. Precise mode is
        # cosmetic only -- playback timing never feeds a measurement.
        self._play_timer.setTimerType(QtCore.Qt.PreciseTimer)
        self._play_timer.timeout.connect(self._advance_playback)

        row = QtWidgets.QHBoxLayout()
        row.addStretch(1)

        self.prev_btn = QtWidgets.QPushButton("⏮ Prev")
        self.prev_btn.setToolTip("Previous frame (←)")
        self.prev_btn.clicked.connect(lambda: self._step(-1))

        self.play_btn = QtWidgets.QPushButton("▶ Play")
        self.play_btn.setToolTip("Play / pause (Space)")
        self.play_btn.clicked.connect(self._toggle_play)

        self.next_btn = QtWidgets.QPushButton("Next ⏭")
        self.next_btn.setToolTip("Next frame (→)")
        self.next_btn.clicked.connect(lambda: self._step(+1))

        for b in (self.prev_btn, self.play_btn, self.next_btn):
            b.setEnabled(False)
            row.addWidget(b)

        self.speed = QtWidgets.QComboBox()
        self.speed.addItems(["0.25×", "0.5×", "1×", "2×"])
        self.speed.setCurrentText("1×")
        self.speed.setToolTip("Playback speed")
        self.speed.currentTextChanged.connect(self._apply_speed)
        row.addWidget(self.speed)

        self.loop_box = QtWidgets.QCheckBox("Loop")
        self.loop_box.setChecked(True)
        row.addWidget(self.loop_box)
        row.addStretch(1)

        # Keyboard shortcuts mirror the buttons.
        QtGui.QShortcut(QtGui.QKeySequence(QtCore.Qt.Key_Space), self,
                        activated=self._toggle_play)
        QtGui.QShortcut(QtGui.QKeySequence(QtCore.Qt.Key_Left), self,
                        activated=lambda: self._step(-1))
        QtGui.QShortcut(QtGui.QKeySequence(QtCore.Qt.Key_Right), self,
                        activated=lambda: self._step(+1))
        return row

    def _header_strip(self) -> QtWidgets.QWidget:
        w = QtWidgets.QFrame()
        w.setStyleSheet(f"background:{PANEL};border-radius:3px;")
        lay = QtWidgets.QHBoxLayout(w)
        lay.setContentsMargins(10, 6, 10, 6)

        self.hdr = {}
        for key, label in (
            ("file", "SOURCE"), ("format", "FORMAT"), ("mode", "MODE"),
            ("period", "CYCLE"), ("epoch", "EPOCH METHOD"), ("cal", "CALIBRATION"),
        ):
            box = QtWidgets.QVBoxLayout()
            cap = QtWidgets.QLabel(label)
            cap.setStyleSheet(f"color:{MUTED};font-size:10px;letter-spacing:1px;")
            val = QtWidgets.QLabel("—")
            val.setStyleSheet(f"color:{TEXT};font-size:13px;font-weight:600;")
            box.addWidget(cap)
            box.addWidget(val)
            lay.addLayout(box)
            lay.addSpacing(18)
            self.hdr[key] = val
        lay.addStretch(1)
        return w

    # ---------------- actions ----------------

    def _update_profile_label(self) -> None:
        if self.profile_path:
            self.profile_label.setText(f"profile: {self.profile_path.name}")
            self.profile_label.setStyleSheet(f"color:{MUTED};")
        else:
            self.profile_label.setText("no profile — reading is processing-sensitive")
            self.profile_label.setStyleSheet("color:#ffd98a;")

    def _choose_profile(self) -> None:
        path, _ = QtWidgets.QFileDialog.getOpenFileName(
            self, "Select source profile", str(ROOT / "docs/profiles"), "JSON (*.json)"
        )
        if path:
            self.profile_path = Path(path)
            self._update_profile_label()

    def _open(self) -> None:
        path, _ = QtWidgets.QFileDialog.getOpenFileName(
            self, "Open media file", str(ROOT),
            "Media (*.mov *.mp4 *.mxf *.mkv *.avi);;All files (*)",
        )
        if path:
            self.load(Path(path))

    def dragEnterEvent(self, e: QtGui.QDragEnterEvent) -> None:
        if e.mimeData().hasUrls():
            e.acceptProposedAction()

    def dropEvent(self, e: QtGui.QDropEvent) -> None:
        urls = e.mimeData().urls()
        if urls:
            self.load(Path(urls[0].toLocalFile()))

    def load(self, path: Path) -> None:
        if self.worker and self.worker.isRunning():
            return
        self._stop_play()
        self.progress.show()
        self.progress.setValue(0)
        self.reanalyze.setEnabled(False)
        self.warnings.hide()
        self.statusBar().showMessage(f"Analyzing {path.name}…")

        self.worker = Worker(path, self.profile_path, self.method.currentText())
        self.worker.progressed.connect(self._progress)
        self.worker.finished_ok.connect(self._done)
        self.worker.failed.connect(self._error)
        self.worker.start()

    def _progress(self, msg: str, frac: float) -> None:
        self.progress.setValue(int(frac * 100))
        self.statusBar().showMessage(msg)

    def _error(self, text: str) -> None:
        self.progress.hide()
        self.statusBar().showMessage("Analysis failed")
        QtWidgets.QMessageBox.critical(self, "Analysis failed", text)

    def _done(self, result, frames, indices) -> None:
        self.result = result
        self.frames = frames
        self.indices = indices
        self.progress.hide()
        self.reanalyze.setEnabled(True)

        self.table.populate(result)

        self.hdr["file"].setText(result.name)
        self.hdr["format"].setText(
            f"{result.width}×{result.height} @ {result.fps:.3f}"
        )
        self.hdr["mode"].setText(f"VALID · {result.n_channels} ch")
        self.hdr["period"].setText(
            "—" if not result.cycle_period_s else f"{result.cycle_period_s:.5f} s"
        )
        self.hdr["epoch"].setText(
            f"{result.method}"
            + (f" · {result.hand_fit_rms_deg:.2f}° RMS"
               if result.hand_fit_rms_deg is not None else "")
        )
        self.hdr["cal"].setText("UNCAL (file source)")
        self.hdr["cal"].setStyleSheet("color:#ffd98a;font-size:13px;font-weight:700;")

        median = result.median_offset_ms
        spread = result.spread_us
        parts = []
        if median is not None:
            parts.append(f"<b style='font-size:22px'>{median:+.1f} ms</b> median")
        if spread is not None:
            parts.append(f"spread {spread:.0f} µs")
        parts.append(f"{len(result.measured)}/{result.n_channels} channels locked")
        parts.append(f"{result.n_flashes} flash events")
        if result.event_angle_deg is not None:
            parts.append(
                f"event angle {result.event_angle_deg:+.2f}° ({result.event_angle_source})"
            )
        self.summary.setText(
            " &nbsp;·&nbsp; ".join(parts)
            + "<br><span style='color:#9aa0a6'>Raw, uncalibrated. K_cal cannot be "
              "derived from a file (spec §5.2a) — a file reading 0 ms proves the "
              "decoder correct, not the instrument calibrated.</span>"
        )

        if result.warnings:
            self.warnings.setText("⚠  " + "\n⚠  ".join(result.warnings))
            self.warnings.show()

        if frames is not None and len(frames):
            self.scrub.setEnabled(True)
            self.scrub.setRange(0, len(frames) - 1)
            for b in (self.prev_btn, self.play_btn, self.next_btn):
                b.setEnabled(True)
            self._apply_speed()
            # Open on a flash frame: the most informative frame to land on,
            # since it shows the epoch the whole measurement keys off.
            start = 0
            if result.flash_epochs_s:
                target = int(result.flash_epochs_s[0] * result.fps)
                start = min(range(len(indices)), key=lambda i: abs(indices[i] - target))
            self.scrub.setValue(start)
            self._scrubbed(start)
        self.statusBar().showMessage(f"Analyzed {result.name}")

    def _scrubbed(self, value: int) -> None:
        if self.frames is None or not len(self.frames):
            return
        value = max(0, min(value, len(self.frames) - 1))
        src = self.indices[value] if value < len(self.indices) else 0
        t = src / self.result.fps if self.result else 0.0

        # The tracked hand angle is stored per source frame; the preview is
        # decimated, so map the displayed frame back to its source index.
        angle = None
        if self.result and 0 <= src < len(self.result.hand_angles_deg):
            angle = self.result.hand_angles_deg[src]

        near = ""
        on_flash = False
        if self.result and self.result.flash_epochs_s:
            d = min(abs(t - e) for e in self.result.flash_epochs_s)
            if d < 0.06:
                near = "   ◀ FLASH"
                on_flash = True

        self.video.set_frame(self.frames[value], self.result, angle, on_flash)
        self.frame_label.setText(f"{src} / {self.result.n_frames if self.result else 0}"
                                 f"   {t:7.3f} s{near}")

    def _toggle_overlay(self, on: bool) -> None:
        self.video.show_overlay = on
        self.video.update()

    # ---------------- playback ----------------

    def _step(self, delta: int) -> None:
        """Advance/retreat by one preview frame, stopping playback."""
        if not self.frames_available():
            return
        self._stop_play()
        self.scrub.setValue(
            max(0, min(self.scrub.value() + delta, self.scrub.maximum()))
        )

    def frames_available(self) -> bool:
        return self.frames is not None and len(self.frames) > 0

    def _base_interval_ms(self) -> int:
        """Preview-frame interval for 1x, from the source frame rate."""
        fps = self.result.fps if self.result else 59.94
        stride = 1
        if self.result and len(self.indices) > 1:
            stride = max(1, self.indices[1] - self.indices[0])
        return max(15, int(1000.0 * stride / fps))

    def _apply_speed(self, _text: str = "") -> None:
        factor = {"0.25×": 4.0, "0.5×": 2.0, "1×": 1.0, "2×": 0.5}.get(
            self.speed.currentText(), 1.0
        )
        self._play_timer.setInterval(int(self._base_interval_ms() * factor))

    def _toggle_play(self) -> None:
        if not self.frames_available():
            return
        if self._play_timer.isActive():
            self._stop_play()
        else:
            # Restart from the top if parked at the end.
            if self.scrub.value() >= self.scrub.maximum():
                self.scrub.setValue(0)
            self._apply_speed()
            self._play_timer.start()
            self.play_btn.setText("⏸ Pause")

    def _stop_play(self) -> None:
        if self._play_timer.isActive():
            self._play_timer.stop()
        self.play_btn.setText("▶ Play")

    def _advance_playback(self) -> None:
        nxt = self.scrub.value() + 1
        if nxt > self.scrub.maximum():
            if self.loop_box.isChecked():
                nxt = 0
            else:
                self._stop_play()
                return
        self.scrub.setValue(nxt)


def main() -> int:
    app = QtWidgets.QApplication(sys.argv)
    app.setApplicationName("VALID Analyzer")
    initial = Path(sys.argv[1]) if len(sys.argv) > 1 else None
    win = MainWindow(initial)
    win.show()
    return app.exec()


if __name__ == "__main__":
    raise SystemExit(main())
