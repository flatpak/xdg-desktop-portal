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

STATUS_STRING_MAX_LENGTH = 96  # According to the spec
REASON_STRING_MAX_LENGTH = 256  # Implementation detail, not part of spec


@pytest.fixture
def required_templates():
    return {
        "background": {},
        "access": {},
    }


def get_autostart_path(app_id):
    return Path(os.environ["XDG_CONFIG_HOME"]) / "autostart" / f"{app_id}.desktop"


def get_autostart_keyfile(app_id):
    keyfile = GLib.KeyFile.new()

    desktop_file_path = get_autostart_path(app_id)
    with open(str(desktop_file_path.absolute())) as desktop_file:
        desktop_file_contents = desktop_file.read()

        assert keyfile.load_from_data(
            desktop_file_contents,
            len(desktop_file_contents),
            GLib.KeyFileFlags.NONE,
        )

    return keyfile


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


def call_request(dbus_con, options):
    background_intf = xdp.get_portal_iface(dbus_con, "Background")

    request = xdp.Request(dbus_con, background_intf)

    return request.call(
        "RequestBackground",
        parent_window="",
        options=options,
    )


def call_request_and_expect_invalid_argument(dbus_con, options):
    with pytest.raises(dbus.exceptions.DBusException) as excinfo:
        call_request(dbus_con, options)

    assert (
        excinfo.value.get_dbus_name() == "org.freedesktop.portal.Error.InvalidArgument"
    )


def set_permission(dbus_con, app_id, permission):
    perm_store_intf = xdp.get_permission_store_iface(dbus_con)
    perm_store_intf.SetPermission(
        "background",
        True,
        "background",
        app_id,
        [permission],
    )


def get_permission(dbus_con, app_id):
    perm_store_intf = xdp.get_permission_store_iface(dbus_con)
    return perm_store_intf.GetPermission("background", "background", app_id)


def expect_access_dialog_invoked_for_app_id(dbus_con, app_id):
    """Check the dialog was called with the right args"""
    mock_intf = xdp.get_mock_iface(dbus_con)
    method_calls = mock_intf.GetMethodCalls("AccessDialog")
    assert len(method_calls) == 1
    _, args = method_calls[-1]
    assert args[1] == app_id


def get_background_apps(dbus_con):
    monitor = dbus_con.get_object(
        "org.freedesktop.background.Monitor",
        "/org/freedesktop/background/monitor",
    )
    props = dbus.Interface(monitor, "org.freedesktop.DBus.Properties")
    return props.Get("org.freedesktop.background.Monitor", "BackgroundApps")


