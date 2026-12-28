# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
#
# This file is formatted with Python Black
# mypy: disable-error-code="misc"

import dbus

from tests.templates.xdp_utils import init_logger

BUS_NAME = "com.feralinteractive.GameMode"
MAIN_OBJ = "/com/feralinteractive/GameMode"
MAIN_IFACE = "com.feralinteractive.GameMode"
SYSTEM_BUS = False

logger = init_logger(__name__)


def load(mock, parameters=None):
    parameters = parameters or {}

    logger.debug(f"Loading parameters: {parameters}")

    mock.AddProperties(
        MAIN_IFACE,
        dbus.Dictionary(
            {
                "ClientCount": dbus.Int32(parameters.get("client-count", 0)),
                "Active": dbus.Boolean(parameters.get("active", False)),
            }
        ),
    )

    mock.AddMethods(
        MAIN_IFACE,
        [
            ("QueryStatus", "i", "i", "ret = dbus.Int32(1)"),
            ("RegisterGame", "i", "i", "ret = dbus.Int32(1)"),
            ("UnregisterGame", "i", "i", "ret = dbus.Int32(1)"),
            ("QueryStatusByPID", "ii", "i", "ret = dbus.Int32(1)"),
            ("RegisterGameByPID", "ii", "i", "ret = dbus.Int32(1)"),
            ("UnregisterGameByPID", "ii", "i", "ret = dbus.Int32(1)"),
        ],
    )
