# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
#
# This file is formatted with Python Black
# mypy: disable-error-code="misc"

import os
import time
from pathlib import Path

import dbus
import pytest
from gi.repository import Gio, GLib

import tests.xdp_utils as xdp

SPEECH_PORTAL = "experimental.Speech"
SPEECH_ENTITLEMENT = f"org.freedesktop.portal.{SPEECH_PORTAL}"


@pytest.fixture
def xdp_overwrite_env():
    return {"XDG_DESKTOP_PORTAL_ENABLE_EXPERIMENTAL": "Speech"}


@pytest.fixture(
    params=[
        xdp.AppInfoHost(),
        xdp.AppInfoFlatpak(entitlements=[SPEECH_ENTITLEMENT]),
    ]
)
def xdp_app_info(request) -> xdp.AppInfo:
    return request.param


@pytest.fixture
def required_templates():
    return {
        "access": {},
    }


@pytest.fixture
def app_store(create_test_dirs, create_test_dbus):
    dbus_service_dir = Path(create_test_dbus.get_services_dir())
    store = xdp.AppStore(dbus_service_dir=dbus_service_dir)
    store.install(
        xdp.App.from_template(
            "org.one.Speech.Provider",
            "speechprovider",
            name="Mock Speech Provider",
            implements=["org.freedesktop.Speech.Provider"],
        )
    )
    return store


class SpeechPortalSignalListener:
    def __init__(self, dbus_con):
        self.recieved_portal_signals: dict[str, list[tuple]] = {}

        dbus_con.add_signal_receiver(
            self._signal_reciever,
            dbus_interface=xdp.portal_interface_name(SPEECH_PORTAL),
            member_keyword="member",
        )

    def _signal_reciever(self, *args, **kwargs):
        member = kwargs["member"]
        self.recieved_portal_signals[member] = self.recieved_portal_signals.get(
            member, []
        ) + [args]

    def wait_for_portal_signal(self, signal_name, invoker):
        recieved_count = len(self.recieved_portal_signals.get(signal_name, []))

        invoker()

        xdp.wait_for(
            lambda: (
                len(self.recieved_portal_signals.get(signal_name, [])) > recieved_count
            )
        )
        return self.recieved_portal_signals[signal_name].pop()


@pytest.fixture
def dbus_signal_reciever(dbus_con):
    dbus_signal_reciever = SpeechPortalSignalListener(dbus_con)
    return dbus_signal_reciever


@pytest.fixture
def speech_provider_mock(dbus_con):
    class SpeechProviderMockWrapper:
        def __init__(self, dbus_con):
            self._dbus_con = dbus_con
            self._mock_proxy = None

        def __getattr__(self, attrname):
            if self._mock_proxy is None:
                # Make sure calling a mock method is not activating the provider.
                assert self._dbus_con.name_has_owner("org.one.Speech.Provider")

                proxy = self._dbus_con.get_object(
                    "org.one.Speech.Provider",
                    "/org/one/Speech/Provider",
                )
                self._mock_proxy = dbus.Interface(
                    proxy, "org.freedesktop.Speech.Provider.Mock"
                )

            return getattr(self._mock_proxy, attrname)

    return SpeechProviderMockWrapper(dbus_con)


@pytest.fixture
def speech_portal(dbus_con):
    return xdp.get_portal_iface(dbus_con, SPEECH_PORTAL)


@pytest.fixture
def portals(templates, app_store, xdg_desktop_portal, xdg_permission_store):
    return


