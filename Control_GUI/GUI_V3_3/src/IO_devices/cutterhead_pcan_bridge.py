# cutterhead_pcan_bridge.py
#
# Wraps the provided PCAN-based ODrive control system (config.py,
# can_interface.py, commands.py, controller.py, telemetry.py - all
# UNMODIFIED, copied as-is into IO_devices/cutterhead_pcan/) for use
# directly from inside this GUI's process, replacing the H7/MQTT relay
# path for the front cutterhead specifically. Every other subsystem
# (LEDs, conveyor) keeps using the H7/MQTT path untouched. E-STOP uses
# both: the H7 is still told over MQTT, and the cutterhead is stopped
# directly over PCAN by CutterheadPCAN.emergency_stop().
#
# WHY THIS SHAPE:
# main.py (the provided entry point) is a single-process CLI: it opens
# PCAN_USBBUS1, starts a stdin-reading thread that pushes command strings
# ("start", "stop", "speed 5.0", "+", "-") into a shared queue.Queue, and
# runs MotorController.run() forever, which drains that queue every tick.
#
# The GUI doesn't need a stdin thread - GUI buttons ARE the new input
# source. So this bridge does exactly what main.py does, MINUS the stdin
# thread, PLUS pushing the exact same command strings from button
# callbacks instead. controller.py and commands.py needed ZERO changes:
# they already decouple "how a command arrives" from "what it means" via
# that shared queue.
#
# CRITICAL CONSTRAINT (from the provided README): a PCAN adapter only
# allows ONE process to hold the bus open at a time ("exclusive-access
# error"). Once this GUI is running and has called start_loop(), do NOT
# also run `python main.py` separately - only one of them can hold
# PCAN_USBBUS1 at once. monitor.py's UDP telemetry listener is unaffected
# either way (it never touches the bus directly), so running
# `python monitor.py` in a separate terminal alongside the GUI is fine
# and still works exactly as documented.

import os
import queue
import sys
import threading

_PACKAGE_DIR = os.path.dirname(os.path.abspath(__file__))
_CUTTERHEAD_DIR = os.path.join(_PACKAGE_DIR, "cutterhead_pcan")
if _CUTTERHEAD_DIR not in sys.path:
    # The provided files use flat imports (`from config import ...`,
    # `from can_interface import ODriveCAN`), not package-relative ones.
    # Adding their folder to sys.path lets them import each other exactly
    # as written, with no modification to any of the five files.
    sys.path.insert(0, _CUTTERHEAD_DIR)

from can_interface import ODriveCAN          # noqa: E402
from controller import MotorController        # noqa: E402
from commands import command_queue            # noqa: E402
import config as cutterhead_config            # noqa: E402


