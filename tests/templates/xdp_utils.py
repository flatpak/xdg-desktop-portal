# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
#
# This file is formatted with Python Black

import logging
from collections.abc import Callable
from typing import NamedTuple

import dbus
import dbusmock
from gi.repository import GLib


def init_logger(name: str) -> logging.Logger:
    """
    Common logging setup for the impl.portal templates. Use as:

        >>> from tests.templates.xdp_utils import init_logger
        >>> logger = init_logger(__name__)
        >>> logger.debug("foo")

    """
    logging.basicConfig(
        format="%(levelname).1s|%(name)s: %(message)s", level=logging.DEBUG
    )
    logger = logging.getLogger(f"templates.{name}")
    logger.setLevel(logging.DEBUG)
    return logger


logger = init_logger("utils")


class Response(NamedTuple):
    response: int
    results: dict


class ImplRequest:
    """
    Implementation of an ``org.freedesktop.impl.portal.Request`` object exposed
    on the object path ``handle``.

    The dbus method implementations need to be invoked asynchronously and the
    async callbacks must be passed in ``cb_success`` and ``cb_error``.

    The request either waits until it is closed by x-d-p (``wait_for_close``) or
    responds to the request (``respond``).
    """

    def __init__(
        self,
        mock: dbusmock.DBusMockObject,
        busname: str,
        handle: str,
        logger: logging.Logger,
        cb_success: Callable,
        cb_error: Callable,
        request_version: int = 2,
        export_delay: int = 0,
        interface: str = "org.freedesktop.impl.portal.Request",
    ):
        self.mock = mock
        bus = mock.connection
        proxy = bus.get_object(busname, handle)
        self.mock_interface = dbus.Interface(proxy, dbusmock.MOCK_IFACE)
        self.handle = handle
        self.logger = logger
        self.cb_success = cb_success
        self.cb_error = cb_error
        self.request_version = request_version
        self.export_delay = export_delay
        self.interface = interface

    def respond(
        self,
        response: Callable | Response,
        delay: int = 0,
        done_cb: Callable | None = None,
    ) -> None:
        def reply():
            nonlocal response
            res = None
            logger.debug(f"Request {self.handle}: trying to reply")
            if callable(response):
                try:
                    res = response()
                except dbus.exceptions.DBusException as e:
                    logger.critical(
                        f"Request {self.handle}: failed getting response: {e}"
                    )
                    self.cb_error(e)
                    self._unexport()
                    return
            else:
                res = response

            assert res
            logger.debug(f"Request {self.handle}: replying {res}")

            self.cb_success(res.response, res.results)
            self._unexport()

            if done_cb:
                done_cb()

        def start():
            self._export()

            if delay > 0:
                logger.debug(f"Request {self.handle}: scheduling delay of {delay}ms")
                GLib.timeout_add(delay, reply)
            else:
                reply()

        if self.export_delay > 0:
            logger.debug(
                f"Request {self.handle}: delaying export by {self.export_delay}ms"
            )
            GLib.timeout_add(self.export_delay, start)
        else:
            start()

    def wait_for_close(
        self,
        close_callback: Callable | None = None,
    ) -> None:
        def closed():
            logger.debug(f"Request {self.handle}: closed")

            self.mock.EmitSignal(
                "org.freedesktop.impl.portal.Mock",
                "RequestClosed",
                "s",
                (self.handle,),
            )

            if close_callback:
                try:
                    close_callback()
                except dbus.exceptions.DBusException as e:
                    logger.critical(
                        f"Request {self.handle}: failed running close callback: {e}"
                    )
                    self.cb_error(e)
                    self._unexport()
                    return

            response = Response(2, {})
            self.cb_success(response.response, response.results)
            self._unexport()

        def cb_methodcall(name, args):
            if name == "Close":
                closed()

        self.mock_interface.connect_to_signal("MethodCalled", cb_methodcall)

        if self.export_delay > 0:
            logger.debug(
                f"Request {self.handle}: delaying export by {self.export_delay}ms"
            )
            GLib.timeout_add(self.export_delay, self._export)
        else:
            self._export()

        logger.debug(f"Request {self.handle}: waiting for x-d-p to call close")

    def respond_and_wait_for_close(self, response: Response, delay: int = 0) -> None:
        """
        Exports the request and responds after ``delay`` milliseconds, and keeps
        the request exported until x-d-p closes it, as a backend does whose
        request stands for something which lasts after the method call
        returned, like an inhibition.
        """

        def cb_methodcall(name, args):
            if name == "Close":
                logger.debug(f"Request {self.handle}: closed")
                self.mock.EmitSignal(
                    "org.freedesktop.impl.portal.Mock",
                    "RequestClosed",
                    "s",
                    (self.handle,),
                )
                self._unexport()

        def reply():
            self._export()

            logger.debug(f"Request {self.handle}: replying {response}")
            self.mock_interface.connect_to_signal("MethodCalled", cb_methodcall)
            self.cb_success(response.response, response.results)

        if delay > 0:
            logger.debug(f"Request {self.handle}: scheduling delay of {delay}ms")
            GLib.timeout_add(delay, reply)
        else:
            reply()

    def _export(self):
        # In the future we can pass a class extending
        # dbusmock.mockobject.DBusMockObject as mock_class to avoid going
        # through the mock MethodCalled signal
        properties = {}
        if self.request_version >= 2:
            properties["version"] = dbus.UInt32(self.request_version)

        self.mock.AddObject(
            path=self.handle,
            interface=self.interface,
            properties=properties,
            methods=[
                (
                    "Close",
                    "",
                    "",
                    "",
                )
            ],
        )

        if self.request_version >= 2:
            request_obj = dbusmock.get_object(self.handle)
            request_obj.EmitSignal(
                interface=self.interface,
                name="Created",
                signature="",
                sigargs=(),
            )

    def _unexport(self):
        self.mock.RemoveObject(self.handle)

    def __str__(self):
        return f"ImplRequest {self.handle}"


