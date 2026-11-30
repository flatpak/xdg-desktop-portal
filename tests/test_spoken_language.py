# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
#
# This file is formatted with Python Black

import fcntl
import os
import signal
import xml.etree.ElementTree as ET
from contextlib import contextmanager
from itertools import count

import dbus
import pytest
from gi.repository import GLib

import tests.xdp_utils as xdp

BUS_NAME = "org.freedesktop.portal.Desktop"
IMPL_BUS_NAME = "org.freedesktop.impl.portal.Test"
DESKTOP_PATH = "/org/freedesktop/portal/desktop"
MOCK_IFACE = "org.freedesktop.impl.portal.Mock"
PORTAL = "experimental.SpokenLanguage1"
USE_CASES = ("speech.transcribe", "speech.synthesize")
INVALID_ARGUMENT = "org.freedesktop.portal.Error.InvalidArgument"
ACCESS_DENIED = "org.freedesktop.DBus.Error.AccessDenied"
REQUIRED_SEALS = fcntl.F_SEAL_GROW | fcntl.F_SEAL_WRITE | fcntl.F_SEAL_SHRINK

_session_tokens = count()


@pytest.fixture
def xdp_overwrite_env():
    return {"XDG_DESKTOP_PORTAL_ENABLE_EXPERIMENTAL": "SpokenLanguage1"}


@pytest.fixture
def required_templates():
    return {"spokenlanguage": {}}


def _plain(value):
    if isinstance(value, dbus.ByteArray):
        return bytes(value)
    if isinstance(value, dict):
        return {_plain(key): _plain(item) for key, item in value.items()}
    if isinstance(value, tuple):
        return tuple(_plain(item) for item in value)
    if isinstance(value, list):
        if str(getattr(value, "signature", "")) == "y":
            return bytes(value)
        return [_plain(item) for item in value]
    if isinstance(value, dbus.Boolean):
        return bool(value)
    if isinstance(value, int):
        return int(value)
    if isinstance(value, float):
        return float(value)
    if isinstance(value, str):
        return str(value)
    return value


def _backend_args(mock_intf, method):
    calls = mock_intf.GetMethodCalls(method)
    assert len(calls) == 1
    return calls[0][1]


def _sender_token(bus):
    return bus.get_unique_name().lstrip(":").replace(".", "_")


def _new_bus():
    return dbus.bus.BusConnection(os.environ["DBUS_SESSION_BUS_ADDRESS"])


def _create_session(
    bus,
    portal,
    use_case,
    *,
    parent_window="",
    instructions="Session instructions",
):
    interface = xdp.get_portal_iface(bus, portal)
    token = f"model_session_{next(_session_tokens)}"
    request = xdp.Request(bus, interface)
    response = request.call(
        "CreateSession",
        parent_window=parent_window,
        use_case=use_case,
        instructions=instructions,
        options={
            "session_handle_token": dbus.String(token, variant_level=1),
        },
    )

    assert response is not None
    assert response.response == 0
    session = xdp.Session.from_response(bus, response)
    return interface, session, request, token


def _close_session(session):
    session.close()
    xdp.wait_for(lambda: session.closed)


@contextmanager
def _record_signals(bus, portal, names, *, backend=False):
    received: dict[str, list[tuple[object, ...]]] = {name: [] for name in names}
    matches = []

    for name in names:

        def on_signal(*args, _name=name):
            received[_name].append(args)

        matches.append(
            bus.add_signal_receiver(
                on_signal,
                signal_name=name,
                dbus_interface=MOCK_IFACE
                if backend
                else f"org.freedesktop.portal.{portal}",
                path=DESKTOP_PATH,
                bus_name=IMPL_BUS_NAME if backend else BUS_NAME,
            )
        )

    try:
        yield received
    finally:
        for match in matches:
            match.remove()


def _payloads(events, request, session):
    assert events
    assert all(
        (str(event[0]), str(event[1])) == (request.handle, str(session.handle))
        for event in events
    )
    return [tuple(_plain(item) for item in event[2:]) for event in events]


def _assert_loading(events, request, session):
    assert _payloads(events, request, session) == [("Loading model",)]