class TestBackground:
    def test_version(self, portals, dbus_con):
        xdp.check_version(dbus_con, "Background", 2)

    def test_request_background(self, portals, dbus_con, xdp_app_info):
        desktop_file = get_autostart_path(xdp_app_info.app_id)

        response = call_request(dbus_con, {"reason": "Testing portals"})

        assert response
        assert response.response == 0
        assert response.results["background"]
        assert not response.results["autostart"]

        assert not desktop_file.exists()

    def test_autostart_desktopfile(self, portals, dbus_con, xdp_app_info):
        response = call_request(
            dbus_con,
            {
                "reason": "Testing portals",
                "autostart": True,
                "commandline": ["/bin/true", "test"],
                "dbus-activatable": True,
            },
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
        app_id = xdp_app_info.app_id
        autostart_name = gapp_info.get_name() if gapp_info else app_id

        assert response.results["autostart"]
        keyfile = get_autostart_keyfile(app_id)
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
        desktop_file = get_autostart_path(xdp_app_info.app_id)
        assert not desktop_file.exists()

        reason = "Testing portals"

        response = call_request(
            dbus_con,
            {
                "reason": reason,
                "autostart": True,
            },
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
        options = {
            "reason": reason,
        }

        if autostart_disable_option is not None:
            options["autostart"] = autostart_disable_option

        response = call_request(dbus_con, options)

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
            # Arbitrary long invalid value carried over from the original test
            "012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789"
            + "012345678901234567890123456789012345678901234567890123456789012345678901234567890123"
            + "456789012345678901234567890123456789012345678901234567890123456789012345678901234567"
            + "890123456789",
            dbus.Struct([0], signature="i"),
        ],
    )
    def test_request_invalid_reasons(self, portals, dbus_con, reason):
        call_request_and_expect_invalid_argument(
            dbus_con,
            {
                "reason": reason,
                "autostart": True,
                "commandline": ["/bin/true"],
                "dbus-activatable": True,
            },
        )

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
        call_request_and_expect_invalid_argument(
            dbus_con,
            {
                "reason": "test",
                "autostart": autostart,
                "commandline": ["/bin/true"],
                "dbus-activatable": True,
            },
        )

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
        call_request_and_expect_invalid_argument(
            dbus_con,
            {
                "reason": "test",
                "autostart": True,
                "commandline": commandline,
                "dbus-activatable": True,
            },
        )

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
        call_request_and_expect_invalid_argument(
            dbus_con,
            {
                "reason": "test",
                "autostart": True,
                "commandline": ["/bin/true"],
                "dbus-activatable": dbus_activatable,
            },
        )

    def test_reason_length_boundary(self, portals, dbus_con):
        """
        The length boundary is not specified in the spec, but we use this test
        to safeguard current behavior.
        """
        response = call_request(dbus_con, {"reason": "a" * REASON_STRING_MAX_LENGTH})

        assert response
        assert response.response == 0

        call_request_and_expect_invalid_argument(
            dbus_con, {"reason": "a" * (REASON_STRING_MAX_LENGTH + 1)}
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
        background_intf = xdp.get_portal_iface(dbus_con, "Background")
        request = xdp.Request(dbus_con, background_intf)

        # We can create conditions for cancellation by triggering a permission
        # request
        set_permission(dbus_con, app_id, "ask")

        options = {
            "reason": "reason",
        }
        response = request.call(
            "RequestBackground",
            parent_window="",
            options=options,
            reply_handler=lambda handle: request.schedule_close(1000),
        )

        # It's a client-side close so no response should be returned
        assert response is None

        # Only true if the impl.Request was closed too
        assert request.closed

        expect_access_dialog_invoked_for_app_id(dbus_con, app_id)

    @pytest.mark.parametrize("template_params", ({"access": {"response": 1}},))
    def test_request_permission_ask_rejected(self, portals, dbus_con, xdp_app_info):
        if isinstance(xdp_app_info, xdp.AppInfoHost):
            pytest.skip("host apps bypass the permission store")

        app_id = xdp_app_info.app_id

        # We can create conditions for cancellation by triggering a permission
        # request
        set_permission(dbus_con, app_id, "ask")

        response = call_request(dbus_con, {"reason": "reason"})

        assert response
        assert response.response == 1
        assert not response.results["background"]
        assert not response.results["autostart"]

        expect_access_dialog_invoked_for_app_id(dbus_con, app_id)

    @pytest.mark.parametrize("template_params", ({"access": {"response": 0}},))
    def test_request_permission_ask_granted(self, portals, dbus_con, xdp_app_info):
        if isinstance(xdp_app_info, xdp.AppInfoHost):
            pytest.skip("host apps bypass the permission store")

        app_id = xdp_app_info.app_id

        set_permission(dbus_con, app_id, "ask")

        response = call_request(dbus_con, {"reason": "reason"})

        assert response
        assert response.response == 0
        assert response.results["background"]
        assert not response.results["autostart"]

        # Check the impl portal was called with the right args
        mock_intf = xdp.get_mock_iface(dbus_con)
        method_calls = mock_intf.GetMethodCalls("AccessDialog")
        assert len(method_calls) == 1
        _, args = method_calls[-1]
        assert args[1] == app_id

    @pytest.mark.parametrize("template_params", ({"access": {"response": 2}},))
    def test_request_permission_ask_other(self, portals, dbus_con, xdp_app_info):
        if isinstance(xdp_app_info, xdp.AppInfoHost):
            pytest.skip("host apps bypass the permission store")

        app_id = xdp_app_info.app_id

        set_permission(dbus_con, app_id, "ask")

        response = call_request(dbus_con, {"reason": "reason"})

        assert response
        assert response.response == 1
        assert not response.results["background"]
        assert not response.results["autostart"]

        # Check the impl portal was called with the right args
        mock_intf = xdp.get_mock_iface(dbus_con)
        method_calls = mock_intf.GetMethodCalls("AccessDialog")
        assert len(method_calls) == 1
        _, args = method_calls[-1]
        assert args[1] == app_id

    def test_request_permission_unset(self, portals, dbus_con, xdp_app_info):
        if isinstance(xdp_app_info, xdp.AppInfoHost):
            pytest.skip("host apps bypass the permission store")

        app_id = xdp_app_info.app_id

        set_permission(dbus_con, app_id, "unset")

        response = call_request(dbus_con, {"reason": "reason"})

        assert response
        assert response.response == 0
        assert response.results["background"]
        assert not response.results["autostart"]

        assert get_permission(dbus_con, app_id) == ["yes"]

    def test_request_permission_yes(self, portals, dbus_con, xdp_app_info):
        if isinstance(xdp_app_info, xdp.AppInfoHost):
            pytest.skip("host apps bypass the permission store")

        set_permission(dbus_con, xdp_app_info.app_id, "yes")

        response = call_request(dbus_con, {"reason": "reason"})

        assert response
        assert response.response == 0
        assert response.results["background"]
        assert not response.results["autostart"]

    def test_request_permission_no(self, portals, dbus_con, xdp_app_info):
        if isinstance(xdp_app_info, xdp.AppInfoHost):
            pytest.skip("host apps bypass the permission store")

        set_permission(dbus_con, xdp_app_info.app_id, "no")

        response = call_request(dbus_con, {"reason": "reason"})

        assert response
        assert response.response == 1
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

            apps = get_background_apps(dbus_con)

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
            status_string = "0" * STATUS_STRING_MAX_LENGTH

            background_intf.SetStatus({"message": status_string})

            apps = get_background_apps(dbus_con)

            assert len(apps) == 1
            assert apps[0]["app_id"] == xdp_app_info.app_id
            assert apps[0]["instance"] == xdp_app_info.instance_id
            assert apps[0]["message"] == status_string

            status_string = "0" * (STATUS_STRING_MAX_LENGTH + 1)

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

    def test_set_state_on_host_and_snap_applications(
        self, portals, dbus_con, xdp_app_info
    ):
        if not isinstance(xdp_app_info, (xdp.AppInfoHost, xdp.AppInfoSnap)):
            pytest.skip("Only snap and host applications are compatible with this test")

        background_intf = xdp.get_portal_iface(dbus_con, "Background")

        with pytest.raises(dbus.exceptions.DBusException) as excinfo:
            background_intf.SetStatus({"message": "Number crunching"})

        if isinstance(xdp_app_info, xdp.AppInfoSnap):
            assert (
                excinfo.value.get_dbus_name() == "org.freedesktop.portal.Error.Failed"
            )
            assert (
                "No sandboxed instance of the application found"
                in excinfo.value.get_dbus_message()
            )

            return

        if isinstance(xdp_app_info, xdp.AppInfoHost):
            assert (
                excinfo.value.get_dbus_name()
                == "org.freedesktop.portal.Error.NotAllowed"
            )
            assert (
                "Only sandboxed applications can set background status"
                in excinfo.value.get_dbus_message()
            )

            return
