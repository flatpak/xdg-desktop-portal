# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
#
# This file is formatted with Python Black
# mypy: disable-error-code="misc"

import dbus.service

from tests.templates.xdp_utils import ImplRequest, Response, init_logger

BUS_NAME = "xyz.iinuwa.credentialsd.Credentials"
MAIN_OBJ = "/org/freedesktop/portal/desktop"
SYSTEM_BUS = False
MAIN_IFACE = "org.freedesktop.handler.portal.experimental.Credential"


logger = init_logger(__name__)


def load(mock, parameters=None):
    parameters = parameters or {}

    logger.debug(f"Loading parameters: {parameters}")

    mock.expect_close = parameters.get("expect-close", False)
    mock.request_export_delay = parameters.get("request-export-delay", 0)


def handle_request(mock, options, cb_success, cb_error):
    request = ImplRequest(
        mock,
        BUS_NAME,
        options["request_handle"],
        logger,
        cb_success,
        cb_error,
        request_version=1,
        export_delay=mock.request_export_delay,
        interface="org.freedesktop.handler.portal.experimental.Request",
    )
    if mock.expect_close:
        request.wait_for_close()
    else:
        request.respond(Response(0, {}))


@dbus.service.method(
    MAIN_IFACE,
    in_signature="sssa{sv}s",
    out_signature="ua{sv}",
    async_callbacks=("cb_success", "cb_error"),
)
def CreateCredential(
    self, parent_window, origin, cred_type, options, app_id, cb_success, cb_error
):
    logger.debug(
        f"CreateCredential({parent_window}, {origin}, {cred_type}, {options}, {app_id})"
    )
    handle_request(self, options, cb_success, cb_error)


@dbus.service.method(
    MAIN_IFACE,
    in_signature="ssa{sv}s",
    out_signature="ua{sv}",
    async_callbacks=("cb_success", "cb_error"),
)
def GetCredential(self, parent_window, origin, options, app_id, cb_success, cb_error):
    logger.debug(f"GetCredential({parent_window}, {origin}, {options}, {app_id})")
    handle_request(self, options, cb_success, cb_error)