@contextmanager
def _close_when(closable, ready):
    closed = False

    def close_when_ready():
        nonlocal closed
        if not ready():
            return GLib.SOURCE_CONTINUE

        closed = True
        closable.close()
        return GLib.SOURCE_REMOVE

    source_id = GLib.timeout_add(1, close_when_ready)
    try:
        yield
    finally:
        if not closed:
            GLib.source_remove(source_id)


def _backend_called(mock_intf, method):
    return bool(mock_intf.GetMethodCalls(method))


def _new_memfd(name, contents):
    fd = os.memfd_create(name, os.MFD_ALLOW_SEALING)
    os.write(fd, contents)
    os.lseek(fd, 0, os.SEEK_SET)
    return fd


def _assert_sealed_fd(unix_fd, contents):
    fd = unix_fd.take()
    try:
        seals = fcntl.fcntl(fd, fcntl.F_GET_SEALS)
        assert seals & REQUIRED_SEALS == REQUIRED_SEALS
        os.lseek(fd, 0, os.SEEK_SET)
        assert os.read(fd, len(contents) + 1) == contents
    finally:
        os.close(fd)


@contextmanager
def _expect_dbus_error(name):
    with pytest.raises(dbus.exceptions.DBusException) as excinfo:
        yield
    assert excinfo.value.get_dbus_name() == name