class CutterheadPCAN:
    """Owns the one PCAN connection for the cutterhead ODrive and the
    MotorController's background run loop. Public methods push command
    strings into the same queue commands.input_thread_fn() would have
    used - this class IS the input source now, just driven by GUI button
    callbacks instead of stdin."""

    def __init__(self, report=print, report_fault=None,
                 open_bus=ODriveCAN, make_controller=MotorController):
        """report(text) receives every connect/reconnect outcome;
        report_fault(text) receives faults (the control loop stopping),
        and defaults to report. open_bus() returns a connected ODriveCAN;
        make_controller(odrive) returns its MotorController. The defaults
        are the real ones - the GUI injects its log/alarm reporters, the
        tests inject fakes, and other projects can reuse the bridge."""
        self._report = report
        self._report_fault = report_fault or report
        self._open_bus = open_bus
        self._make_controller = make_controller
        self.odrive: ODriveCAN | None = None
        self.controller: MotorController | None = None
        self._thread: threading.Thread | None = None
        self._connect_error: str | None = None
        # Why the control loop stopped, if it crashed. Cleared only by a
        # successful reconnect() - a fault never clears by itself.
        self._fault: str | None = None
        # Set by emergency_stop(), cleared only by clear_emergency().
        # While set, start/set_speed/nudge are refused.
        self._estop_latched = False

    def start_loop(self) -> bool:
        """Opens PCAN_USBBUS1, sets both axes idle, and starts
        MotorController.run() on a background thread. Call once, e.g. when
        the Control Panel is first built. Idempotent - safe to call again
        (panel reopened) without opening a second connection or thread."""
        if self.connected:
            return True
        if self._connect_error:
            # Don't retry a PCAN open that already failed (e.g. exclusive-
            # access error from main.py also running) every time the panel
            # is reopened - the operator retries with RECONNECT instead.
            return False
        error = self._open()
        if error:
            self._report(f"[Cutterhead] PCAN connect FAILED on "
                         f"{cutterhead_config.BUS_CHANNEL}: {error}")
            return False
        return True

    def reconnect(self) -> bool:
        """Reopen PCAN after a fault or a failed start-up, without a GUI
        restart. Refused while the control loop is running. Both axes
        come back idle and nothing moves until START; a latched E-STOP
        stays latched until CLEAR. Every attempt and its outcome is
        reported. Returns True only if the cutterhead is connected again."""
        if self.connected:
            self._report("[Cutterhead] RECONNECT refused - already connected "
                         "and the control loop is running.")
            return False

        self._report("[Cutterhead] Reconnecting PCAN...")
        self._close_connection()
        # A START pressed while disconnected must not run by itself once
        # the new control loop starts draining the queue.
        _discard_pending_commands()
        self._fault = None
        self._connect_error = None

        error = self._open()
        if error:
            self._report(f"[Cutterhead] RECONNECT FAILED - {error}")
            return False

        message = "[Cutterhead] Reconnected - both axes idle."
        if self._estop_latched:
            message += " E-STOP is still latched - press CLEAR EMERGENCY before START."
        else:
            message += " Press START to run."
        self._report(message)
        return True

    def _open(self) -> str | None:
        """Open the bus, set both axes idle, and start the control loop
        thread. Returns None on success, or the error text (also kept in
        connect_error). On failure nothing is left open: PCAN-USB allows
        only one open handle, so a leaked bus would make every later
        reconnect fail with an exclusive-access error."""
        odrive = None
        try:
            odrive = self._open_bus()
            odrive.setup_idle()
            controller = self._make_controller(odrive)
        except Exception as error:
            if odrive is not None:
                self._shutdown_quietly(odrive)
            self._connect_error = str(error) or type(error).__name__
            return self._connect_error

        self.odrive, self.controller = odrive, controller
        self._thread = threading.Thread(target=self._run_safely,
                                        args=(odrive, controller), daemon=True)
        self._thread.start()
        return None

    def _close_connection(self):
        """Release the old bus and telemetry socket before reopening.
        Errors are reported but not fatal - the adapter may already be
        gone, which is usually why we are reconnecting."""
        if self.odrive is not None:
            self._shutdown_quietly(self.odrive)
        if self.controller is not None:
            try:
                self.controller.telemetry.close()
            except Exception as error:
                self._report(f"[Cutterhead] Could not close old telemetry socket (ignored): {error}")
        self.odrive = None
        self.controller = None
        self._thread = None

    def _shutdown_quietly(self, odrive):
        try:
            odrive.shutdown()
        except Exception as error:
            self._report(f"[Cutterhead] Could not close old PCAN connection (ignored): {error}")

    def _run_safely(self, odrive, controller):
        """MotorController.run() loops forever and has no built-in
        exception handling of its own (main.py's try/except wraps the
        whole process instead). Since this now runs as a background
        thread inside a long-lived GUI rather than as the whole process,
        an uncaught exception here must not silently kill the thread and
        leave the GUI looking fine while the motors are unreachable -
        attempt a hard stop, record the fault and report it. Nothing
        restarts by itself; the operator uses RECONNECT.

        odrive/controller are passed in rather than read from self, so
        this thread only ever touches the connection it was started on."""
        try:
            controller.run()
        except Exception as error:
            fault = f"control loop stopped: {error}"
            try:
                odrive.hard_stop()
            except Exception as stop_error:
                fault += f" (hard stop also failed: {stop_error})"
            self._fault = fault
            self._report_fault(f"[Cutterhead] FAULT - {fault}")

    @property
    def connected(self) -> bool:
        return self._thread is not None and self._thread.is_alive()

    @property
    def connect_error(self) -> str | None:
        return self._connect_error

    # ---- Command API - mirrors exactly what commands.py's stdin reader
    # would have sent, so controller.py's _handle_command() needs no
    # changes at all. ----

    # start/set_speed/nudge return True if the command was queued, or
    # False if it was refused because the E-STOP is latched, so the GUI
    # can tell the operator. stop() is always accepted.

    def start(self) -> bool:
        if self._estop_latched:
            return False
        command_queue.put("start")
        return True

    def stop(self):
        command_queue.put("stop")

    def set_speed(self, turns_per_sec: float) -> bool:
        if self._estop_latched:
            return False
        command_queue.put(f"speed {turns_per_sec}")
        return True

    def nudge(self, delta: float) -> bool:
        if self._estop_latched:
            return False
        command_queue.put("+" if delta > 0 else "-")
        return True

    # ---- Emergency stop ----

    def emergency_stop(self) -> bool:
        """IMMEDIATE stop: zero velocity, then idle, on both axes, and
        latch so nothing can move the cutterhead until clear_emergency().

        Works directly on the bus, NOT through command_queue: the queued
        "stop" ramps down at RAMP_RATE (35 s from MAX_VELOCITY) and only
        happens if the control loop thread is alive. Adapted from
        ODriveCAN.hard_stop(), but without its 0.5 s of sleeps (this runs
        on the GUI thread) and with idle still attempted if a
        zero-velocity frame fails.

        Returns True only if every frame was sent. The latch is set even
        when it returns False, including when PCAN never connected."""
        self._estop_latched = True
        _discard_pending_commands()      # a START queued just before must not run after

        if self.odrive is None or self.controller is None:
            return False                 # PCAN never opened - nothing could be stopped

        # Stop the control loop commanding motion first. With axes_idle
        # set, its next _update_velocity() sends nothing at all.
        controller = self.controller
        controller.running = False
        controller.target_velocity = 0.0
        controller.current_velocity = 0.0
        controller.idle_when_stopped = False
        controller.axes_idle = True

        all_sent = True
        for node_id in cutterhead_config.NODE_IDS:
            try:
                self.odrive.send_velocity(node_id, 0.0)
            except Exception as error:
                all_sent = False
                print(f"[Cutterhead PCAN] E-STOP: zero velocity to axis {node_id} failed: {error}")
        for node_id in cutterhead_config.NODE_IDS:
            try:
                self.odrive.set_axis_state(node_id, cutterhead_config.AXIS_STATE_IDLE)
            except Exception as error:
                all_sent = False
                print(f"[Cutterhead PCAN] E-STOP: idle to axis {node_id} failed: {error}")
        return all_sent

    def clear_emergency(self):
        """Release the E-STOP latch. Sends nothing and starts nothing -
        the operator must press START again."""
        self._estop_latched = False

    @property
    def estop_latched(self) -> bool:
        return self._estop_latched

    # ---- Live status for the GUI display. These read MotorController's
    # own public attributes directly (in-process, no IPC needed) - see
    # controller.py's __init__ for target_velocity/current_velocity/
    # running/axes_idle. Axis-level position/velocity (from
    # request_encoder_estimates) are intentionally NOT duplicated here:
    # they're only ever computed inside _publish_telemetry() right before
    # being sent over UDP to monitor.py, and re-requesting them
    # independently here would double the CAN traffic for the same data.
    # Run `python monitor.py` in a separate terminal for that detail, per
    # the provided README - it still works unmodified alongside the GUI. ----

    def get_status(self):
        error = self._fault or self._connect_error
        if self.controller is None:
            return {
                "connected": False,
                "error": error,
                "running": False,
                "axes_idle": True,
                "target_velocity": 0.0,
                "current_velocity": 0.0,
            }
        return {
            "connected": self.connected,
            "error": error,
            "running": self.controller.running,
            "axes_idle": self.controller.axes_idle,
            "target_velocity": self.controller.target_velocity,
            "current_velocity": self.controller.current_velocity,
        }


def _discard_pending_commands():
    """Empty command_queue without running anything in it."""
    while True:
        try:
            command_queue.get_nowait()
        except queue.Empty:
            return


# Shared instance - same pattern as get_odrive_controller() /
# get_button_box() elsewhere in this project: created once, reused by
# whichever GUI code needs it.
_cutterhead_pcan: CutterheadPCAN | None = None


def configure_cutterhead_pcan(**kwargs) -> CutterheadPCAN:
    """Create the shared instance with the GUI's reporters (see
    CutterheadPCAN.__init__). Call once at GUI start-up, before anything
    calls get_cutterhead_pcan() - otherwise that already created one
    with the defaults, and the GUI's reporters would silently be lost."""
    global _cutterhead_pcan
    if _cutterhead_pcan is not None:
        raise RuntimeError("cutterhead PCAN bridge already created - "
                           "configure_cutterhead_pcan() must run first")
    _cutterhead_pcan = CutterheadPCAN(**kwargs)
    return _cutterhead_pcan


def get_cutterhead_pcan() -> CutterheadPCAN:
    global _cutterhead_pcan
    if _cutterhead_pcan is None:
        _cutterhead_pcan = CutterheadPCAN()
    return _cutterhead_pcan
