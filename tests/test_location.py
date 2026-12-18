# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors

import os

import dbus
import pytest
from gi.repository import Gio, GLib

import tests.xdp_utils as xdp


def get_geoclue_mock(dbus_con_sys):
    geoclue_manager_proxy = dbus_con_sys.get_object(
        "org.freedesktop.GeoClue2",
        "/org/freedesktop/GeoClue2/Manager",
    )
    geoclue_manager = dbus.Interface(
        geoclue_manager_proxy, "org.freedesktop.GeoClue2.Manager"
    )
    geoclue_client_proxy = dbus_con_sys.get_object(
        "org.freedesktop.GeoClue2", geoclue_manager.GetClient()
    )
    geoclue_mock = dbus.Interface(geoclue_client_proxy, "org.freedesktop.GeoClue2.Mock")
    return geoclue_mock


def start_session(location_intf, dbus_con, options=None):
    """
    Creates a location session, calls Start on it and returns a tuple of the
    session and the Start response.
    """
    session = xdp.Session(
        dbus_con,
        location_intf.CreateSession(options or {"session_handle_token": "session0"}),
    )

    request = xdp.Request(dbus_con, location_intf)
    response = request.call(
        "Start",
        session_handle=session.handle,
        parent_window="window-hndl",
        options={},
    )

    return session, response


@pytest.fixture
def required_templates():
    return {
        "geoclue2": {},
        "access": {},
        "lockdown": {},
    }