class TestSpokenLanguage:
    @pytest.mark.parametrize("xdp_overwrite_env", [{}])
    def test_disabled_without_opt_in(self, portals, dbus_con):
        desktop = xdp.get_xdp_dbus_object(dbus_con)
        xml = desktop.Introspect(dbus_interface="org.freedesktop.DBus.Introspectable")
        assert (
            ET.fromstring(xml).find(
                f"./interface[@name='org.freedesktop.portal.{PORTAL}']"
            )
            is None
        )

    def test_version(self, portals, dbus_con):
        xdp.check_version(dbus_con, PORTAL, 1)

    @pytest.mark.parametrize(
        "xdp_app_info,granted",
        [
            (xdp.AppInfoFlatpak(entitlements_version=1), False),
            (
                xdp.AppInfoFlatpak(
                    entitlements_version=1,
                    entitlements=[
                        "org.freedesktop.portal.experimental.SpokenLanguage1"
                    ],
                ),
                True,
            ),
        ],
        indirect=["xdp_app_info"],
    )
    def test_requires_entitlement(self, portals, dbus_con, granted):
        interface = xdp.get_portal_iface(dbus_con, PORTAL)
        mock_intf = xdp.get_mock_iface(dbus_con)

        if granted:
            availability = interface.GetUseCaseAvailability("speech.transcribe", {})
            assert _plain(availability) == (True, "available", "available")
            assert len(mock_intf.GetMethodCalls("GetUseCaseAvailability")) == 1
        else:
            with _expect_dbus_error("org.freedesktop.portal.Error.NotAllowed"):
                interface.GetUseCaseAvailability("speech.transcribe", {})
            assert mock_intf.GetMethodCalls("GetUseCaseAvailability") == []

    @pytest.mark.parametrize("use_case", USE_CASES)
    def test_supported_availability(self, portals, dbus_con, xdp_app_info, use_case):
        interface = xdp.get_portal_iface(dbus_con, PORTAL)
        mock_intf = xdp.get_mock_iface(dbus_con)

        availability = interface.GetUseCaseAvailability(use_case, {})

        assert _plain(availability) == (True, "available", "available")
        assert _plain(_backend_args(mock_intf, "GetUseCaseAvailability")) == [
            xdp_app_info.app_id,
            use_case,
        ]

    def test_unsupported_availability_is_local(self, portals, dbus_con):
        interface = xdp.get_portal_iface(dbus_con, PORTAL)
        mock_intf = xdp.get_mock_iface(dbus_con)

        availability = interface.GetUseCaseAvailability("speech.unknown", {})

        available, code, reason = _plain(availability)
        assert available is False
        assert code == "unsupported_use_case"
        assert reason
        assert mock_intf.GetMethodCalls("GetUseCaseAvailability") == []

    def test_create_session_rejects_unsupported_use_case(self, portals, dbus_con):
        interface = xdp.get_portal_iface(dbus_con, PORTAL)
        mock_intf = xdp.get_mock_iface(dbus_con)

        with _expect_dbus_error(INVALID_ARGUMENT):
            interface.CreateSession(
                "",
                "speech.unknown",
                "",
                dbus.Dictionary({}, signature="sv"),
            )

        assert mock_intf.GetMethodCalls("CreateSession") == []

    @pytest.mark.parametrize("use_case", USE_CASES)
    def test_create_session_forwarding_and_close(
        self, portals, dbus_con, xdp_app_info, use_case
    ):
        mock_intf = xdp.get_mock_iface(dbus_con)
        parent_window = "x11:1"
        instructions = "Instructions for SpokenLanguage"

        _, session, request, token = _create_session(
            dbus_con,
            PORTAL,
            use_case,
            parent_window=parent_window,
            instructions=instructions,
        )

        expected_session = f"{DESKTOP_PATH}/session/{_sender_token(dbus_con)}/{token}"
        assert str(session.handle) == expected_session
        assert _plain(_backend_args(mock_intf, "CreateSession")) == [
            request.handle,
            expected_session,
            xdp_app_info.app_id,
            parent_window,
            use_case,
            instructions,
        ]

        _close_session(session)
        assert session.closed

    @pytest.mark.parametrize("use_case", USE_CASES)
    def test_prewarm_forwards_loading(self, portals, dbus_con, use_case):
        interface, session, _, _ = _create_session(dbus_con, PORTAL, use_case)
        mock_intf = xdp.get_mock_iface(dbus_con)

        with _record_signals(dbus_con, PORTAL, ("ModelLoading",)) as signals:
            request = xdp.Request(dbus_con, interface)
            response = request.call(
                "Prewarm",
                session_handle=session.handle,
                options={},
            )

        assert response is not None
        assert response.response == 0
        assert _plain(_backend_args(mock_intf, "Prewarm")) == [
            request.handle,
            str(session.handle),
        ]
        _assert_loading(signals["ModelLoading"], request, session)
        _close_session(session)

    def test_session_is_owned_by_calling_connection(self, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, PORTAL, "speech.transcribe"
        )
        mock_intf = xdp.get_mock_iface(dbus_con)
        other_bus = _new_bus()
        other_bus.set_exit_on_disconnect(False)

        try:
            other_interface = xdp.get_portal_iface(other_bus, PORTAL)
            with _expect_dbus_error(ACCESS_DENIED):
                xdp.Request(other_bus, other_interface).call(
                    "Prewarm",
                    session_handle=session.handle,
                    options={},
                )

            other_session = dbus.Interface(
                other_bus.get_object(BUS_NAME, session.handle, introspect=False),
                "org.freedesktop.portal.Session",
            )
            with _expect_dbus_error(ACCESS_DENIED):
                other_session.Close()
        finally:
            other_bus.close()

        assert mock_intf.GetMethodCalls("Prewarm") == []
        response = xdp.Request(dbus_con, interface).call(
            "Prewarm",
            session_handle=session.handle,
            options={},
        )
        assert response is not None
        assert response.response == 0
        _close_session(session)

    def test_owner_disconnect_closes_session(self, portals, dbus_con):
        mock_intf = xdp.get_mock_iface(dbus_con)
        closed = []
        match = dbus_con.add_signal_receiver(
            lambda handle: closed.append(str(handle)),
            signal_name="SessionClosed",
            dbus_interface=MOCK_IFACE,
        )
        owner_bus = _new_bus()
        owner_bus.set_exit_on_disconnect(False)

        try:
            _, session, _, _ = _create_session(owner_bus, PORTAL, "speech.transcribe")
            session_handle = str(session.handle)
            owner_bus.close()
            xdp.wait_for(lambda: session_handle in closed)
        finally:
            match.remove()

        interface = xdp.get_portal_iface(dbus_con, PORTAL)
        with _expect_dbus_error(ACCESS_DENIED):
            xdp.Request(dbus_con, interface).call(
                "Prewarm",
                session_handle=session_handle,
                options={},
            )
        assert mock_intf.GetMethodCalls("Prewarm") == []

    def test_spoken_language_stream_transcribe(self, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, PORTAL, "speech.transcribe"
        )
        mock_intf = xdp.get_mock_iface(dbus_con)
        audio = b"mock f32le audio"

        with _record_signals(
            dbus_con,
            PORTAL,
            ("ModelLoading", "TranscriptionReceived"),
        ) as signals:
            fd = _new_memfd("speech-audio", audio)
            try:
                request = xdp.Request(dbus_con, interface)
                response = request.call(
                    "StreamTranscribe",
                    session_handle=session.handle,
                    audio_fd=dbus.types.UnixFd(fd),
                    options={
                        "source_language_hint": dbus.String("de", variant_level=1),
                        "execution_mode": dbus.String("background", variant_level=1),
                    },
                )
            finally:
                os.close(fd)

        assert response is not None
        assert response.response == 0
        args = _backend_args(mock_intf, "StreamTranscribe")
        assert _plain(args[:2]) == [request.handle, str(session.handle)]
        _assert_sealed_fd(args[2], audio)
        assert _plain(args[3]) == ("de", "background")
        _assert_loading(signals["ModelLoading"], request, session)
        assert _payloads(signals["TranscriptionReceived"], request, session) == [
            ("hello", False),
            ("", True),
        ]
        _close_session(session)

    def test_spoken_language_stream_synthesize(self, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, PORTAL, "speech.synthesize"
        )
        mock_intf = xdp.get_mock_iface(dbus_con)

        with _record_signals(
            dbus_con, PORTAL, ("ModelLoading", "AudioReceived")
        ) as signals:
            request = xdp.Request(dbus_con, interface)
            response = request.call(
                "StreamSynthesize",
                session_handle=session.handle,
                text="Hello.",
                options={
                    "voice_id": dbus.String("voice-1", variant_level=1),
                    "language_hint": dbus.String("en", variant_level=1),
                    "execution_mode": dbus.String("background", variant_level=1),
                },
            )

        assert response is not None
        assert response.response == 0
        assert _plain(_backend_args(mock_intf, "StreamSynthesize")) == [
            request.handle,
            str(session.handle),
            "Hello.",
            ("voice-1", "en", "background"),
        ]
        _assert_loading(signals["ModelLoading"], request, session)
        assert _payloads(signals["AudioReceived"], request, session) == [
            (b"\x01\x00\x02\x00", 24000, 1, "s16le", False),
            (b"\x03\x00\x04\x00", 24000, 1, "s16le", False),
            (b"", 24000, 1, "s16le", True),
        ]
        _close_session(session)

    def test_synthesize_rejects_empty_text(self, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, PORTAL, "speech.synthesize"
        )
        mock_intf = xdp.get_mock_iface(dbus_con)

        with _expect_dbus_error(INVALID_ARGUMENT):
            xdp.Request(dbus_con, interface).call(
                "StreamSynthesize",
                session_handle=session.handle,
                text="",
                options={},
            )

        assert mock_intf.GetMethodCalls("StreamSynthesize") == []
        _close_session(session)

    @pytest.mark.parametrize("use_case", USE_CASES)
    @pytest.mark.parametrize(
        "template_params,expected_response,error_name,error_message",
        (
            pytest.param(
                {"spokenlanguage": {"response": 1}},
                1,
                "org.freedesktop.portal.Error.Cancelled",
                "Cancelled by mock backend",
                id="cancelled",
            ),
            pytest.param(
                {"spokenlanguage": {"response": 2}},
                2,
                "org.freedesktop.portal.Error.Failed",
                "Mock backend error",
                id="failed",
            ),
        ),
    )
    def test_backend_error_response_mapping(
        self,
        portals,
        dbus_con,
        use_case,
        expected_response,
        error_name,
        error_message,
    ):
        interface = xdp.get_portal_iface(dbus_con, PORTAL)
        mock_intf = xdp.get_mock_iface(dbus_con)
        session_closed = []
        match = dbus_con.add_signal_receiver(
            lambda handle: session_closed.append(str(handle)),
            signal_name="SessionClosed",
            dbus_interface=MOCK_IFACE,
        )
        request = xdp.Request(dbus_con, interface)

        try:
            response = request.call(
                "CreateSession",
                parent_window="",
                use_case=use_case,
                instructions="",
                options={
                    "session_handle_token": dbus.String(
                        "error_session", variant_level=1
                    ),
                },
            )
            backend_session = str(_backend_args(mock_intf, "CreateSession")[1])
            xdp.wait_for(lambda: backend_session in session_closed)
        finally:
            match.remove()

        assert response is not None
        assert response.response == expected_response
        assert _plain(response.results) == {
            "error": error_message,
            "error_name": error_name,
        }
        assert "GDBus.Error" not in str(response.results["error"])
        assert error_name not in str(response.results["error"])

    @pytest.mark.parametrize(
        "template_params",
        [{"spokenlanguage": {"expect-close": True}}],
    )
    def test_request_close_during_create_session(self, portals, dbus_con):
        interface = xdp.get_portal_iface(dbus_con, PORTAL)
        mock_intf = xdp.get_mock_iface(dbus_con)
        request_closed = []
        session_closed = []
        request_match = dbus_con.add_signal_receiver(
            lambda handle: request_closed.append(str(handle)),
            signal_name="RequestClosed",
            dbus_interface=MOCK_IFACE,
        )
        session_match = dbus_con.add_signal_receiver(
            lambda handle: session_closed.append(str(handle)),
            signal_name="SessionClosed",
            dbus_interface=MOCK_IFACE,
        )

        request = xdp.Request(dbus_con, interface)
        try:
            with _close_when(
                request, lambda: _backend_called(mock_intf, "CreateSession")
            ):
                response = request.call(
                    "CreateSession",
                    parent_window="",
                    use_case="speech.transcribe",
                    instructions="",
                    options={
                        "session_handle_token": dbus.String(
                            "tentative_session", variant_level=1
                        ),
                    },
                )
            args = _backend_args(mock_intf, "CreateSession")
            backend_session = str(args[1])
            xdp.wait_for(lambda: backend_session in session_closed)
        finally:
            request_match.remove()
            session_match.remove()

        assert response is None
        assert request.response is None
        assert request.closed
        assert request_closed == [request.handle]
        assert session_closed == [backend_session]

    @pytest.mark.parametrize(
        "template_params",
        [{"spokenlanguage": {"expect-close": True}}],
    )
    def test_shutdown_with_inflight_model_call(
        self, portals, dbus_con, xdg_desktop_portal
    ):
        interface = xdp.get_portal_iface(dbus_con, PORTAL)
        mock_intf = xdp.get_mock_iface(dbus_con)

        with _record_signals(
            dbus_con, PORTAL, ("RequestClosed", "SessionClosed"), backend=True
        ) as signals:
            interface.CreateSession(
                "",
                "speech.transcribe",
                "shutdown test",
                dbus.Dictionary(
                    {
                        "handle_token": dbus.String(
                            "shutdown_request", variant_level=1
                        ),
                        "session_handle_token": dbus.String(
                            "shutdown_session", variant_level=1
                        ),
                    },
                    signature="sv",
                ),
                reply_handler=lambda *_args: None,
                error_handler=lambda *_args: None,
            )

            xdp.wait_for(lambda: len(mock_intf.GetMethodCalls("CreateSession")) == 1)
            backend_request, backend_session = _backend_args(
                mock_intf, "CreateSession"
            )[:2]
            assert xdg_desktop_portal.poll() is None

            xdg_desktop_portal.send_signal(signal.SIGHUP)
            xdg_desktop_portal.communicate(timeout=10)

            assert xdg_desktop_portal.returncode == 0
            xdp.wait_for(lambda: signals["RequestClosed"] and signals["SessionClosed"])

        assert signals["RequestClosed"] == [(backend_request,)]
        assert signals["SessionClosed"] == [(backend_session,)]
