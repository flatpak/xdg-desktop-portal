# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
#
# This file is formatted with Python Black

import fcntl
import json
import os
import signal
import socket
import threading
import xml.etree.ElementTree as ET
from contextlib import contextmanager
from itertools import count

import dbus
import pytest
from gi.repository import GLib

import tests.xdp_utils as xdp
from tests.model_daemon import ModelDaemon

BUS_NAME = "org.freedesktop.portal.Desktop"
DESKTOP_PATH = "/org/freedesktop/portal/desktop"
INVALID_ARGUMENT = "org.freedesktop.portal.Error.InvalidArgument"
ACCESS_DENIED = "org.freedesktop.DBus.Error.AccessDenied"
REQUIRED_SEALS = fcntl.F_SEAL_GROW | fcntl.F_SEAL_WRITE | fcntl.F_SEAL_SHRINK

SPOKEN_LANGUAGE = "experimental.SpokenLanguage1"
USE_CASES = ("speech.transcribe", "speech.translate", "speech.synthesize")

_session_tokens = count()


@pytest.fixture
def xdp_overwrite_env(create_test_dirs, request):
    return {
        "XDG_DESKTOP_PORTAL_ENABLE_EXPERIMENTAL": getattr(
            request, "param", "SpokenLanguage1"
        ),
        "AILERON_RUNTIME_DIR": os.environ["XDG_RUNTIME_DIR"],
    }


@pytest.fixture
def daemon(create_test_dirs):
    path = os.path.join(os.environ["XDG_RUNTIME_DIR"], "aileron.socket")
    with ModelDaemon(path) as server:
        thread = threading.Thread(
            target=server.serve_forever, kwargs={"poll_interval": 0.02}
        )
        thread.start()
        try:
            yield server
        finally:
            server.release.set()
            server.shutdown()
            thread.join()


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
    session.close(wait_for_impl=False)


