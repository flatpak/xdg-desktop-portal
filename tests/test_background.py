# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
#
# This file is formatted with Python Black

import os
from contextlib import contextmanager
from pathlib import Path

import dbus
import pytest
from gi.repository import GLib

import tests.xdp_utils as xdp


@pytest.fixture
def required_templates():
    return {
        "background": {},
        "access": {},
    }


def get_instance_dir(xdp_app_info):
    return Path(os.environ["XDG_RUNTIME_DIR"]) / ".flatpak" / xdp_app_info.instance_id


@contextmanager
def create_instance_info_file(xdp_app_info):
    """Satisfy the assert on app_id in update_background_monitor_properties"""
    instance_dir = get_instance_dir(xdp_app_info)
    instance_dir.mkdir(parents=True, exist_ok=True)

    info_file = instance_dir / "info"
    info_file.write_text(
        f"[Application]\nname={xdp_app_info.app_id}\nruntime=org.freedesktop.Platform/x86_64/23.08\n"
    )

    yield

    info_file.unlink()


@contextmanager
def acquire_instance_running_lock(xdp_app_info):
    """Necessary in order to get flatpak_instance_is_running to return true"""
    import fcntl

    instance_dir = get_instance_dir(xdp_app_info)

    instance_dir.mkdir(parents=True, exist_ok=True)

    ref_file = instance_dir / ".ref"
    ref_file.touch()

    with open(instance_dir / ".ref", "r") as ref:
        fcntl.lockf(ref, fcntl.LOCK_SH)
        yield

    ref_file.unlink()


