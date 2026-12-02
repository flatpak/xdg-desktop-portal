# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
"""A request-scoped Varlink peer for the public model portal tests."""

import base64
import fcntl
import json
import socketserver
import threading
from collections import defaultdict


class ModelDaemon(socketserver.ThreadingUnixStreamServer):
    daemon_threads = True

    def __init__(self, address):
        super().__init__(address, Handler)
        self.calls = defaultdict(list)
        self.media = []
        self.method_to_stall_on_arrival = None
        self.release = threading.Event()
        self.failure = None
        self.prompt = False
        self.session_lock = threading.Lock()
        self.session_count = 0
        self.permissions = {}

    def replies(self, method, params):
        if method == "GetUseCaseAvailability":
            yield {
                "availability": {
                    "is_available": True,
                    "code": "available",
                    "reason": "available",
                }
            }
        elif method == "CreateSession":
            with self.session_lock:
                self.session_count += 1
                index = self.session_count
                session_id = "private-id" if index == 1 else f"private-{index}"
            yield {
                "session_id": session_id,
                "profile_id": "profile",
                "request_scoped_cancellation": True,
            }
        elif method == "StreamTranscribeClips":
            yield {"clip_index": 0, "token": "hello", "clip_done": False}
            yield {"clip_index": 0, "token": " world", "clip_done": True}
            yield {"clip_index": 1, "token": "", "clip_done": True}
        elif method == "StreamTranscribe":
            yield {"token": "hello"}
            yield {"token": ""}
        elif method == "StreamSynthesize":
            for audio in (b"\x01\x00\x02\x00", b"\x03\x00\x04\x00", b""):
                yield {
                    "chunk": {
                        "sample_rate": 24000,
                        "channels": 1,
                        "sample_format": "s16le",
                        "audio_base64": base64.b64encode(audio).decode(),
                    }
                }
        elif method == "GetAppPermission":
            decision = self.permissions.get((params["app_id"], params["capability"]))
            yield {} if decision is None else {"allowed": decision}
        elif method in (
            "EndSession",
            "CancelActiveRequest",
            "CancelRequest",
            "Prewarm",
            "SetAppPermission",
        ):
            yield {}
        else:
            raise AssertionError(method)


class Handler(socketserver.BaseRequestHandler):
    def handle(self):
        server = self.server
        assert isinstance(server, ModelDaemon)
        data = bytearray()
        while not data.endswith(b"\0"):
            chunk = self.request.recv(4096)
            if not chunk:
                return
            data.extend(chunk)
        call = json.loads(data[:-1])
        interface, method = call["method"].rsplit(".", 1)
        assert interface == (
            "aileron.Permissions"
            if method in ("SetAppPermission", "GetAppPermission")
            else "aileron.Inference"
        )
        assert bool(call.get("more")) == method.startswith("Stream")
        params = call["parameters"]
        server.calls[method].append(params)
        if server.method_to_stall_on_arrival == method:
            server.release.wait()
        paths = (
            [params["audio_path"]]
            if "audio_path" in params
            else params.get("media_paths", [])
        )
        for path in paths:
            with open(path, "rb") as media:
                server.media.append(
                    (media.read(), fcntl.fcntl(media, fcntl.F_GET_SEALS))
                )
        replies: list[dict[str, object]]
        decision: bool | None = True
        if server.prompt and method == "CreateSession":
            app_id, capability = params["app_id"], params["use_case"]
            decision = server.permissions.get((app_id, capability))
        if method == "SetAppPermission":
            server.permissions[(params["app_id"], params["capability"])] = params[
                "allowed"
            ]
        if decision is not True:
            replies = [
                {
                    "error": (
                        "aileron.Inference.PermissionPromptRequired"
                        if decision is None
                        else "aileron.Inference.PermissionDenied"
                    ),
                    "parameters": {"app_id": app_id, "capability": capability},
                }
            ]
        elif server.failure:
            replies = [server.failure]
        else:
            results = list(server.replies(method, params))
            replies = [
                {"parameters": result, "continues": index < len(results) - 1}
                for index, result in enumerate(results)
            ]
        for reply in replies:
            try:
                self.request.sendall(json.dumps(reply).encode() + b"\0")
            except (BrokenPipeError, ConnectionResetError):
                return
