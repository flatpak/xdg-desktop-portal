# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors

import os

import dbus
import pytest
from gi.repository import Gio, GLib

import tests.xdp_utils as xdp


@pytest.fixture
def required_templates():
    return {
        "geoclue2": {},
        "access": {},
    }


class TestLocation:
    def test_version(self, portals, dbus_con):
        xdp.check_version(dbus_con, "Location", 1)

    def get_geoclue_mock(self, dbus_con_sys):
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
        geoclue_mock = dbus.Interface(
            geoclue_client_proxy, "org.freedesktop.GeoClue2.Mock"
        )
        return geoclue_mock

    @pytest.mark.parametrize("required_templates", ({},))
    def test_no_geoclue(self, portals, dbus_con):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")

        session = xdp.Session(
            dbus_con,
            location_intf.CreateSession({"session_handle_token": "session_token0"}),
        )

        start_session_request = xdp.Request(dbus_con, location_intf)
        start_session_response = start_session_request.call(
            "Start",
            session_handle=session.handle,
            parent_window="window-hndl",
            options={},
        )

        assert start_session_response
        assert start_session_response.response == 2

    def test_session_update(self, portals, dbus_con, dbus_con_sys):
        location_intf = xdp.get_portal_iface(dbus_con, "Location")
        geoclue_mock_intf = self.get_geoclue_mock(dbus_con_sys)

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
        geoclue_mock_intf = self.get_geoclue_mock(dbus_con_sys)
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
        geoclue_mock_intf = self.get_geoclue_mock(dbus_con_sys)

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