class ImplSession:
    """
    Implementation of a org.freedesktop.impl.portal.Session object. Do not
    instantiate this directly, instead use ``ImplSession.export()``. Typically
    like this:

        >>> s = ImplSession.export(mock, "org.freedesktop.impl.portal.Test", "/path/foo")

    Where the test or the backend implementation relies on the Closed() method
    of the ImplSession, provide a callback to be invoked.

        >>> r.export(close_callback=my_callback)

    Note that the latter only works if the test invokes methods
    asynchronously.

    .. attribute:: closed

        Set to True if the Close() method on the Session was invoked

    .. attribute:: handle

        The session's object path

    """

    def __init__(
        self,
        mock: dbusmock.DBusMockObject,
        busname: str,
        handle: str,
        app_id: str,
        session_version: int = 2,
        export_delay: int = 0,
    ):
        self.mock = mock  # the main mock object
        self.handle = handle
        self.app_id = app_id
        self.closed = False
        self._close_callback: Callable | None = None
        self.session_version = session_version
        self.export_delay = export_delay

        self.mock_object: dbusmock.DBusMockObject | None = None

        bus = mock.connection
        proxy = bus.get_object(busname, handle)
        mock_interface = dbus.Interface(proxy, dbusmock.MOCK_IFACE)

        # Register for the Close() call on the impl.Session. If it gets
        # called, use the side-channel SessionClosed signal so we can notify
        # the test that the impl.Session was actually closed by the
        # xdg-desktop-portal
        def cb_methodcall(name, args):
            if name == "Close":
                self.closed = True
                logger.debug(f"Session.Close() on {self.handle}")
                if self._close_callback:
                    self._close_callback()
                self.mock.EmitSignal(
                    "org.freedesktop.impl.portal.Mock",
                    "SessionClosed",
                    "s",
                    (self.handle,),
                )
                self._unexport()

        mock_interface.connect_to_signal("MethodCalled", cb_methodcall)

    def export(
        self,
        close_callback: Callable | None = None,
    ) -> "ImplSession":
        """
        Create the session on the bus. If ``close_callback`` is not None, that
        callback will be invoked in response to the Close() method called on
        this object.
        """
        self._close_callback = close_callback

        if self.export_delay > 0:
            logger.debug(
                f"Session {self.handle}: delaying export by {self.export_delay}ms"
            )
            GLib.timeout_add(self.export_delay, self._do_export)
        else:
            self._do_export()

        return self

    def _do_export(self):
        properties = {}
        if self.session_version >= 2:
            properties["version"] = dbus.UInt32(self.session_version)

        self.mock.AddObject(
            path=self.handle,
            interface="org.freedesktop.impl.portal.Session",
            properties=properties,
            methods=[
                (
                    "Close",
                    "",
                    "",
                    "",
                )
            ],
        )
        # This is a bit awkward. We need our session's DBusMockObject for
        # EmitSignal of impl.portal.Session.Close. This is available in
        # dbusmock.get_object() since our template runs as part of the server.
        #
        # In theory, EmitSignal should work on self.mock_interface but
        # it doesn't and I can't figure out why.
        self.mock_object = dbusmock.get_object(self.handle)

        if self.session_version >= 2:
            self.mock_object.EmitSignal(
                interface="org.freedesktop.impl.portal.Session",
                name="Created",
                signature="",
                sigargs=(),
            )

    def _unexport(self):
        self.mock.RemoveObject(path=self.handle)

    def close(self):
        """
        Send out Closed signal and remove this session from the bus.
        """
        assert self.mock_object is not None, "Session was never exported"
        logger.debug(f"Signal Session.Closed on {self.handle}")
        self.mock_object.EmitSignal(
            interface="org.freedesktop.impl.portal.Session",
            name="Closed",
            signature="",
            sigargs=(),
        )
        self.closed = True
        self._unexport()

    def __str__(self):
        return f"ImplSession {self.handle}"