class TestLocation:
    def test_version(self, portals, dbus_con):
        xdp.check_version(dbus_con, "Location", 1)

    @pytest.mark.parametrize("required_templates", ({},))
    def test_no_geoclue(self, portals, dbus_con):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")

        _, response = start_session(location_intf, dbus_con)

        assert response
        assert response.response == 2

    def test_session_update(self, portals, dbus_con, dbus_con_sys):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")
        geoclue_mock_intf = get_geoclue_mock(dbus_con_sys)

        location_updated = False
        updated_count = 0

        session = xdp.Session(
            dbus_con,
            location_intf.CreateSession({"session_handle_token": "session_token0"}),
        )

        def cb_location_updated(session_handle, location):
            nonlocal location_updated
            nonlocal updated_count

            if updated_count == 0:
                assert location["Latitude"] == 0
                assert location["Longitude"] == 0
                assert location["Accuracy"] == 0
            elif updated_count == 1:
                assert location["Latitude"] == 11
                assert location["Longitude"] == 22
                assert location["Accuracy"] == 3

            updated_count += 1
            location_updated = True

        location_intf.connect_to_signal("LocationUpdated", cb_location_updated)

        start_session_request = xdp.Request(dbus_con, location_intf)
        start_session_response = start_session_request.call(
            "Start",
            session_handle=session.handle,
            parent_window="window-hndl",
            options={},
        )

        assert start_session_response
        assert start_session_response.response == 0

        xdp.wait_for(lambda: location_updated)
        location_updated = False

        assert updated_count == 1

        geoclue_mock_intf.ChangeLocation(
            {
                "Latitude": dbus.UInt32(11),
                "Longitude": dbus.UInt32(22),
                "Accuracy": dbus.UInt32(3),
            }
        )

        xdp.wait_for(lambda: location_updated)
        location_updated = False

        assert updated_count == 2

    def test_bad_accuracy(self, portals, dbus_con):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")
        with pytest.raises(dbus.exceptions.DBusException) as excinfo:
            location_intf.CreateSession(
                {
                    "session_handle_token": "session_token0",
                    "accuracy": dbus.UInt32(22),
                }
            )
        assert (
            excinfo.value.get_dbus_name()
            == "org.freedesktop.portal.Error.InvalidArgument"
        )

    def _assert_second_session_receives_single_updates(
        self, dbus_con, dbus_con_sys, geoclue_mock_intf, close_first_session
    ):
        client_stopped = [False]
        location_reads = []

        def on_client_stopped():
            client_stopped[0] = True

        def on_location_read(path):
            location_reads.append(str(path))

        dbus_con_sys.add_signal_receiver(
            on_client_stopped,
            "ClientStopped",
            dbus_interface="org.freedesktop.GeoClue2.Mock",
        )
        dbus_con_sys.add_signal_receiver(
            on_location_read,
            "LocationRead",
            dbus_interface="org.freedesktop.GeoClue2.Mock",
        )

        close_first_session()
        xdp.wait_for(lambda: client_stopped[0])
        location_reads.clear()

        location_intf = xdp.get_portal_iface(dbus_con, "Location")
        updated_sessions = []

        def cb_location_updated(session_handle, location):
            updated_sessions.append(str(session_handle))

        location_intf.connect_to_signal("LocationUpdated", cb_location_updated)

        session2 = xdp.Session(
            dbus_con,
            location_intf.CreateSession({"session_handle_token": "session_token2"}),
        )
        start_req = xdp.Request(dbus_con, location_intf)
        start_resp = start_req.call(
            "Start",
            session_handle=session2.handle,
            parent_window="window-hndl",
            options={},
        )
        assert start_resp
        assert start_resp.response == 0

        xdp.wait_for(lambda: len(updated_sessions) >= 1)
        assert updated_sessions == [session2.handle]

        geoclue_mock_intf.ChangeLocation(
            {
                "Latitude": dbus.UInt32(42),
                "Longitude": dbus.UInt32(24),
                "Accuracy": dbus.UInt32(1),
            }
        )

        xdp.wait_for(lambda: len(updated_sessions) >= 2)
        assert updated_sessions == [session2.handle, session2.handle]
        xdp.wait_for(lambda: len(location_reads) >= 2)
        assert location_reads == [
            "/org/freedesktop/GeoClue2/Location/2",
            "/org/freedesktop/GeoClue2/Location/3",
        ]

    def test_disconnect_does_not_leak_signal(self, portals, dbus_con, dbus_con_sys):
        geoclue_mock_intf = get_geoclue_mock(dbus_con_sys)
        address = os.environ["DBUS_SESSION_BUS_ADDRESS"]

        con1 = Gio.DBusConnection.new_for_address_sync(
            address,
            Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT
            | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
            None,
            None,
        )
        session1_path = con1.call_sync(
            "org.freedesktop.portal.Desktop",
            "/org/freedesktop/portal/desktop",
            "org.freedesktop.portal.Location",
            "CreateSession",
            GLib.Variant(
                "(a{sv})",
                ({"session_handle_token": GLib.Variant("s", "session_token1")},),
            ),
            GLib.VariantType.new("(o)"),
            Gio.DBusCallFlags.NONE,
            -1,
            None,
        ).unpack()[0]

        first_updated = [False]

        def on_loc1(
            connection,
            sender,
            object_path,
            interface_name,
            signal_name,
            parameters,
            user_data,
        ):
            first_updated[0] = True

        con1.signal_subscribe(
            None,
            "org.freedesktop.portal.Location",
            "LocationUpdated",
            "/org/freedesktop/portal/desktop",
            None,
            Gio.DBusSignalFlags.NONE,
            on_loc1,
            None,
        )

        con1.call_sync(
            "org.freedesktop.portal.Desktop",
            "/org/freedesktop/portal/desktop",
            "org.freedesktop.portal.Location",
            "Start",
            GLib.Variant(
                "(osa{sv})",
                (session1_path, "window-hndl", {}),
            ),
            GLib.VariantType.new("(o)"),
            Gio.DBusCallFlags.NONE,
            -1,
            None,
        )

        xdp.wait_for(lambda: first_updated[0])
        self._assert_second_session_receives_single_updates(
            dbus_con, dbus_con_sys, geoclue_mock_intf, lambda: con1.close_sync(None)
        )

    def test_close_does_not_leak_signal(self, portals, dbus_con, dbus_con_sys):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")
        geoclue_mock_intf = get_geoclue_mock(dbus_con_sys)

        session1 = xdp.Session(
            dbus_con,
            location_intf.CreateSession({"session_handle_token": "session_token1"}),
        )
        first_updated = [False]

        def cb_loc1(session_handle, location):
            if str(session_handle) == session1.handle:
                first_updated[0] = True

        sig_match = location_intf.connect_to_signal("LocationUpdated", cb_loc1)

        start_req = xdp.Request(dbus_con, location_intf)
        start_resp = start_req.call(
            "Start",
            session_handle=session1.handle,
            parent_window="window-hndl",
            options={},
        )
        assert start_resp
        assert start_resp.response == 0

        xdp.wait_for(lambda: first_updated[0])
        sig_match.remove()

        self._assert_second_session_receives_single_updates(
            dbus_con, dbus_con_sys, geoclue_mock_intf, session1.close
        )

    @pytest.mark.parametrize("accuracy", (0, 1, 2, 3, 4, 5))
    def test_valid_accuracy(self, portals, dbus_con, accuracy):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")

        handle = location_intf.CreateSession(
            {
                "session_handle_token": "session_token0",
                "accuracy": dbus.UInt32(accuracy),
            }
        )

        assert handle

    def test_create_session_thresholds(self, portals, dbus_con):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")

        handle = location_intf.CreateSession(
            {
                "session_handle_token": "session_token0",
                "distance-threshold": dbus.UInt32(5),
                "time-threshold": dbus.UInt32(10),
            }
        )

        assert handle

    def test_start_invalid_session(self, portals, dbus_con):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")

        request = xdp.Request(dbus_con, location_intf)
        with pytest.raises(dbus.exceptions.DBusException) as excinfo:
            request.call(
                "Start",
                session_handle="/org/freedesktop/portal/desktop/session/1/bogus",
                parent_window="window-hndl",
                options={},
            )
        assert (
            excinfo.value.get_dbus_name() == "org.freedesktop.DBus.Error.AccessDenied"
        )

    def test_start_twice(self, portals, dbus_con, dbus_con_sys):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")

        session, response = start_session(location_intf, dbus_con)
        assert response
        assert response.response == 0

        request = xdp.Request(dbus_con, location_intf)
        with pytest.raises(dbus.exceptions.DBusException) as excinfo:
            request.call(
                "Start",
                session_handle=session.handle,
                parent_window="window-hndl",
                options={},
            )
        assert "Can only start once" in str(excinfo.value)

    def test_start_closed_session(self, portals, dbus_con):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")

        session = xdp.Session(
            dbus_con,
            location_intf.CreateSession({"session_handle_token": "session_token0"}),
        )
        session.close()

        request = xdp.Request(dbus_con, location_intf)
        with pytest.raises(dbus.exceptions.DBusException):
            request.call(
                "Start",
                session_handle=session.handle,
                parent_window="window-hndl",
                options={},
            )

    def test_close_stops_updates(self, portals, dbus_con, dbus_con_sys):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")
        geoclue_mock_intf = get_geoclue_mock(dbus_con_sys)

        updated_count = 0

        def cb_location_updated(session_handle, location):
            nonlocal updated_count
            updated_count += 1

        location_intf.connect_to_signal("LocationUpdated", cb_location_updated)

        session, response = start_session(location_intf, dbus_con)
        assert response
        assert response.response == 0

        xdp.wait_for(lambda: updated_count >= 1)

        session.close()

        # Give the portal time to stop the GeoClue client
        xdp.wait(300)
        count_after_close = updated_count

        geoclue_mock_intf.ChangeLocation(
            {
                "Latitude": dbus.UInt32(11),
                "Longitude": dbus.UInt32(22),
                "Accuracy": dbus.UInt32(3),
            }
        )

        xdp.wait(300)

        assert updated_count == count_after_close

    @pytest.mark.parametrize(
        "template_params", ({"lockdown": {"disable-location": True}},)
    )
    def test_lockdown_create_session(self, portals, dbus_con):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")

        with pytest.raises(dbus.exceptions.DBusException) as excinfo:
            location_intf.CreateSession({"session_handle_token": "session_token0"})
        assert (
            excinfo.value.get_dbus_name() == "org.freedesktop.portal.Error.NotAllowed"
        )


