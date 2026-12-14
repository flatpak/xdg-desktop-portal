# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
#
# This file is formatted with Python Black

import dbus
import pytest

import tests.xdp_utils as xdp


@pytest.fixture
def required_templates():
    return {"remotedesktop": {}, "screencast": {}}


def start_stream(dbus_con, screencast_intf):
    """Drive CreateSession, SelectSources and Start, returning the Start response."""
    request = xdp.Request(dbus_con, screencast_intf)
    response = request.call("CreateSession", options={"session_handle_token": "t0"})
    assert response
    assert response.response == 0

    session = xdp.Session.from_response(dbus_con, response)

    request = xdp.Request(dbus_con, screencast_intf)
    response = request.call(
        "SelectSources",
        session_handle=session.handle,
        options={"types": dbus.UInt32(1)},
    )
    assert response
    assert response.response == 0

    request = xdp.Request(dbus_con, screencast_intf)
    response = request.call(
        "Start",
        session_handle=session.handle,
        parent_window="",
        options={},
    )
    assert response
    assert response.response == 0

    return response


class TestScreenCast:
    def test_version(self, portals, dbus_con):
        # The frontend advertises MIN(impl_version, 6); the backend here
        # implements version 6, so the portal exposes version 6.
        xdp.check_version(dbus_con, "ScreenCast", 6)

    def test_pipewire_serial_present_with_v6_backend(self, portals, dbus_con):
        # A version 6 backend returns pipewire-serial in the stream
        # properties (added in #1942). The frontend forwards the stream
        # properties to the application, so the serial is visible there.
        screencast_intf = xdp.get_portal_iface(dbus_con, "ScreenCast")
        response = start_stream(dbus_con, screencast_intf)

        streams = response.results["streams"]
        assert len(streams) == 1
        _node_id, props = streams[0]
        assert "pipewire-serial" in props
        assert props["pipewire-serial"] == 133742

    @pytest.mark.parametrize(
        "template_params",
        ({"screencast": {"n-streams": 2}},),
    )
    def test_multiple_streams(self, portals, dbus_con):
        screencast_intf = xdp.get_portal_iface(dbus_con, "ScreenCast")
        response = start_stream(dbus_con, screencast_intf)

        streams = response.results["streams"]
        assert [node_id for node_id, _props in streams] == [42, 43]

    @pytest.mark.parametrize(
        "persistence_option",
        (
            {"persist_mode": dbus.UInt32(xdp.SessionPersistenceMode.TRANSIENT)},
            {"restore_token": "restore_token"},
        ),
    )
    def test_remote_desktop_session_cannot_persist(
        self,
        portals,
        dbus_con,
        persistence_option,
    ):
        remotedesktop_intf = xdp.get_portal_iface(dbus_con, "RemoteDesktop")

        request = xdp.Request(dbus_con, remotedesktop_intf)
        response = request.call(
            "CreateSession",
            options={"session_handle_token": "session_token0"},
        )
        assert response
        assert response.response == 0

        session = xdp.Session.from_response(dbus_con, response)
        screencast_intf = xdp.get_portal_iface(dbus_con, "ScreenCast")
        request = xdp.Request(dbus_con, screencast_intf)

        with pytest.raises(dbus.exceptions.DBusException) as excinfo:
            request.call(
                "SelectSources",
                session_handle=session.handle,
                options=persistence_option,
            )

        e = excinfo.value
        assert e.get_dbus_name() == "org.freedesktop.portal.Error.InvalidArgument"
        assert e.get_dbus_message() == "Remote desktop sessions cannot persist"

        mock_intf = xdp.get_mock_iface(dbus_con)
        method_calls = mock_intf.GetMethodCalls("SelectSources")
        assert len(method_calls) == 0

        # The failed request must not stay exported on the bus
        with pytest.raises(dbus.exceptions.DBusException) as req_excinfo:
            request.request_interface.Close()
        assert (
            req_excinfo.value.get_dbus_name()
            == "org.freedesktop.DBus.Error.UnknownMethod"
        )

        # Check that the portal is still alive and responsive.
        xdp.check_version(dbus_con, "ScreenCast", 6)

    @pytest.mark.parametrize(
        "template_params",
        ({"screencast": {"version": 5}},),
    )
    def test_no_pipewire_serial_with_v5_backend(self, portals, dbus_con):
        # A version 5 backend predates pipewire-serial: the portal exposes
        # version 5 and the stream carries no pipewire-serial property.
        xdp.check_version(dbus_con, "ScreenCast", 5)

        screencast_intf = xdp.get_portal_iface(dbus_con, "ScreenCast")
        response = start_stream(dbus_con, screencast_intf)

        streams = response.results["streams"]
        assert len(streams) == 1
        _node_id, props = streams[0]
        assert "pipewire-serial" not in props
