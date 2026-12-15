# Copyright (c) 2026-2026, ISIA Lab (UMONS)
# SPDX-License-Identifier: GPL-3.0-only

"""Main window and entry point for the ESP logger desktop application."""

import asyncio
import logging
import time

import numpy as np
import wakepy
from ifch_ui import (
    AsyncStateMainWindow,
    DisconnectedView,
    DownloadView,
    ErrorView,
    InfoView,
    RecordFormView,
    WarningView,
    WidgetFactory,
    run_async_app,
)
from PySide6.QtCore import QSettings, QTimer, Slot
from PySide6.QtWidgets import QFileDialog, QMessageBox

from src import __version__
from src.backend import Backend
from src.views import (
    ConnectionLostView,
    DeviceSelectionView,
    LoggingView,
    LogSelectionView,
    MonitoringView,
    SettingsView,
    SuccessView,
    UIState,
)

ALLOW_SENSOR_CONFIG = False


class MainWindow(AsyncStateMainWindow):
    """Main application window coordinating views and backend commands."""

    restore_main_states = (
        UIState.ERROR,
        UIState.DISCONNECTED,
        UIState.CONNECTION_LOST,
    )

    def __init__(self, loop):
        super().__init__(
            title="iFCH Holter Control",
            version=__version__,
            settings=QSettings("UMONS", "iFCH-logger"),
            settings_view=SettingsView(on_output_dir_selected=self.select_output_dir),
        )

        # Create all views
        self.error_view = ErrorView()
        self.disconnected_view = DisconnectedView(
            "Please connect your iFCH device via USB",
            "Waiting for iFCH device...",
        )
        self.info_view = InfoView()
        self.device_selection_view = DeviceSelectionView()
        self.logging_view = LoggingView()
        self.monitoring_view = MonitoringView()
        self.form_view = RecordFormView(on_output_dir_selected=self.select_output_dir)
        self.warning_view = WarningView()
        self.success_view = SuccessView()
        self.download_view = DownloadView()
        self.connection_lost_view = ConnectionLostView()
        self.log_selection_view = LogSelectionView()
        self._firmware_success = False

        # Add views to stack
        self._register_state(UIState.ERROR, self.error_view)
        self._register_state(UIState.DISCONNECTED, self.disconnected_view)
        self._register_state(UIState.INFO, self.info_view)
        self.register_state_alias(UIState.SCANNING, UIState.INFO)
        self._register_state(
            UIState.DEVICE_SELECTION, self.device_selection_view, self._enter_device_selection_state
        )
        self._register_state(UIState.LOGGING, self.logging_view, self._enter_logging_state)
        self._register_state(UIState.MONITORING, self.monitoring_view, self._enter_monitoring_state)
        self._register_state(UIState.FORM, self.form_view, self._enter_form_state)
        self._register_state(UIState.WARNING, self.warning_view, self._enter_warning_state)
        self._register_state(UIState.SUCCESS, self.success_view)
        self._register_state(UIState.DOWNLOAD, self.download_view, self._enter_download_state)
        self._register_state(UIState.CONNECTION_LOST, self.connection_lost_view)
        self._register_state(UIState.LOG_SELECTION, self.log_selection_view)

        # Connect signals
        self.logging_view.stop_button.clicked.connect(self.handle_stop_logging)
        self.monitoring_view.start_button.clicked.connect(self.handle_start_logging)
        self.monitoring_view.switch_button.clicked.connect(self.handle_device_switch)
        self.device_selection_view.connect_button.clicked.connect(self.handle_device_connect)
        self.device_selection_view.refresh_button.clicked.connect(self.handle_device_refresh)
        self.error_view.ok_button.clicked.connect(self.handle_error_ok)
        self.form_view.save_button.clicked.connect(self.handle_form_save)
        self.warning_view.cancel_button.clicked.connect(self.handle_error_ok)
        self.warning_view.ok_button.clicked.connect(self.handle_warning_ok)

        self.success_view.ok_button.clicked.connect(self.handle_success_ok)

        if not ALLOW_SENSOR_CONFIG:
            self.settings_view.set_sensor_selection_enabled(False)
            self.settings_view.sensor_lock_message.setText("Cannot be modified in this program.")
        self.settings_view.logs_button.clicked.connect(self.handle_browse_logs)
        self.settings_view.firmware_button.clicked.connect(self.handle_update_firmware)
        self.log_selection_view.cancel_button.clicked.connect(self.handle_cancel_manual)
        self.log_selection_view.download_button.clicked.connect(self.handle_select_log)

        # Load settings
        self.update_settings()

        # Timer to update the live plot (only active in monitoring view)
        self.plot_timer = QTimer(self)
        self.plot_timer.timeout.connect(self.poll_ecg_data)
        self.plot_timer.start(30)

        # Non UI related stuff
        self.backend = Backend(self)
        self._tasks.append(loop.create_task(self.backend.run()))

        # Set initial state
        self.set_state(UIState.DISCONNECTED)

    def _enter_device_selection_state(self):
        self.device_selection_view.connect_button.setEnabled(True)
        self.device_selection_view.refresh_button.setEnabled(True)

    def _enter_logging_state(self):
        self.logging_view.stop_button.setEnabled(True)

    def _enter_monitoring_state(self):
        self.reset_graph()
        self.monitoring_view.start_button.setEnabled(True)
        self.monitoring_view.switch_button.setEnabled(True)

    def _enter_form_state(self):
        self.form_view.clear()
        self.form_view.save_button.setEnabled(False)
        self.form_view.name_input.setEnabled(True)
        self.form_view.notes_input.setEnabled(True)

    def _enter_warning_state(self):
        self.warning_view.ok_button.setEnabled(True)

    def _enter_download_state(self):
        self.download_view.progress_bar.setValue(0)

    def before_show_settings(self):
        """Refresh the manual-download action before opening settings."""
        self.update_log_button()

    def set_state(self, new_state):
        super().set_state(new_state)
        if hasattr(self, "backend"):
            self.update_firmware_button()

    def update_firmware_button(self):
        self.update_log_button()

    @Slot()
    def handle_update_firmware(self):
        if not self.backend.reserve_firmware_update():
            return
        dialog = WidgetFactory.create_message_box(
            "Update firmware",
            "Update iFCH firmware?\n\n"
            "You will be prompted to select a firmware image file (.bin) to upload.\n"
            "Do not disconnect the device or close the application during the update.",
            parent=self,
            confirm_text="Continue",
        )
        if dialog.exec() != QMessageBox.StandardButton.Ignore:
            if self.backend.firmware_update_pending:
                self.backend.cancel_firmware_update()
            return
        if not self.backend.firmware_update_pending:
            return

        filename, _ = QFileDialog.getOpenFileName(
            self, "Select application firmware", "", "Firmware images (*.bin)"
        )
        if not filename:
            if self.backend.firmware_update_pending:
                self.backend.cancel_firmware_update()
            return
        if not self.backend.firmware_update_pending:
            return

        if not self.backend.start_firmware_update(filename):
            self.show_firmware_result("The device is no longer available for an update.")
            return

        self.show_main_view()
        self.update_info_status("Updating firmware", "Waiting for device to be ready")
        self.set_state(UIState.INFO)

    def show_firmware_result(self, error: str | None):
        self.show_main_view()
        if error:
            self._firmware_success = False
            self.update_error_status(
                "Firmware update failed", f"{error}\n\nReconnect the device and retry."
            )
            self.set_state(UIState.ERROR)
        else:
            self._firmware_success = True
            self.update_success_status("Firmware updated", "Firmware updated successfully.")
            self.success_view.ok_button.setText("Continue")
            self.set_state(UIState.SUCCESS)

    @Slot()
    def handle_success_ok(self):
        if self._firmware_success:
            self._firmware_success = False
            self.success_view.ok_button.setText("Close")
            self.handle_error_ok()
        else:
            self.close()

    def update_log_button(self):
        """Enable the advanced action only in known idle device states."""
        enabled = self.backend.firmware_update_available()
        self.settings_view.logs_button.setEnabled(enabled)
        self.settings_view.firmware_button.setEnabled(enabled)

    @Slot()
    def handle_browse_logs(self):
        self.settings_stack.setCurrentIndex(1)
        self.update_info_status("Manual download", "Waiting for device to be ready")
        self.set_state(UIState.INFO)
        asyncio.create_task(self.backend.browse_logs())

    @Slot()
    def handle_cancel_manual(self):
        self.log_selection_view.cancel_button.setEnabled(False)
        self.log_selection_view.download_button.setEnabled(False)
        asyncio.create_task(self.backend.disconnect())

    @Slot()
    def handle_select_log(self):
        selected = self.log_selection_view.selected_log()
        if selected:
            self.log_selection_view.cancel_button.setEnabled(False)
            self.log_selection_view.download_button.setEnabled(False)
            asyncio.create_task(self.backend.select_manual_log(selected))

    @Slot()
    def handle_error_ok(self):
        """Handle OK button in error view"""
        self.set_state(UIState.DISCONNECTED)
        asyncio.create_task(self.backend.disconnect())

    @Slot()
    def handle_device_connect(self):
        """Handle device selection and connection"""
        selected_device = self.device_selection_view.get_selected_device()
        if selected_device:
            self.device_selection_view.connect_button.setEnabled(False)
            self.device_selection_view.refresh_button.setEnabled(False)
            asyncio.create_task(self.backend.connect_to_device(selected_device))

    @Slot()
    def handle_device_refresh(self):
        """Handle refresh devices button"""
        self.device_selection_view.connect_button.setEnabled(False)
        self.device_selection_view.refresh_button.setEnabled(False)
        asyncio.create_task(self.backend.refresh_devices())

    @Slot()
    def handle_device_switch(self):
        """Handle refresh devices button"""
        self.monitoring_view.switch_button.setEnabled(False)
        self.monitoring_view.start_button.setEnabled(False)
        asyncio.create_task(self.backend.disconnect())

    @Slot()
    def handle_start_logging(self):
        """Handle start logging button"""
        self.monitoring_view.switch_button.setEnabled(False)
        self.monitoring_view.start_button.setEnabled(False)
        asyncio.create_task(self.backend.start_logging())

    @Slot()
    def handle_stop_logging(self):
        """Handle stop logging button"""
        self.logging_view.stop_button.setEnabled(False)
        asyncio.create_task(self.backend.stop_logging())

    @Slot()
    def handle_form_save(self):
        """Handle save form button"""
        self.form_view.save_button.setEnabled(False)
        self.form_view.name_input.setEnabled(False)
        self.form_view.notes_input.setEnabled(False)
        form_data = self.form_view.get_data()
        asyncio.create_task(self.backend.save_record(form_data))

    @Slot()
    def handle_warning_ok(self):
        """Handle OK button in warning view"""
        self.warning_view.ok_button.setEnabled(False)
        if self._warning_ok_cb:
            asyncio.create_task(self._warning_ok_cb())
        else:
            asyncio.create_task(self.backend.disconnect())

    @Slot()
    def poll_ecg_data(self):
        """Refresh the live ECG plot from buffered backend samples."""
        # Only update plot if we're in monitoring view
        if (
            self.current_state != UIState.MONITORING
            or self.backend.device is None
            or len(self.backend.ecg_data) == 0
        ):
            return

        t = time.time()

        ecg_data = np.asarray(self.backend.ecg_data)

        if len(ecg_data) != 0:
            x_time = ecg_data[:, 0] / 1000 - t
            y_ecg = ecg_data[:, 1]
            self.monitoring_view.series.replaceNp(x_time.astype(float), y_ecg.astype(float))

            maxY = np.max(np.abs(y_ecg))
            self.monitoring_view.axis_y.setRange(-maxY, maxY)

    def reset_graph(self):
        """Clear currently displayed ECG data from the monitoring chart."""
        self.monitoring_view.series.clear()

    def update_disconnected_status(self, status):
        """Update disconnected page status text."""
        self.disconnected_view.status_label.setText(status)

    def show_main_view(self):
        self.show_main_content()

    def show_device_selection(self):
        """Populate and display the device selection page."""
        self.device_selection_view.set_devices(self.backend.available_devices)
        self.set_state(UIState.DEVICE_SELECTION)

    def update_device_info(self, **kwargs):
        """Update monitoring info fields using keyword values."""
        for key in self.monitoring_view.fields.keys():
            if key in kwargs:
                self.monitoring_view.fields[key].setText(kwargs[key])

    def close_warning_message(self):
        if self.backend and self.backend.ending_record:
            return "Data could be lost if closing now!"
        return None

    def allow_blocked_close(self):
        self.backend.ending_record = False

    def shutdown_state(self):
        return UIState.INFO

    def closeEvent(self, event):
        if hasattr(self, "backend") and self.backend.firmware_update_pending:
            event.ignore()
            return
        super().closeEvent(event)


# ----------------------------------------------------------------------
@wakepy.keep.presenting()
def main():
    logging.basicConfig(level=logging.INFO)
    run_async_app(MainWindow)


if __name__ == "__main__":
    main()