class TestLocationSandboxed:
    """
    Location tests for sandboxed apps, which go through the access dialog and
    the permission store instead of being granted EXACT accuracy directly.
    """

    @pytest.fixture
    def xdp_app_info(self):
        return xdp.AppInfoFlatpak()

    @pytest.fixture
    def required_templates(self):
        return {
            "geoclue2": {},
            "access": {},
            "lockdown": {},
        }

    def set_permission(self, dbus_con, app_id, permissions):
        perm_store_intf = xdp.get_permission_store_iface(dbus_con)
        perm_store_intf.SetPermission(
            "location",
            True,
            "location",
            app_id,
            permissions,
        )

    def test_access_grant(self, portals, dbus_con, dbus_con_sys):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")
        mock_intf = xdp.get_mock_iface(dbus_con)

        _, response = start_session(location_intf, dbus_con)

        assert response
        assert response.response == 0
        assert len(mock_intf.GetMethodCalls("AccessDialog")) == 1

    @pytest.mark.parametrize("template_params", ({"access": {"response": 1}},))
    def test_access_deny(self, portals, dbus_con, dbus_con_sys):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")
        mock_intf = xdp.get_mock_iface(dbus_con)

        _, response = start_session(location_intf, dbus_con)

        assert response
        assert response.response == 1
        assert len(mock_intf.GetMethodCalls("AccessDialog")) == 1

    def test_existing_permission(self, portals, dbus_con, dbus_con_sys, xdp_app_info):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")
        mock_intf = xdp.get_mock_iface(dbus_con)

        self.set_permission(dbus_con, xdp_app_info.app_id, ["EXACT", "0"])

        _, response = start_session(location_intf, dbus_con)

        assert response
        assert response.response == 0
        # An existing permission means the access dialog is skipped
        assert len(mock_intf.GetMethodCalls("AccessDialog")) == 0

    @pytest.mark.parametrize("template_params", ({"access": {"expect-close": True}},))
    def test_close_session_dismisses_dialog(self, portals, dbus_con, dbus_con_sys):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")
        mock_intf = xdp.get_mock_iface(dbus_con)
        impl_closed = []

        def on_request_closed(handle):
            impl_closed.append(handle)

        dbus_con.add_signal_receiver(
            on_request_closed,
            "RequestClosed",
            dbus_interface="org.freedesktop.impl.portal.Mock",
        )

        session = xdp.Session(
            dbus_con,
            location_intf.CreateSession({"session_handle_token": "session_token0"}),
        )

        def close_session_on_dialog():
            if not mock_intf.GetMethodCalls("AccessDialog"):
                return GLib.SOURCE_CONTINUE
            session.close()
            return GLib.SOURCE_REMOVE

        request = xdp.Request(dbus_con, location_intf)
        GLib.timeout_add(50, close_session_on_dialog)
        response = request.call(
            "Start",
            session_handle=session.handle,
            parent_window="window-hndl",
            options={},
        )

        assert response
        assert response.response == 2

        xdp.wait_for(lambda: len(impl_closed) > 0)
        assert impl_closed == [request.handle]

    @pytest.mark.parametrize("template_params", ({"access": {"expect-close": True}},))
    def test_close_request_not_denied(self, portals, dbus_con, dbus_con_sys):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")
        mock_intf = xdp.get_mock_iface(dbus_con)

        session = xdp.Session(
            dbus_con,
            location_intf.CreateSession({"session_handle_token": "session_token0"}),
        )

        request = xdp.Request(dbus_con, location_intf)
        request.schedule_close(300)
        response = request.call(
            "Start",
            session_handle=session.handle,
            parent_window="window-hndl",
            options={},
        )

        assert response is None

        # The dismissed dialog must not have stored a denial, so the next
        # Start asks again
        session = xdp.Session(
            dbus_con,
            location_intf.CreateSession({"session_handle_token": "session_token1"}),
        )

        request = xdp.Request(dbus_con, location_intf)
        request.schedule_close(300)
        response = request.call(
            "Start",
            session_handle=session.handle,
            parent_window="window-hndl",
            options={},
        )

        assert response is None
        assert len(mock_intf.GetMethodCalls("AccessDialog")) == 2