class TestSpeech:
    def get_provider_details(
        self, dbus_con, speech_portal, session, provider_id, expected_response=0
    ):
        get_provider_details_request = xdp.Request(dbus_con, speech_portal)
        get_provider_details_response = get_provider_details_request.call(
            "GetProviderDetails",
            session_handle=session.handle,
            parent_window="window-hndl",
            provider_id=provider_id,
            options={},
        )

        assert get_provider_details_response
        assert get_provider_details_response.response == expected_response
        return get_provider_details_response.results

    def get_voices(self, dbus_con, speech_portal, session, expected_response=0):
        get_voices_request = xdp.Request(dbus_con, speech_portal)
        get_voices_response = get_voices_request.call(
            "GetVoices",
            session_handle=session.handle,
            parent_window="window-hndl",
            options={},
        )

        assert get_voices_response
        assert get_voices_response.response == expected_response
        return get_voices_response.results.get("voices", [])

    def synthesize(
        self,
        dbus_con,
        speech_portal,
        session,
        provider_id,
        voice_id,
        expected_response=0,
    ):
        readfd, writefd = os.pipe()
        with os.fdopen(readfd, "r") as f:
            try:
                synthesize_request = xdp.Request(dbus_con, speech_portal)
                synthesize_response = synthesize_request.call(
                    "Synthesize",
                    session_handle=session.handle,
                    parent_window="window-hndl",
                    provider_id=provider_id,
                    pipe_fd=dbus.types.UnixFd(writefd),
                    text="HELLO world",
                    voice_id=voice_id,
                    pitch=10,
                    rate=10,
                    is_ssml=False,
                    language="en",
                    options={},
                )
            finally:
                # The provider gets its own copy, ours would keep EOF from arriving
                os.close(writefd)

            assert synthesize_response
            assert synthesize_response.response == expected_response

            if expected_response != 0:
                return

            assert f.read() == "hello WORLD"

    def test_version(self, portals, app_store, dbus_con):
        xdp.check_version(dbus_con, SPEECH_PORTAL, 1)

    def test_session_get_voices(
        self,
        portals,
        app_store,
        dbus_con,
        dbus_signal_reciever,
        speech_provider_mock,
        speech_portal,
    ):
        assert not dbus_con.name_has_owner("org.one.Speech.Provider")
        session = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token0"}),
        )

        # Creating a session should not activate the provider.
        assert not dbus_con.name_has_owner("org.one.Speech.Provider")

        voices = self.get_voices(dbus_con, speech_portal, session)
        assert len(voices) == 1

        # Getting the voices will activate the provider.
        assert dbus_con.name_has_owner("org.one.Speech.Provider")

        assert voices[0]["name"] == "Armenian (West Armenia)"
        assert voices[0]["identifier"] == "ine/hyw"
        assert (
            voices[0]["output-format"]
            == "audio/x-raw,format=S16LE,channels=1,rate=22050"
        )
        assert voices[0]["features"] == 3
        assert voices[0]["languages"] == ["hyw", "hy-arevmda", "hy"]
        assert voices[0]["provider"] == "org.one.Speech.Provider"

        provider_details = self.get_provider_details(
            dbus_con, speech_portal, session, "org.one.Speech.Provider"
        )
        assert provider_details["name"] == "Mock Speech Provider"

        dbus_signal_reciever.wait_for_portal_signal(
            "VoicesChanged",
            lambda: speech_provider_mock.AddVoice(
                "English",
                "gmw/en-US",
                "audio/x-spiel,format=S16LE,channels=1,rate=22050",
                0,
                ["en-us", "en"],
            ),
        )

        voices = self.get_voices(dbus_con, speech_portal, session)
        assert len(voices) == 2

        voices_changed_count = len(
            dbus_signal_reciever.recieved_portal_signals.get("VoicesChanged", [])
        )

        speech_provider_mock.Hide()

        xdp.wait_for(lambda: not dbus_con.name_has_owner("org.one.Speech.Provider"))

        # Provider is offline but cached voices are still served
        voices = self.get_voices(dbus_con, speech_portal, session)
        assert len(voices) == 2

        # The provider exiting should not cause a VoicesChanged signal
        assert voices_changed_count == len(
            dbus_signal_reciever.recieved_portal_signals.get("VoicesChanged", [])
        )

        speech_provider_mock.Show()

        xdp.wait_for(lambda: dbus_con.name_has_owner("org.one.Speech.Provider"))

        voices = self.get_voices(dbus_con, speech_portal, session)
        assert len(voices) == 2

        dbus_signal_reciever.wait_for_portal_signal(
            "VoicesChanged",
            lambda: speech_provider_mock.RemoveVoice(0),
        )

        voices = self.get_voices(dbus_con, speech_portal, session)
        assert len(voices) == 1

        # Close session
        session.close()

        try:
            self.get_voices(dbus_con, speech_portal, session)
        except dbus.exceptions.DBusException as exc:
            assert exc.get_dbus_name() == "org.freedesktop.DBus.Error.AccessDenied"
        else:
            raise AssertionError("No assertion was raised")

    def test_session_synthesize(self, portals, app_store, dbus_con, speech_portal):
        session = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token0"}),
        )

        self.synthesize(
            dbus_con, speech_portal, session, "org.one.Speech.Provider", "gmw/en-US"
        )

        # Test synthesizing using unknown provider
        self.synthesize(
            dbus_con, speech_portal, session, "foo", "gmw/en-US", expected_response=2
        )

    def test_get_provider_details_unknown(
        self, portals, app_store, dbus_con, speech_portal
    ):
        """GetProviderDetails for a nonexistent provider returns OTHER"""
        session = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token0"}),
        )

        self.get_provider_details(
            dbus_con,
            speech_portal,
            session,
            "org.nonexistent.Provider",
            expected_response=2,
        )

    def test_access_ask(
        self, portals, app_store, dbus_con, speech_portal, xdp_app_info
    ):
        """A stored 'ask' permission shows the dialog every time and is kept"""
        app_id = xdp_app_info.app_id
        perm_store_intf = xdp.get_permission_store_iface(dbus_con)
        perm_store_intf.SetPermission("speech", True, "speech", app_id, ["ask"])
        mock_intf = xdp.get_mock_iface(dbus_con)
        session = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token0"}),
        )

        self.get_voices(dbus_con, speech_portal, session)
        self.get_voices(dbus_con, speech_portal, session)
        assert len(mock_intf.GetMethodCalls("AccessDialog")) == 2

        permissions, _ = perm_store_intf.Lookup("speech", "speech")
        assert permissions[app_id] == ["ask"]

    @pytest.mark.parametrize("template_params", ({"access": {"response": 1}},))
    def test_access_denied(self, portals, app_store, dbus_con, speech_portal):
        """A denied access dialog, and the remembered denial, return CANCELLED"""
        mock_intf = xdp.get_mock_iface(dbus_con)
        session = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token0"}),
        )

        self.get_voices(dbus_con, speech_portal, session, expected_response=1)
        assert len(mock_intf.GetMethodCalls("AccessDialog")) == 1

        # The denial is remembered, so the dialog is not shown again
        self.get_voices(dbus_con, speech_portal, session, expected_response=1)
        self.get_provider_details(
            dbus_con,
            speech_portal,
            session,
            "org.one.Speech.Provider",
            expected_response=1,
        )
        self.synthesize(
            dbus_con,
            speech_portal,
            session,
            "org.one.Speech.Provider",
            "gmw/en-US",
            expected_response=1,
        )
        assert len(mock_intf.GetMethodCalls("AccessDialog")) == 1

    def test_synthesize_provider_error(
        self, portals, app_store, dbus_con, speech_portal
    ):
        """A provider error is reported without its D-Bus error name"""
        session = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token0"}),
        )

        readfd, writefd = os.pipe()
        with os.fdopen(readfd, "r"):
            try:
                request = xdp.Request(dbus_con, speech_portal)
                response = request.call(
                    "Synthesize",
                    session_handle=session.handle,
                    parent_window="",
                    provider_id="org.one.Speech.Provider",
                    pipe_fd=dbus.types.UnixFd(writefd),
                    text="HELLO world",
                    voice_id="fail/voice",
                    pitch=1.0,
                    rate=1.0,
                    is_ssml=False,
                    language="en",
                    options={},
                )
            finally:
                os.close(writefd)

        assert response
        assert response.response == 2
        assert response.results["error-message"] == "Synthesis failed"

    def test_synthesize_reply_has_no_fds(self, portals, app_store):
        """Synthesize does not send the app's file descriptors back to it"""
        con = Gio.DBusConnection.new_for_address_sync(
            os.environ["DBUS_SESSION_BUS_ADDRESS"],
            Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT
            | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
            None,
            None,
        )

        def call(method, args, signature, out_signature, fd_list=None):
            return con.call_with_unix_fd_list_sync(
                "org.freedesktop.portal.Desktop",
                "/org/freedesktop/portal/desktop",
                xdp.portal_interface_name(SPEECH_PORTAL),
                method,
                GLib.Variant(signature, args),
                GLib.VariantType.new(out_signature),
                Gio.DBusCallFlags.NONE,
                -1,
                fd_list,
                None,
            )

        try:
            (session_handle,), _ = call("CreateSession", ({},), "(a{sv})", "(o)")

            readfd, writefd = os.pipe()
            with os.fdopen(readfd, "r"):
                fd_list = Gio.UnixFDList.new()
                try:
                    fd_id = fd_list.append(writefd)
                finally:
                    os.close(writefd)

                _, out_fd_list = call(
                    "Synthesize",
                    (
                        session_handle,
                        "",
                        "org.one.Speech.Provider",
                        fd_id,
                        "HELLO world",
                        "ine/hyw",
                        1.0,
                        1.0,
                        False,
                        "en",
                        {},
                    ),
                    "(osshssddbsa{sv})",
                    "(o)",
                    fd_list,
                )

                assert out_fd_list is None or out_fd_list.get_length() == 0
        finally:
            con.close_sync(None)

    def test_synthesize_after_session_close(
        self, portals, app_store, dbus_con, speech_portal
    ):
        """Synthesize on a closed session is rejected"""
        session = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token0"}),
        )

        session.close()

        try:
            self.synthesize(
                dbus_con,
                speech_portal,
                session,
                "org.one.Speech.Provider",
                "gmw/en-US",
            )
        except dbus.exceptions.DBusException as exc:
            assert exc.get_dbus_name() == "org.freedesktop.DBus.Error.AccessDenied"
        else:
            raise AssertionError("No exception was raised")

    def test_multiple_sessions(
        self,
        portals,
        app_store,
        dbus_con,
        dbus_signal_reciever,
        speech_provider_mock,
        speech_portal,
    ):
        """Multiple sessions see the same voices"""
        session1 = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token0"}),
        )
        session2 = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token1"}),
        )

        voices1 = self.get_voices(dbus_con, speech_portal, session1)
        voices2 = self.get_voices(dbus_con, speech_portal, session2)
        assert len(voices1) == 1
        assert len(voices2) == 1
        assert voices1[0]["identifier"] == voices2[0]["identifier"]

        # Closing one session doesn't affect the other
        session1.close()

        voices2 = self.get_voices(dbus_con, speech_portal, session2)
        assert len(voices2) == 1

    def test_synthesize_activates_provider(
        self, portals, dbus_con, speech_portal, dbus_signal_reciever
    ):
        """Synthesize triggers D-Bus activation of the provider"""
        session = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token0"}),
        )

        assert not dbus_con.name_has_owner("org.one.Speech.Provider")

        readfd, writefd = os.pipe()
        with os.fdopen(readfd, "r") as f:
            try:
                synthesize_request = xdp.Request(dbus_con, speech_portal)
                synthesize_response = synthesize_request.call(
                    "Synthesize",
                    session_handle=session.handle,
                    parent_window="window-hndl",
                    provider_id="org.one.Speech.Provider",
                    pipe_fd=dbus.types.UnixFd(writefd),
                    text="HELLO world",
                    voice_id="ine/hyw",
                    pitch=10,
                    rate=10,
                    is_ssml=False,
                    language="en",
                    options={},
                )
            finally:
                os.close(writefd)

            assert synthesize_response
            assert synthesize_response.response == 0
            assert f.read() == "hello WORLD"

        # Activating the provider should not cause a VoicesChanged signal
        assert "VoicesChanged" not in dbus_signal_reciever.recieved_portal_signals

        # Provider was activated by synthesize
        assert dbus_con.name_has_owner("org.one.Speech.Provider")

    def test_voices_invalidated(
        self,
        portals,
        app_store,
        dbus_con,
        dbus_signal_reciever,
        speech_provider_mock,
        speech_portal,
    ):
        """Voices announced by invalidating the property are fetched"""
        session = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token0"}),
        )

        voices = self.get_voices(dbus_con, speech_portal, session)
        assert len(voices) == 1

        dbus_signal_reciever.wait_for_portal_signal(
            "VoicesChanged",
            lambda: speech_provider_mock.AddVoiceInvalidating(
                "English",
                "gmw/en-US",
                "audio/x-raw,format=S16LE,channels=1,rate=22050",
                0,
                ["en-us", "en"],
            ),
        )

        voices = self.get_voices(dbus_con, speech_portal, session)
        assert [voice["identifier"] for voice in voices] == ["ine/hyw", "gmw/en-US"]

    def test_voices_changed_across_restart(
        self,
        portals,
        app_store,
        dbus_con,
        dbus_signal_reciever,
        speech_provider_mock,
        speech_portal,
    ):
        """A provider coming back with different voices emits VoicesChanged"""
        session = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token0"}),
        )

        voices = self.get_voices(dbus_con, speech_portal, session)
        assert len(voices) == 1

        speech_provider_mock.Hide()
        xdp.wait_for(lambda: not dbus_con.name_has_owner("org.one.Speech.Provider"))

        # The portal does not see this, as the provider is gone
        speech_provider_mock.AddVoice(
            "English",
            "gmw/en-US",
            "audio/x-raw,format=S16LE,channels=1,rate=22050",
            0,
            ["en-us", "en"],
        )

        dbus_signal_reciever.wait_for_portal_signal(
            "VoicesChanged",
            lambda: speech_provider_mock.Show(),
        )

        voices = self.get_voices(dbus_con, speech_portal, session)
        assert [voice["identifier"] for voice in voices] == ["ine/hyw", "gmw/en-US"]

    def test_provider_installation(
        self,
        portals,
        app_store,
        dbus_con,
        dbus_signal_reciever,
        speech_provider_mock,
        speech_portal,
    ):
        session = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token0"}),
        )

        voices = self.get_voices(dbus_con, speech_portal, session)
        assert len(voices) == 1

        second_provider = xdp.App.from_template(
            "org.two.Speech.Provider",
            "speechprovider",
            name="Mock Second Speech Provider",
            implements=["org.freedesktop.Speech.Provider"],
            dbusmock_params={"name": "org.two.Speech.Provider"},
        )

        dbus_signal_reciever.wait_for_portal_signal(
            "VoicesChanged",
            lambda: app_store.install(second_provider),
        )

        voices = self.get_voices(dbus_con, speech_portal, session)
        assert len(voices) == 2

        dbus_signal_reciever.wait_for_portal_signal(
            "VoicesChanged",
            lambda: app_store.uninstall(second_provider),
        )

        voices = self.get_voices(dbus_con, speech_portal, session)
        assert len(voices) == 1

    def test_unstartable_provider(
        self,
        portals,
        app_store,
        dbus_con,
        dbus_signal_reciever,
        speech_portal,
    ):
        """A provider that cannot be started fails without waiting for it"""
        session = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token0"}),
        )

        # No D-Bus service file, so the provider cannot be activated
        broken_provider = xdp.App(
            "org.broken.Speech.Provider",
            no_display=True,
            implements=["org.freedesktop.Speech.Provider"],
        )

        dbus_signal_reciever.wait_for_portal_signal(
            "VoicesChanged",
            lambda: app_store.install(broken_provider),
        )

        start = time.monotonic()
        voices = self.get_voices(dbus_con, speech_portal, session)
        assert time.monotonic() - start < 2
        assert [voice["provider"] for voice in voices] == ["org.one.Speech.Provider"]

        start = time.monotonic()
        self.synthesize(
            dbus_con,
            speech_portal,
            session,
            "org.broken.Speech.Provider",
            "ine/hyw",
            expected_response=2,
        )
        assert time.monotonic() - start < 2

    def test_provider_with_hyphen(
        self,
        portals,
        app_store,
        dbus_con,
        dbus_signal_reciever,
        speech_portal,
    ):
        """A hyphen in the app ID maps to an underscore in the object path"""
        session = xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token0"}),
        )

        hyphen_provider = xdp.App.from_template(
            "org.example.Text-To-Speech",
            "speechprovider",
            implements=["org.freedesktop.Speech.Provider"],
            dbusmock_params={"name": "org.example.Text-To-Speech"},
        )

        dbus_signal_reciever.wait_for_portal_signal(
            "VoicesChanged",
            lambda: app_store.install(hyphen_provider),
        )

        voices = self.get_voices(dbus_con, speech_portal, session)
        assert {voice["provider"] for voice in voices} == {
            "org.one.Speech.Provider",
            "org.example.Text-To-Speech",
        }

        self.synthesize(
            dbus_con,
            speech_portal,
            session,
            "org.example.Text-To-Speech",
            "ine/hyw",
        )

        # Creating a session waits for all providers to be set up
        xdp.Session(
            dbus_con,
            speech_portal.CreateSession({"session_handle_token": "session_token1"}),
        )


class TestSpeechEntitlements:
    @pytest.fixture
    def xdp_app_info(self) -> xdp.AppInfo:
        return xdp.AppInfoFlatpak(entitlements=[])

    def test_not_allowed(self, portals, dbus_con):
        speech_portal = xdp.get_portal_iface(dbus_con, SPEECH_PORTAL)

        with pytest.raises(dbus.exceptions.DBusException) as excinfo:
            speech_portal.CreateSession({})
        assert (
            excinfo.value.get_dbus_name() == "org.freedesktop.portal.Error.NotAllowed"
        )
