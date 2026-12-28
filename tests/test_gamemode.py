# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
#
# This file is formatted with Python Black

import os
import subprocess

import dbus
import dbusmock
import pytest

import tests.xdp_utils as xdp

GAMEMODE_BACKEND_NAME = "com.feralinteractive.GameMode"
GAMEMODE_BACKEND_OBJ = "/com/feralinteractive/GameMode"


@pytest.fixture
def xdp_app_info() -> xdp.AppInfo:
    return xdp.AppInfoHost()


@pytest.fixture
def required_templates():
    return {"gamemode": {}}


@pytest.fixture
def live_pids():
    # The portal maps PIDs against the caller's pid namespace via /proc,
    # so every PID passed to the GameMode portal must refer to a real, live
    # process owned by the current user.
    child = subprocess.Popen(["sleep", "60"])
    try:
        yield os.getpid(), child.pid
    finally:
        child.terminate()
        child.wait()


def get_gamemode_mock(dbus_con: dbus.Bus) -> dbus.Interface:
    obj = dbus_con.get_object(GAMEMODE_BACKEND_NAME, GAMEMODE_BACKEND_OBJ)
    return dbus.Interface(obj, dbusmock.MOCK_IFACE)


class TestGameMode:
    def test_version(self, portals, dbus_con):
        xdp.check_version(dbus_con, "GameMode", 4)

    @pytest.mark.parametrize(
        "portal_method,backend_method",
        [
            ("QueryStatusByPid", "QueryStatusByPID"),
            ("RegisterGameByPid", "RegisterGameByPID"),
            ("UnregisterGameByPid", "UnregisterGameByPID"),
        ],
    )
    def test_by_pid_forwards_target_and_requester(
        self, portals, dbus_con, live_pids, portal_method, backend_method
    ):
        gamemode_intf = xdp.get_portal_iface(dbus_con, "GameMode")
        mock_intf = get_gamemode_mock(dbus_con)

        target, requester = live_pids

        # With requester != 0 the portal must forward (target, requester)
        # to the backend, not (requester, 0).
        result = getattr(gamemode_intf, portal_method)(target, requester)
        assert int(result) == 1

        method_calls = mock_intf.GetMethodCalls(backend_method)
        assert len(method_calls) > 0
        _, args = method_calls[-1]
        assert [int(a) for a in args] == [target, requester]

    @pytest.mark.parametrize(
        "portal_method,backend_method",
        [
            ("QueryStatus", "QueryStatus"),
            ("RegisterGame", "RegisterGame"),
            ("UnregisterGame", "UnregisterGame"),
        ],
    )
    def test_single_pid(self, portals, dbus_con, portal_method, backend_method):
        gamemode_intf = xdp.get_portal_iface(dbus_con, "GameMode")
        mock_intf = get_gamemode_mock(dbus_con)

        pid = os.getpid()

        result = getattr(gamemode_intf, portal_method)(pid)
        assert int(result) == 1

        method_calls = mock_intf.GetMethodCalls(backend_method)
        assert len(method_calls) > 0
        _, args = method_calls[-1]
        assert [int(a) for a in args] == [pid]