class TestBackground:
    def set_permission(self, dbus_con, app_id, permission):
        perm_store_intf = xdp.get_permission_store_iface(dbus_con)
        perm_store_intf.SetPermission(
            "background",
            True,
            "background",
            app_id,
            [permission],
        )

    def get_autostart_path(self, app_id):
        return Path(os.environ["XDG_CONFIG_HOME"]) / "autostart" / f"{app_id}.desktop"

    def get_autostart_keyfile(self, app_id):
        keyfile = GLib.KeyFile.new()

        desktop_file_path = self.get_autostart_path(app_id)
        with open(str(desktop_file_path.absolute())) as desktop_file:
            desktop_file_contents = desktop_file.read()

            assert keyfile.load_from_data(
                desktop_file_contents,
                len(desktop_file_contents),
                GLib.KeyFileFlags.NONE,
            )

        return keyfile

    def test_version(self, portals, dbus_con):
        xdp.check_version(dbus_con, "Background", 2)

    def test_request_background(self, portals, dbus_con, xdp_app_info):
        app_id = xdp_app_info.app_id
        background_intf = xdp.get_portal_iface(dbus_con, "Background")
        desktop_file = self.get_autostart_path(app_id)

        request = xdp.Request(dbus_con, background_intf)
        options = {
            "reason": "Testing portals",
        }
        response = request.call(
            "RequestBackground",
            parent_window="",
            options=options,
        )

        assert response
        assert response.response == 0
        assert response.results["background"]
        assert not response.results["autostart"]

        assert not desktop_file.exists()

    def test_autostart_desktopfile(self, portals, dbus_con, xdp_app_info):
        app_id = xdp_app_info.app_id
        background_intf = xdp.get_portal_iface(dbus_con, "Background")

        request = xdp.Request(dbus_con, background_intf)
        options = {
            "reason": "Testing portals",
            "autostart": True,
            "commandline": ["/bin/true", "test"],
            "dbus-activatable": True,
        }
        response = request.call(
            "RequestBackground",
            parent_window="",
            options=options,
        )

        assert response

        # Unsupported on snap and linyaps
        if isinstance(xdp_app_info, (xdp.AppInfoSnap, xdp.AppInfoLinyaps)):
            assert response.response == 2
            assert not response.results["autostart"]
            return

        assert response.response == 0
        assert response.results["background"]

        gapp_info = xdp_app_info.gapp_info()
        autostart_name = gapp_info.get_name() if gapp_info else app_id

        assert response.results["autostart"]
        keyfile = self.get_autostart_keyfile(app_id)
        assert keyfile.get_string("Desktop Entry", "Type") == "Application"
        assert keyfile.get_string("Desktop Entry", "Name") == autostart_name
        assert keyfile.get_string("Desktop Entry", "X-XDP-Autostart") == app_id
        assert keyfile.get_boolean("Desktop Entry", "DBusActivatable")

        exec = keyfile.get_string("Desktop Entry", "Exec")
        if isinstance(xdp_app_info, xdp.AppInfoFlatpak):
            assert exec == f"flatpak run --command=/bin/true {app_id} test"
        else:
            assert exec == "/bin/true test"

    @pytest.mark.parametrize("autostart_disable_option", [False, None])
    def test_autostart_disable(
        self, portals, dbus_con, xdp_app_info, autostart_disable_option
    ):
        app_id = xdp_app_info.app_id
        background_intf = xdp.get_portal_iface(dbus_con, "Background")
        desktop_file = self.get_autostart_path(app_id)

        reason = "Testing portals"
        assert not desktop_file.exists()

        request = xdp.Request(dbus_con, background_intf)
        options = {
            "reason": reason,
            "autostart": True,
        }
        response = request.call(
            "RequestBackground",
            parent_window="",
            options=options,
        )

        assert response

        # Unsupported on snap and linyaps
        if isinstance(xdp_app_info, (xdp.AppInfoSnap, xdp.AppInfoLinyaps)):
            assert response.response == 2
            assert not response.results["autostart"]
            return

        assert response.response == 0
        assert response.results["background"]
        assert response.results["autostart"]

        assert desktop_file.exists()

        request = xdp.Request(dbus_con, background_intf)
        options = {
            "reason": reason,
        }

        if autostart_disable_option is not None:
            options["autostart"] = autostart_disable_option

        response = request.call(
            "RequestBackground",
            parent_window="",
            options=options,
        )

        assert response
        assert response.response == 0
        assert response.results["background"]
        assert not response.results["autostart"]

        assert not desktop_file.exists()

    @pytest.mark.parametrize(
        "reason",
        [
            dbus.Array([], signature="s"),
            dbus.Boolean(True),
            dbus.Byte(0),
            dbus.ByteArray(b""),
            dbus.Dictionary({}, signature="ss"),
            dbus.Double(1.23),
            dbus.Int32(123456),
            "012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789"
            + "012345678901234567890123456789012345678901234567890123456789012345678901234567890123"
            + "456789012345678901234567890123456789012345678901234567890123456789012345678901234567"
            + "890123456789",
            dbus.Struct([0], signature="i"),
        ],
    )
    def test_request_invalid_reasons(self, portals, dbus_con, reason):
        options = {
            "reason": reason,
            "autostart": True,
            "commandline": ["/bin/true"],
            "dbus-activatable": True,
        }
        self.call_request_and_expect_invalid_argument(dbus_con, options)

    @pytest.mark.parametrize(
        "autostart",
        [
            dbus.Array([], signature="s"),
            dbus.Byte(0),
            dbus.ByteArray(b""),
            dbus.Dictionary({}, signature="ss"),
            dbus.Double(1.23),
            dbus.Int32(123456),
            dbus.String("true"),
            dbus.Struct([0], signature="i"),
        ],
    )
    def test_request_invalid_autostart(self, portals, dbus_con, autostart):
        options = {
            "reason": "test",
            "autostart": autostart,
            "commandline": ["/bin/true"],
            "dbus-activatable": True,
        }
        self.call_request_and_expect_invalid_argument(dbus_con, options)

    @pytest.mark.parametrize(
        "commandline",
        [
            dbus.Array([], signature="s"),
            [""],
            dbus.Boolean(True),
            dbus.Byte(0),
            dbus.ByteArray(b""),
            dbus.Dictionary({}, signature="ss"),
            dbus.Double(1.23),
            dbus.Int32(123456),
            dbus.String("true"),
        ],
    )
    def test_request_invalid_commandline(self, portals, dbus_con, commandline):
        options = {
            "reason": "test",
            "autostart": True,
            "commandline": commandline,
            "dbus-activatable": True,
        }
        self.call_request_and_expect_invalid_argument(dbus_con, options)

    @pytest.mark.parametrize(
        "dbus_activatable",
        [
            dbus.Array([], signature="s"),
            dbus.Byte(0),
            dbus.ByteArray(b""),
            dbus.Dictionary({}, signature="ss"),
            dbus.Double(1.23),
            dbus.Int32(123456),
            dbus.String("true"),
            dbus.Struct([0], signature="i"),
        ],
    )
    def test_request_invalid_dbus_activatable(
        self, portals, dbus_con, dbus_activatable
    ):
        options = {
            "reason": "test",
            "autostart": True,
            "commandline": ["/bin/true"],
            "dbus-activatable": dbus_activatable,
        }
        self.call_request_and_expect_invalid_argument(dbus_con, options)

    def test_reason_length_boundary(self, portals, dbus_con):
        """
        The length boundary is not specified in the spec, but we use this test
        to safeguard current behavior.
        """
        background_intf = xdp.get_portal_iface(dbus_con, "Background")

        request = xdp.Request(dbus_con, background_intf)
        options = {"reason": "a" * 256}

        response = request.call(
            "RequestBackground",
            parent_window="",
            options=options,
        )

        assert response
        assert response.response == 0

        request = xdp.Request(dbus_con, background_intf)
        options = {"reason": "a" * 257}

        self.call_request_and_expect_invalid_argument(dbus_con, options)

    def call_request_and_expect_invalid_argument(self, dbus_con, options):
        background_intf = xdp.get_portal_iface(dbus_con, "Background")

        request = xdp.Request(dbus_con, background_intf)
        with pytest.raises(dbus.exceptions.DBusException) as excinfo:
            request.call(
                "RequestBackground",
                parent_window="",
                options=options,
            )
        assert (
            excinfo.value.get_dbus_name()
            == "org.freedesktop.portal.Error.InvalidArgument"
        )

    @pytest.mark.parametrize(
        "template_params",
        (
            pytest.param(
                {"access": {"expect-close": True}},
            ),
        ),
    )
    def test_request_close(self, portals, xdp_app_info, dbus_con):
        if isinstance(xdp_app_info, xdp.AppInfoHost):
            pytest.skip("host apps bypass the permission store")

        app_id = xdp_app_info.app_id
        mock_intf = xdp.get_mock_iface(dbus_con)
        background_intf = xdp.get_portal_iface(dbus_con, "Background")
        request = xdp.Request(dbus_con, background_intf)

        # We can create conditions for cancellation by triggering a permission
        # request
        self.set_permission(dbus_con, app_id, "ask")

        # Technically racy, and valgrind is really slow
        request.schedule_close(3000 if xdp.is_valgrind() else 1000)

        options = {
            "reason": "reason",
        }
        response = request.call(
            "RequestBackground",
            parent_window="",
            options=options,
        )

        # It's a client-side close so no response should be returned
        assert response is None

        # Only true if the impl.Request was closed too
        assert request.closed

        # Check the impl portal was called with the right args
        method_calls = mock_intf.GetMethodCalls("AccessDialog")
        assert len(method_calls) == 1
        _, args = method_calls[-1]
        assert args[1] == app_id

    @pytest.mark.parametrize("template_params", ({"access": {"response": 1}},))
    def test_request_cancelled(self, portals, dbus_con, xdp_app_info):
        if isinstance(xdp_app_info, xdp.AppInfoHost):
            pytest.skip("host apps bypass the permission store")

        app_id = xdp_app_info.app_id
        mock_intf = xdp.get_mock_iface(dbus_con)
        background_intf = xdp.get_portal_iface(dbus_con, "Background")
        request = xdp.Request(dbus_con, background_intf)

        # We can create conditions for cancellation by triggering a permission
        # request
        self.set_permission(dbus_con, app_id, "ask")

        options = {
            "reason": "reason",
        }
        response = request.call(
            "RequestBackground",
            parent_window="",
            options=options,
        )

        assert response
        assert response.response == 1

        # Check the impl portal was called with the right args
        method_calls = mock_intf.GetMethodCalls("AccessDialog")
        assert len(method_calls) == 1
        _, args = method_calls[-1]
        assert args[1] == app_id

        assert not response.results["background"]
        assert not response.results["autostart"]

    def test_set_state(self, portals, dbus_con, xdp_app_info):
        if isinstance(xdp_app_info, (xdp.AppInfoHost, xdp.AppInfoSnap)):
            pytest.skip("Host and Snap applications cannot set background state")

        background_intf = xdp.get_portal_iface(dbus_con, "Background")

        # Create info file and lock to get update_background_monitor_properties
        # happy
        with (
            create_instance_info_file(xdp_app_info),
            acquire_instance_running_lock(xdp_app_info),
        ):
            status_string = "Number crunching"

            background_intf.SetStatus({"message": status_string})

            monitor = dbus_con.get_object(
                "org.freedesktop.background.Monitor",
                "/org/freedesktop/background/monitor",
            )
            props = dbus.Interface(monitor, "org.freedesktop.DBus.Properties")
            apps = props.Get("org.freedesktop.background.Monitor", "BackgroundApps")

            assert len(apps) == 1
            assert apps[0]["app_id"] == xdp_app_info.app_id
            assert apps[0]["instance"] == xdp_app_info.instance_id
            assert apps[0]["message"] == status_string

    @pytest.mark.parametrize(
        "status",
        [
            dbus.Array([], signature="s"),
            dbus.Boolean(True),
            dbus.Byte(0),
            dbus.ByteArray(b""),
            dbus.Dictionary({}, signature="ss"),
            dbus.Double(1.23),
            dbus.Int32(123456),
            dbus.Struct([0], signature="i"),
        ],
    )
    def test_set_invalid_state(self, portals, dbus_con, xdp_app_info, status):
        if isinstance(xdp_app_info, (xdp.AppInfoHost, xdp.AppInfoSnap)):
            pytest.skip("Host and Snap applications cannot set background state")

        background_intf = xdp.get_portal_iface(dbus_con, "Background")

        # Create info file and lock to get update_background_monitor_properties
        # happy
        with (
            create_instance_info_file(xdp_app_info),
            acquire_instance_running_lock(xdp_app_info),
        ):
            with pytest.raises(dbus.exceptions.DBusException) as excinfo:
                background_intf.SetStatus({"message": status})

            assert (
                excinfo.value.get_dbus_name()
                == "org.freedesktop.portal.Error.InvalidArgument"
            )

    def test_set_state_length_boundary(self, portals, dbus_con, xdp_app_info):
        if isinstance(xdp_app_info, (xdp.AppInfoHost, xdp.AppInfoSnap)):
            pytest.skip("Host and Snap applications cannot set background state")

        background_intf = xdp.get_portal_iface(dbus_con, "Background")

        # Create info file and lock to get update_background_monitor_properties
        # happy
        with (
            create_instance_info_file(xdp_app_info),
            acquire_instance_running_lock(xdp_app_info),
        ):
            status_string = "0" * 96

            background_intf.SetStatus({"message": status_string})

            monitor = dbus_con.get_object(
                "org.freedesktop.background.Monitor",
                "/org/freedesktop/background/monitor",
            )
            props = dbus.Interface(monitor, "org.freedesktop.DBus.Properties")
            apps = props.Get("org.freedesktop.background.Monitor", "BackgroundApps")

            assert len(apps) == 1
            assert apps[0]["app_id"] == xdp_app_info.app_id
            assert apps[0]["instance"] == xdp_app_info.instance_id
            assert apps[0]["message"] == status_string

            status_string = "0" * 97

            with pytest.raises(dbus.exceptions.DBusException) as excinfo:
                background_intf.SetStatus({"message": status_string})

            assert (
                excinfo.value.get_dbus_name()
                == "org.freedesktop.portal.Error.InvalidArgument"
            )
            assert (
                "Status message is longer than 96 characters"
                in excinfo.value.get_dbus_message()
            )