@contextmanager
def _record_signals(bus, portal, names):
    received: dict[str, list[tuple[object, ...]]] = {name: [] for name in names}
    matches = []

    for name in names:

        def on_signal(*args, _name=name):
            received[_name].append(args)

        matches.append(
            bus.add_signal_receiver(
                on_signal,
                signal_name=name,
                dbus_interface=f"org.freedesktop.portal.{portal}",
                path=DESKTOP_PATH,
                bus_name=BUS_NAME,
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
    assert _payloads(events, request, session) == [("preparing model",)]


@contextmanager
def _close_when(closable, ready, *, wait_for_impl=False):
    closed = False

    def close_when_ready():
        nonlocal closed
        if not ready():
            return GLib.SOURCE_CONTINUE

        closed = True
        closable.close(wait_for_impl=wait_for_impl)
        return GLib.SOURCE_REMOVE

    source_id = GLib.timeout_add(1, close_when_ready)
    try:
        yield
    finally:
        if not closed:
            GLib.source_remove(source_id)


def _new_memfd(name, contents):
    fd = os.memfd_create(name, os.MFD_ALLOW_SEALING)
    os.write(fd, contents)
    os.lseek(fd, 0, os.SEEK_SET)
    return fd


def _assert_media(daemon, contents):
    assert len(daemon.media) == 1
    data, seals = daemon.media[0]
    assert data == contents
    assert seals & REQUIRED_SEALS == REQUIRED_SEALS


@contextmanager
def _expect_dbus_error(name):
    with pytest.raises(dbus.exceptions.DBusException) as excinfo:
        yield
    assert excinfo.value.get_dbus_name() == name


def _call_as_session_owner(portal, request, method, **kwargs):
    other = _new_bus()
    try:
        foreign = xdp.get_portal_iface(other, portal)
        with _expect_dbus_error(ACCESS_DENIED):
            getattr(foreign, method)(*kwargs.values())
    finally:
        other.close()
    return request.call(method, **kwargs)


class TestSpokenLanguage:
    @pytest.mark.parametrize("xdp_overwrite_env", [""], indirect=True)
    def test_disabled_without_opt_in(self, portals, dbus_con):
        desktop = xdp.get_xdp_dbus_object(dbus_con)
        xml = desktop.Introspect(dbus_interface="org.freedesktop.DBus.Introspectable")
        assert (
            ET.fromstring(xml).find(
                f"./interface[@name='org.freedesktop.portal.{SPOKEN_LANGUAGE}']"
            )
            is None
        )

    def test_version(self, portals, dbus_con):
        xdp.check_version(dbus_con, SPOKEN_LANGUAGE, 2)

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
    def test_requires_entitlement(self, daemon, portals, dbus_con, granted):
        interface = xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE)

        if granted:
            availability = interface.GetUseCaseAvailability("speech.transcribe", {})
            assert _plain(availability) == (True, "available", "available")
            assert len(daemon.calls["GetUseCaseAvailability"]) == 1
        else:
            with _expect_dbus_error("org.freedesktop.portal.Error.NotAllowed"):
                interface.GetUseCaseAvailability("speech.transcribe", {})
            assert daemon.calls["GetUseCaseAvailability"] == []

    def test_cancel_before_daemon_opens_media(self, daemon, portals, dbus_con):
        speech, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        speech, other, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )
        daemon.method_to_stall_on_arrival = "StreamTranscribe"
        contents = b"first request's immutable media"
        fd = _new_memfd("slow-reader", contents)
        request = xdp.Request(dbus_con, speech)
        try:
            with _close_when(request, lambda: bool(daemon.calls["StreamTranscribe"])):
                response = request.call(
                    "StreamTranscribe",
                    session_handle=session.handle,
                    audio_fd=dbus.types.UnixFd(fd),
                    options={},
                )
            assert response is None
        finally:
            os.close(fd)
        xdp.wait_for(
            lambda: (
                daemon.calls["CancelRequest"]
                == [{"session_id": "private-id", "request_number": 1}]
            )
        )
        response = xdp.Request(dbus_con, speech).call(
            "StreamSynthesize",
            session_handle=other.handle,
            text="another session",
            options={},
        )
        assert response is not None
        assert response.response == 0
        daemon.release.set()
        xdp.wait_for(lambda: bool(daemon.media))
        _assert_media(daemon, contents)

    def test_cancel_at_media_capacity(self, daemon, portals, dbus_con):
        speech = xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE)
        sessions = [
            _create_session(dbus_con, SPOKEN_LANGUAGE, "speech.transcribe")[1]
            for _ in range(16)
        ]
        speech, other, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )
        daemon.method_to_stall_on_arrival = "StreamTranscribe"
        fd = _new_memfd("saturated", b"audio")
        try:
            handles = [
                speech.StreamTranscribe(session.handle, dbus.types.UnixFd(fd), {})
                for session in sessions
            ]
            xdp.wait_for(lambda: len(daemon.calls["StreamTranscribe"]) == 16)
            dbus_con.get_object(BUS_NAME, handles[0]).Close(
                dbus_interface="org.freedesktop.portal.Request"
            )
            xdp.wait_for(lambda: bool(daemon.calls["CancelRequest"]))
            response = xdp.Request(dbus_con, speech).call(
                "StreamSynthesize",
                session_handle=other.handle,
                text="available",
                options={},
            )
            assert response is not None
            assert response.response == 0
        finally:
            daemon.release.set()
            os.close(fd)
        xdp.wait_for(lambda: len(daemon.media) == 16)

    def test_queued_media_bound(self, daemon, portals, dbus_con):
        speech, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        daemon.method_to_stall_on_arrival = "StreamTranscribe"
        fd = _new_memfd("queued", bytes(4))
        try:
            for _ in range(16):
                speech.StreamTranscribe(session.handle, dbus.types.UnixFd(fd), {})
            response = xdp.Request(dbus_con, speech).call(
                "StreamTranscribe",
                session_handle=session.handle,
                audio_fd=dbus.types.UnixFd(fd),
                options={},
            )
            assert response is not None
            assert response.response == 2
            assert response.results["error_name"] == "org.freedesktop.DBus.Error.Failed"
            assert len(daemon.calls["StreamTranscribe"]) == 1
            batch = xdp.Request(dbus_con, speech).call(
                "StreamTranscribeClips",
                session_handle=session.handle,
                audio_fds=dbus.Array([dbus.types.UnixFd(fd)], signature="h"),
                options={},
            )
            assert batch is not None
            assert batch.results["error_name"] == "org.freedesktop.portal.Error.Failed"
            assert batch.results["error"] == "Transcription failed"
            daemon.release.set()
            xdp.wait_for(lambda: len(daemon.media) == 16)
        finally:
            os.close(fd)

    @pytest.mark.parametrize("size", [0, 3, 32 * 1024 * 1024 + 4])
    def test_clip_lengths_checked_before_dispatch(
        self, daemon, portals, dbus_con, size
    ):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        fd = os.memfd_create("clip", os.MFD_ALLOW_SEALING)
        try:
            os.ftruncate(fd, size)
            with _expect_dbus_error("org.freedesktop.portal.Error.InvalidArgument"):
                xdp.Request(dbus_con, interface).call(
                    "StreamTranscribeClips",
                    session_handle=session.handle,
                    audio_fds=dbus.Array(
                        [dbus.types.UnixFd(fd), dbus.types.UnixFd(fd)], signature="h"
                    ),
                    options={},
                )
            assert not daemon.calls["StreamTranscribeClips"]
        finally:
            os.close(fd)
            _close_session(session)

    @pytest.mark.parametrize("kind", ["SafetyRefusal", "ContextWindowExceeded"])
    def test_clip_error_preserves_type_without_backend_reason(
        self, daemon, portals, dbus_con, kind
    ):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        fd = _new_memfd("clip", bytes(4))
        daemon.failure = {
            "error": f"aileron.Inference.{kind}",
            "parameters": {"reason": "clip 0: private runtime diagnostic"},
        }
        try:
            response = xdp.Request(dbus_con, interface).call(
                "StreamTranscribeClips",
                session_handle=session.handle,
                audio_fds=dbus.Array([dbus.types.UnixFd(fd)], signature="h"),
                options={},
            )
            assert response is not None
            assert (
                response.results["error_name"] == f"org.freedesktop.portal.Error.{kind}"
            )
            assert response.results["error"].startswith("clip 0:")
            assert "private" not in response.results["error"]
        finally:
            daemon.failure = None
            os.close(fd)
            _close_session(session)

    def test_independent_clip_results(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        request = xdp.Request(dbus_con, interface)
        fd = _new_memfd("clip", bytes(64))
        try:
            with _record_signals(
                dbus_con,
                SPOKEN_LANGUAGE,
                ["ClipTranscriptionReceived", "TranscriptionReceived"],
            ) as events:
                response = request.call(
                    "StreamTranscribeClips",
                    session_handle=session.handle,
                    audio_fds=dbus.Array(
                        [dbus.types.UnixFd(fd), dbus.types.UnixFd(fd)], signature="h"
                    ),
                    options={},
                )
                assert response is not None
                assert response.response == 0
                assert _payloads(
                    events["ClipTranscriptionReceived"], request, session
                ) == [(0, "hello", False), (0, " world", True), (1, "", True)]
                assert not events["TranscriptionReceived"]
            assert [data for data, _ in daemon.media] == [bytes(64), bytes(64)]
        finally:
            os.close(fd)
        _close_session(session)

    def test_session_close_cancels_clip_batch(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        daemon.method_to_stall_on_arrival = "StreamTranscribeClips"
        fd = _new_memfd("pending", bytes(4))
        try:
            with _close_when(
                session, lambda: bool(daemon.calls["StreamTranscribeClips"])
            ):
                response = xdp.Request(dbus_con, interface).call(
                    "StreamTranscribeClips",
                    session_handle=session.handle,
                    audio_fds=dbus.Array([dbus.types.UnixFd(fd)], signature="h"),
                    options={},
                )
            assert response is not None
            assert response.response == 1
            assert (
                response.results["error_name"]
                == "org.freedesktop.portal.Error.Cancelled"
            )
        finally:
            daemon.release.set()
            os.close(fd)

    def test_prewarm_overload(self, daemon, portals, dbus_con):
        sessions = [
            _create_session(dbus_con, SPOKEN_LANGUAGE, "speech.synthesize")[1]
            for _ in range(4)
        ]
        speech = xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE)
        daemon.method_to_stall_on_arrival = "Prewarm"
        for session in sessions:
            speech.Prewarm(session.handle, {})
        xdp.wait_for(lambda: len(daemon.calls["Prewarm"]) == 4)
        response = xdp.Request(dbus_con, speech).call(
            "Prewarm", session_handle=session.handle, options={}
        )
        assert response is not None
        assert response.response == 2
        assert response.results["error_name"] == "org.freedesktop.DBus.Error.Failed"
        assert "aileron.Inference.ModelUnavailable" in response.results["error"]

    @pytest.mark.parametrize(
        "changed",
        [
            {"channels": 2},
            {"audio_base64": "AA=="},
            {"channels": 1.5},
            {"sample_format": 42},
            {"sample_rate": 24000.1},
        ],
    )
    def test_invalid_synthesis_chunk(self, daemon, portals, dbus_con, changed):
        speech, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )
        replies = daemon.replies

        def invalid_chunk(method, params):
            for index, reply in enumerate(replies(method, params)):
                if method == "StreamSynthesize" and index == 1:
                    reply["chunk"].update(changed)
                yield reply

        daemon.replies = invalid_chunk
        response = xdp.Request(dbus_con, speech).call(
            "StreamSynthesize", session_handle=session.handle, text="audio", options={}
        )
        assert response is not None
        assert response.response == 2
        assert response.results["error_name"] == "org.freedesktop.DBus.Error.Failed"
        assert "aileron.Inference.GenerationFailed" in response.results["error"]
        response = xdp.Request(dbus_con, speech).call(
            "Prewarm", session_handle=session.handle, options={}
        )
        assert response is not None
        assert response.response == 0

    def test_overlapping_synthesis_error(self, daemon, portals, dbus_con):
        speech, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )
        daemon.method_to_stall_on_arrival = "StreamSynthesize"
        speech.StreamSynthesize(session.handle, "first", {})
        xdp.wait_for(lambda: bool(daemon.calls["StreamSynthesize"]))
        response = xdp.Request(dbus_con, speech).call(
            "StreamSynthesize", session_handle=session.handle, text="second", options={}
        )
        assert response is not None
        assert response.response == 2
        assert response.results["error_name"] == "org.freedesktop.DBus.Error.Failed"
        assert "aileron.Inference.InvalidInput" in response.results["error"]

    def test_private_session_id_not_in_errors(self, daemon, portals, dbus_con):
        speech, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )
        daemon.failure = {
            "error": "aileron.Inference.SessionNotFound",
            "parameters": {"session_id": "private-id"},
        }
        response = xdp.Request(dbus_con, speech).call(
            "Prewarm", session_handle=session.handle, options={}
        )
        assert response is not None
        assert response.response == 2
        assert response.results["error_name"] == "org.freedesktop.DBus.Error.Failed"
        assert "aileron.Inference.SessionNotFound" in response.results["error"]
        assert "private-id" not in str(response.results)

    @pytest.mark.parametrize("use_case", USE_CASES)
    def test_availability_uses_daemon_socket(self, portals, dbus_con, use_case):
        interface = xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE)
        with _expect_dbus_error("org.freedesktop.DBus.Error.Failed"):
            interface.GetUseCaseAvailability(use_case, {})
        path = os.path.join(os.environ["XDG_RUNTIME_DIR"], "aileron.socket")
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
            listener.bind(path)
            listener.listen()
            listener.settimeout(4)
            calls = []

            def serve():
                for frames in (
                    [b'{"parameters":'],
                    [b'{"error":"aileron.Inference.ModelUnavailable"}\0'],
                    [b"invalid json\0"],
                    [
                        b'{"parameters":{"availability":{"is_available":true,',
                        b'"code":"available","reason":"socket reply"}}}\0',
                    ],
                ):
                    conn, _ = listener.accept()
                    with conn:
                        conn.settimeout(4)
                        data = bytearray()
                        while not data.endswith(b"\0"):
                            chunk = conn.recv(4096)
                            if not chunk:
                                return
                            data.extend(chunk)
                        calls.append(json.loads(data[:-1]))
                        for frame in frames:
                            conn.sendall(frame)

            worker = threading.Thread(target=serve)
            worker.start()
            try:
                with _expect_dbus_error("org.freedesktop.DBus.Error.Failed"):
                    interface.GetUseCaseAvailability(use_case, {})
                with _expect_dbus_error("org.freedesktop.DBus.Error.Failed"):
                    interface.GetUseCaseAvailability(use_case, {})
                response = xdp.Request(dbus_con, interface).call(
                    "CreateSession",
                    parent_window="",
                    use_case=use_case,
                    instructions="",
                    options={},
                )
                assert response is not None
                assert response.response == 2
                assert (
                    response.results["error_name"]
                    == "org.freedesktop.DBus.Error.Failed"
                )
                assert tuple(interface.GetUseCaseAvailability(use_case, {})) == (
                    True,
                    "available",
                    "socket reply",
                )
            finally:
                worker.join()
                os.unlink(path)
            assert calls[0]["method"] == "aileron.Inference.GetUseCaseAvailability"
            assert calls[0]["parameters"]["use_case"] == use_case

    @pytest.mark.parametrize(
        "required_templates,decision,expected",
        [
            (
                {
                    "access": {
                        "results": {
                            "choices": dbus.Array([("allow", "true")], signature="(ss)")
                        }
                    }
                },
                True,
                0,
            ),
            ({"access": {"results": {"allow": "false"}}}, False, 2),
            ({"access": {"response": 1}}, None, 1),
            ({"access": {"response": 2}}, None, 1),
            ({"access": {}}, None, 2),
            ({}, None, 2),
        ],
    )
    @pytest.mark.parametrize("use_case", USE_CASES)
    def test_prompt_decision(
        self,
        daemon,
        portals,
        dbus_con,
        xdp_app_info,
        required_templates,
        decision,
        use_case,
        expected,
    ):
        daemon.prompt = True
        response = xdp.Request(
            dbus_con, xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE)
        ).call(
            "CreateSession",
            parent_window="wayland:test-parent",
            use_case=use_case,
            instructions="",
            options={},
        )
        assert response is not None
        assert response.response == expected
        if required_templates:
            ((_, args),) = xdp.get_mock_iface(dbus_con).GetMethodCalls("AccessDialog")
            assert args[1:3] == [xdp_app_info.app_id, "wayland:test-parent"]
            assert use_case.split(".")[1] in args[4]
            assert args[6]["choices"] == [("allow", "Allow access", [], "false")]
        if decision is False:
            assert response.results["error_name"] == ACCESS_DENIED
        writes = daemon.calls["SetAppPermission"]
        if decision is not None:
            assert [write["capability"] for write in writes] == [use_case]
            assert [write["allowed"] for write in writes] == [decision]
        else:
            assert not writes
        assert len(daemon.calls["CreateSession"]) == (2 if decision else 1)

    @pytest.mark.parametrize(
        "required_templates",
        [{"access": {"close-first": True, "results": {"allow": "true"}}}],
    )
    def test_closed_prompt_owner_leaves_waiter_usable(self, daemon, portals, dbus_con):
        daemon.prompt = True
        mock = xdp.get_mock_iface(dbus_con)
        interface = xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE)
        owner = xdp.Request(dbus_con, interface)
        interface.CreateSession(
            "", "speech.transcribe", "", {"handle_token": owner.handle_token}
        )
        xdp.wait_for(
            lambda: mock.GetMethodCalls("AccessDialog") or owner.response is not None
        )
        assert mock.GetMethodCalls("AccessDialog")
        with _close_when(
            owner, lambda: len(daemon.calls["CreateSession"]) == 2, wait_for_impl=True
        ):
            _, waiter, _, _ = _create_session(
                dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
            )
        xdp.wait_for(lambda: owner.closed)
        assert len(daemon.calls["SetAppPermission"]) == 1
        assert daemon.calls["SetAppPermission"][0]["allowed"]
        _close_session(waiter)

    @pytest.mark.parametrize("use_case", USE_CASES)
    def test_supported_availability(
        self, daemon, portals, dbus_con, xdp_app_info, use_case
    ):
        interface = xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE)

        availability = interface.GetUseCaseAvailability(use_case, {})

        assert _plain(availability) == (True, "available", "available")
        assert daemon.calls["GetUseCaseAvailability"] == [
            {"app_id": xdp_app_info.app_id, "use_case": use_case}
        ]

    def test_unsupported_availability_is_local(self, daemon, portals, dbus_con):
        interface = xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE)

        availability = interface.GetUseCaseAvailability("speech.unknown", {})

        available, code, reason = _plain(availability)
        assert available is False
        assert code == "unsupported_use_case"
        assert reason
        assert not daemon.calls.get("GetUseCaseAvailability")

    def test_create_session_rejects_unsupported_use_case(
        self, daemon, portals, dbus_con
    ):
        interface = xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE)

        with _expect_dbus_error(INVALID_ARGUMENT):
            interface.CreateSession(
                "",
                "speech.unknown",
                "",
                dbus.Dictionary({}, signature="sv"),
            )

        assert not daemon.calls.get("CreateSession")

    @pytest.mark.parametrize("use_case", USE_CASES)
    def test_create_session_forwarding_and_close(
        self, daemon, portals, dbus_con, xdp_app_info, use_case
    ):
        parent_window = "x11:1"
        instructions = f"Instructions for {SPOKEN_LANGUAGE}"

        _, session, _, token = _create_session(
            dbus_con,
            SPOKEN_LANGUAGE,
            use_case,
            parent_window=parent_window,
            instructions=instructions,
        )

        expected_session = f"{DESKTOP_PATH}/session/{_sender_token(dbus_con)}/{token}"
        assert str(session.handle) == expected_session
        assert daemon.calls["CreateSession"] == [
            {
                "app_id": xdp_app_info.app_id,
                "use_case": use_case,
                "instructions": instructions,
            }
        ]

        _close_session(session)
        assert session.closed

    @pytest.mark.parametrize("use_case", USE_CASES)
    def test_prewarm_forwards_loading(self, daemon, portals, dbus_con, use_case):
        interface, session, _, _ = _create_session(dbus_con, SPOKEN_LANGUAGE, use_case)

        with _record_signals(dbus_con, SPOKEN_LANGUAGE, ("ModelLoading",)) as signals:
            request = xdp.Request(dbus_con, interface)
            response = request.call(
                "Prewarm",
                session_handle=session.handle,
                options={},
            )

        assert response is not None
        assert response.response == 0
        assert daemon.calls["Prewarm"] == [{"session_id": "private-id"}]
        _assert_loading(signals["ModelLoading"], request, session)
        _close_session(session)

    def test_session_is_owned_by_calling_connection(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        other_bus = _new_bus()
        other_bus.set_exit_on_disconnect(False)

        try:
            other_interface = xdp.get_portal_iface(other_bus, SPOKEN_LANGUAGE)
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

        assert not daemon.calls.get("Prewarm")
        response = xdp.Request(dbus_con, interface).call(
            "Prewarm",
            session_handle=session.handle,
            options={},
        )
        assert response is not None
        assert response.response == 0
        _close_session(session)

    def test_create_session_without_daemon(self, daemon, portals, dbus_con):
        os.unlink(daemon.server_address)
        speech = xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE)
        response = xdp.Request(dbus_con, speech).call(
            "CreateSession",
            parent_window="",
            use_case="speech.synthesize",
            instructions="",
            options={},
        )
        assert response is not None
        assert response.response == 2
        assert response.results["error_name"] == "org.freedesktop.DBus.Error.Failed"

    def test_retry_failed_session_close(self, daemon, portals, dbus_con):
        speech, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )
        daemon.failure = {"error": "org.varlink.service.MethodNotImplemented"}
        with _expect_dbus_error("org.freedesktop.DBus.Error.Failed"):
            session.session_interface.Close()
        daemon.failure = None
        response = xdp.Request(dbus_con, speech).call(
            "Prewarm", session_handle=session.handle, options={}
        )
        assert response is not None and response.response == 0
        session.session_interface.Close()
        assert daemon.calls["EndSession"] == [{"session_id": "private-id"}] * 2

    def test_owner_disconnect_closes_session(self, daemon, portals, dbus_con):
        owner_bus = _new_bus()
        owner_bus.set_exit_on_disconnect(False)
        _, session, _, _ = _create_session(
            owner_bus, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        session_handle = str(session.handle)
        owner_bus.close()
        xdp.wait_for(
            lambda: daemon.calls["EndSession"] == [{"session_id": "private-id"}]
        )

        speech = xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE)
        with _expect_dbus_error(ACCESS_DENIED):
            xdp.Request(dbus_con, speech).call(
                "Prewarm",
                session_handle=session_handle,
                options={},
            )
        assert not daemon.calls.get("Prewarm")

    def test_shutdown_drains_established_sessions(
        self, daemon, portals, dbus_con, xdg_desktop_portal
    ):
        for _ in range(6):
            _create_session(dbus_con, SPOKEN_LANGUAGE, "speech.transcribe")
        daemon.method_to_stall_on_arrival = "EndSession"
        xdg_desktop_portal.send_signal(signal.SIGHUP)
        try:
            xdp.wait_for(lambda: len(daemon.calls["EndSession"]) == 4)
        finally:
            daemon.release.set()
        xdg_desktop_portal.communicate(timeout=10)
        assert xdg_desktop_portal.returncode == 0
        assert sorted(call["session_id"] for call in daemon.calls["EndSession"]) == [
            "private-2",
            "private-3",
            "private-4",
            "private-5",
            "private-6",
            "private-id",
        ]

    def test_close_stalled_prewarm(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )
        daemon.method_to_stall_on_arrival = "Prewarm"
        request = xdp.Request(dbus_con, interface)
        with _close_when(request, lambda: bool(daemon.calls["Prewarm"])):
            assert (
                request.call("Prewarm", session_handle=session.handle, options={})
                is None
            )
        xdp.wait_for(lambda: bool(daemon.calls["EndSession"]) and session.closed)
        with _expect_dbus_error(ACCESS_DENIED):
            interface.StreamSynthesize(session.handle, "test", {})
        assert not daemon.calls["StreamSynthesize"]

    def test_disconnect_before_stream_reply(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )
        replies = daemon.replies
        daemon.replies = lambda method, params: (
            iter(()) if method == "StreamSynthesize" else replies(method, params)
        )
        response = xdp.Request(dbus_con, interface).call(
            "StreamSynthesize", session_handle=session.handle, text="test", options={}
        )
        assert response is not None and response.response == 2
        assert "Daemon closed before its final reply" in response.results["error"]

    @pytest.mark.parametrize("presealed", [False, True])
    def test_spoken_language_stream_transcribe(
        self, daemon, portals, dbus_con, presealed
    ):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        audio = b"mock f32le audio"

        with _record_signals(
            dbus_con,
            SPOKEN_LANGUAGE,
            ("ModelLoading", "TranscriptionReceived"),
        ) as signals:
            fd = _new_memfd("speech-audio", audio)
            try:
                if presealed:
                    fcntl.fcntl(
                        fd, fcntl.F_ADD_SEALS, REQUIRED_SEALS | fcntl.F_SEAL_SEAL
                    )
                request = xdp.Request(dbus_con, interface)
                response = _call_as_session_owner(
                    SPOKEN_LANGUAGE,
                    request,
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
        _assert_media(daemon, audio)
        assert daemon.calls["StreamTranscribe"][0]["options"] == {
            "source_language_hint": "de",
            "execution_mode": "background",
        }
        _assert_loading(signals["ModelLoading"], request, session)
        assert _payloads(signals["TranscriptionReceived"], request, session) == [
            ("hello", False),
            ("", True),
        ]
        _close_session(session)

    def test_spoken_language_stream_synthesize(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )

        with _record_signals(
            dbus_con, SPOKEN_LANGUAGE, ("ModelLoading", "AudioReceived")
        ) as signals:
            request = xdp.Request(dbus_con, interface)
            response = _call_as_session_owner(
                SPOKEN_LANGUAGE,
                request,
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
        assert daemon.calls["StreamSynthesize"] == [
            {
                "session_id": "private-id",
                "request_number": 1,
                "text": "Hello.",
                "options": {
                    "voice_id": "voice-1",
                    "language_hint": "en",
                    "execution_mode": "background",
                },
            }
        ]
        _assert_loading(signals["ModelLoading"], request, session)
        assert _payloads(signals["AudioReceived"], request, session) == [
            (b"\x01\x00\x02\x00", 24000, 1, "s16le", False),
            (b"\x03\x00\x04\x00", 24000, 1, "s16le", False),
            (b"", 24000, 1, "s16le", True),
        ]
        _close_session(session)

    def test_invalid_execution_mode(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )

        with _expect_dbus_error(INVALID_ARGUMENT):
            xdp.Request(dbus_con, interface).call(
                "StreamSynthesize",
                session_handle=session.handle,
                text="text",
                options={
                    "execution_mode": dbus.String("batch", variant_level=1),
                },
            )

        assert not daemon.calls.get("StreamSynthesize")
        _close_session(session)

    @pytest.mark.parametrize(
        "text,options",
        [
            ("\u2003", {}),
            ("a" * 16385, {}),
            ("audio", {"voice_id": "é" * 65}),
            ("audio", {"language_hint": "x" * 65}),
        ],
        ids=["blank", "long-text", "long-voice", "long-speech"],
    )
    def test_synthesis_input_failure(self, daemon, portals, dbus_con, text, options):
        speech, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )
        with _record_signals(dbus_con, SPOKEN_LANGUAGE, ("ModelLoading",)) as signals:
            response = xdp.Request(dbus_con, speech).call(
                "StreamSynthesize",
                session_handle=session.handle,
                text=text,
                options=dict(options),
            )
        assert response is not None
        assert response.response == 2
        assert response.results["error_name"] == "org.freedesktop.DBus.Error.Failed"
        assert "aileron.Inference.InvalidInput" in response.results["error"]
        assert not signals["ModelLoading"]
        assert not daemon.calls["StreamSynthesize"]

    def test_synthesize_rejects_empty_text(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )

        with _expect_dbus_error(INVALID_ARGUMENT):
            xdp.Request(dbus_con, interface).call(
                "StreamSynthesize",
                session_handle=session.handle,
                text="",
                options={},
            )

        assert not daemon.calls.get("StreamSynthesize")
        _close_session(session)

    def test_stream_rejects_unsealable_file(self, daemon, portals, dbus_con, tmp_path):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        path = tmp_path / "audio.raw"
        path.write_bytes(b"audio")
        fd = os.open(path, os.O_RDONLY)
        try:
            with _expect_dbus_error(INVALID_ARGUMENT):
                xdp.Request(dbus_con, interface).call(
                    "StreamTranscribe",
                    session_handle=session.handle,
                    audio_fd=dbus.types.UnixFd(fd),
                    options={},
                )
        finally:
            os.close(fd)

        assert not daemon.calls.get("StreamTranscribe")
        _close_session(session)

    @pytest.mark.parametrize("use_case", USE_CASES)
    def test_session_create_failure(self, daemon, portals, dbus_con, use_case):
        daemon.failure = {
            "error": "aileron.Inference.PermissionDenied",
            "parameters": {},
        }
        response = xdp.Request(
            dbus_con, xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE)
        ).call(
            "CreateSession",
            parent_window="",
            use_case=use_case,
            instructions="",
            options={},
        )
        assert response is not None
        assert response.response == 2
        assert response.results["error_name"] == ACCESS_DENIED
        assert response.results["error"] == "Model permission denied"
        assert not daemon.calls["EndSession"]

    def test_cancel_during_session_creation(self, daemon, portals, dbus_con):
        daemon.method_to_stall_on_arrival = "CreateSession"
        request = xdp.Request(dbus_con, xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE))
        with _close_when(request, lambda: bool(daemon.calls["CreateSession"])):
            response = request.call(
                "CreateSession",
                parent_window="",
                use_case="speech.synthesize",
                instructions="",
                options={},
            )
        assert response is None
        daemon.release.set()
        xdp.wait_for(lambda: bool(daemon.calls["EndSession"]))
        assert daemon.calls["EndSession"] == [{"session_id": "private-id"}]

    def test_disconnect_during_session_creation(self, daemon, portals):
        daemon.method_to_stall_on_arrival = "CreateSession"
        owner = _new_bus()
        owner.set_exit_on_disconnect(False)
        interface = xdp.get_portal_iface(owner, SPOKEN_LANGUAGE)
        interface.CreateSession(
            "", "speech.synthesize", "", dbus.Dictionary({}, signature="sv")
        )
        xdp.wait_for(lambda: bool(daemon.calls["CreateSession"]))
        owner.close()
        daemon.release.set()
        xdp.wait_for(lambda: bool(daemon.calls["EndSession"]))
        assert daemon.calls["EndSession"] == [{"session_id": "private-id"}]

    @pytest.mark.parametrize("close_session", [True, False])
    def test_cancel_stalled_stream(self, daemon, portals, dbus_con, close_session):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )
        daemon.method_to_stall_on_arrival = "StreamSynthesize"
        request = xdp.Request(dbus_con, interface)
        with _close_when(
            session if close_session else request,
            lambda: bool(daemon.calls["StreamSynthesize"]),
        ):
            response = request.call(
                "StreamSynthesize",
                session_handle=session.handle,
                text="test",
                options={},
            )
        if close_session:
            assert response is not None
            assert response.response == 1
            xdp.wait_for(lambda: bool(daemon.calls["EndSession"]))
        else:
            assert response is None
            xdp.wait_for(lambda: bool(daemon.calls["CancelRequest"]))
            response = xdp.Request(dbus_con, interface).call(
                "Prewarm", session_handle=session.handle, options={}
            )
            assert response is not None
            assert response.response == 0
