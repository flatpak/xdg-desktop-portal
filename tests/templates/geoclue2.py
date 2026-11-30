# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
# mypy: disable-error-code="misc"

import dbus
import dbus.service
from dbusmock import mockobject

from tests.templates.xdp_utils import init_logger

BUS_NAME = "org.freedesktop.GeoClue2"
MAIN_OBJ = "/org/freedesktop/GeoClue2/Manager"
MAIN_IFACE = "org.freedesktop.GeoClue2.Manager"
CLIENT_IFACE = "org.freedesktop.GeoClue2.Client"
LOCATION_IFACE = "org.freedesktop.GeoClue2.Location"
MOCK_IFACE = "org.freedesktop.GeoClue2.Mock"
SYSTEM_BUS = True
VERSION = 1

logger = init_logger(__name__)


class GeoClueLocation(mockobject.DBusMockObject):
    @dbus.service.method(
        dbus.PROPERTIES_IFACE,
        in_signature="s",
        out_signature="a{sv}",
    )
    def GetAll(self, interface_name, *args, **kwargs):
        self.EmitSignal(
            MOCK_IFACE,
            "LocationRead",
            "o",
            [dbus.ObjectPath(self.path)],
        )
        return super().GetAll(interface_name, *args, **kwargs)


class GeoClueClient(mockobject.DBusMockObject):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)

        self.started = False
        self.location = 0
        self.current_location_path = None
        self.data = {"Latitude": 0, "Longitude": 0, "Accuracy": 0}

    @dbus.service.method(
        CLIENT_IFACE,
        in_signature="",
        out_signature="",
    )
    def Start(self):
        logger.debug("Start()")
        self.started = True
        self.ChangeLocation(self.data)

    @dbus.service.method(
        CLIENT_IFACE,
        in_signature="",
        out_signature="",
    )
    def Stop(self):
        logger.debug("Stop()")
        self.started = False
        if self.current_location_path is not None:
            self.RemoveObject(self.current_location_path)
            self.current_location_path = None
        self.EmitSignal(MOCK_IFACE, "ClientStopped", "", [])

    @dbus.service.method(
        MOCK_IFACE,
        in_signature="a{sv}",
        out_signature="",
    )
    def ChangeLocation(self, data):
        logger.debug(f"ChangeLocation({data})")

        self.data = data

        if not self.started:
            return

        old_path = self.current_location_path or "/"
        self.location = self.location + 1
        new_path = f"/org/freedesktop/GeoClue2/Location/{self.location}"
        self.current_location_path = new_path

        self.AddObject(
            new_path,
            LOCATION_IFACE,
            {
                "Latitude": data["Latitude"],
                "Longitude": data["Longitude"],
                "Accuracy": data["Accuracy"],
            },
            [],
            mock_class=GeoClueLocation,
        )

        if old_path != "/":
            self.RemoveObject(old_path)

        self.EmitSignal(
            CLIENT_IFACE,
            "LocationUpdated",
            "oo",
            [
                dbus.ObjectPath(old_path),
                dbus.ObjectPath(new_path),
            ],
        )


def load(mock, parameters=None):
    parameters = parameters or {}

    mock.AddMethods(
        MAIN_IFACE,
        [
            (
                "GetClient",
                "",
                "o",
                'ret = dbus.ObjectPath("/org/freedesktop/GeoClue2/Client/1")',
            ),
        ],
    )
    mock.AddObject(
        "/org/freedesktop/GeoClue2/Client/1",
        CLIENT_IFACE,
        {
            "DesktopId": "",
            "DistanceThreshold": 0,
            "TimeThreshold": 0,
            "RequestedAccuracyLevel": 0,
        },
        [],
        mock_class=GeoClueClient,
    )
