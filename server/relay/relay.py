import asyncio
import base64
import binascii
import json
import logging
import os
import re
import secrets
from dataclasses import dataclass, field

from aiohttp import web


DEVICE_ID = re.compile(r"[a-z0-9][a-z0-9-]{0,63}\Z")
MAX_BODY = 16 * 1024 * 1024
MAX_FRAME = 24 * 1024 * 1024
MAX_PENDING = 32
FILE_CHUNK = 256 * 1024
FILE_CONCURRENCY = 2
HOP_HEADERS = {
    "connection", "keep-alive", "proxy-authenticate", "proxy-authorization",
    "te", "trailer", "transfer-encoding", "upgrade", "content-length",
}
DEVICES = web.AppKey("devices", dict)
FILE_DEVICES = web.AppKey("file_devices", dict)
TIMEOUT = web.AppKey("request_timeout", float)
FILE_TIMEOUT = web.AppKey("file_timeout", float)


@dataclass
class Device:
    socket: web.WebSocketResponse
    mode: str
    pending: dict = field(default_factory=dict)
    transfers: set = field(default_factory=set)


def json_reply(payload, status=200):
    return web.json_response(payload, status=status, headers={"Cache-Control": "no-store"})


def forwarded_headers(headers):
    excluded = HOP_HEADERS | {part.strip().lower() for part in headers.get("connection", "").split(",")}
    return {name.lower(): value for name, value in headers.items() if name.lower() not in excluded}


async def help_request(request):
    return json_reply({
        "service": "LS_KTool relay",
        "devices": "/devices",
        "device_connection": "/connect/{device_id}?mode=mcp|rpc",
        "requests": {
            "mcp": "/devices/{device_id}/mcp",
            "rpc": "/devices/{device_id}/api/rpc",
            "health": "/devices/{device_id}/health",
            "file": "/devices/{device_id}/files?path=<URL-encoded-absolute-path>",
        },
        "file_transfer": {
            "network_usage": {
                "public_internet": "Use the dedicated file channel through the public relay.",
                "lan": "Choose any suitable transfer method, such as the Base64 Shell templates over local RPC or existing LAN tools; the public relay is not required. The device's local HTTP port does not expose /files.",
            },
            "upload": "PUT the raw file body. Existing files are rejected unless overwrite=1 is supplied.",
            "download": "GET returns application/octet-stream. curl --output writes the response to a local file.",
            "format": "Any regular file, including empty and binary files; no Base64 and no shell commands.",
            "channel": "Separate persistent WebSocket per device; independent of MCP/RPC. Each device supports two concurrent transfers.",
            "chunk_bytes": FILE_CHUNK,
            "size_limit": "No fixed total file size limit. Device permissions, filesystem size and free space still apply.",
            "completion": "Uploads are staged beside the destination and published only on successful completion. An interrupted download must be retried; no automatic resume.",
            "device_to_device": "Stream GET from the sender into PUT on the receiver, using each device's own key and the sender's Content-Length. The server does not store the file. server/relay/copy_file.py implements this without loading the whole file into memory.",
            "key": "Use the selected device's startup Bearer key. It is verified by LS_KTool before opening any file.",
            "examples": {
                "upload": 'curl --fail --upload-file ./local.bin -H "Authorization: Bearer $LS_KEY" "$RELAY/devices/$DEVICE_ID/files?path=%2Fdata%2Flocal%2Ftmp%2Fremote.bin"',
                "download": 'curl --fail --output ./local.bin -H "Authorization: Bearer $LS_KEY" "$RELAY/devices/$DEVICE_ID/files?path=%2Fdata%2Flocal%2Ftmp%2Fremote.bin"',
            },
        },
        "authorization": "Authorization: Bearer <startup-key-from-device-log>",
        "key_owner": "LS_KTool generates and validates a fresh key on each startup. The relay does not validate or persist keys.",
        "rpc_help": "GET the selected device's /api/rpc with its startup key before sending POST requests.",
        "example": 'curl -H "Authorization: Bearer $LS_KEY" http://114.66.36.210:9494/devices/$DEVICE_ID/health',
        "mcp_config": {"type": "http", "url": "http://114.66.36.210:9494/devices/<device_id>/mcp", "headers": {"Authorization": "Bearer <startup-key>"}},
        "limits": {"body_bytes": MAX_BODY, "pending_per_device": MAX_PENDING, "request_timeout_seconds": request.app[TIMEOUT]},
        "warning": "Plain HTTP does not protect the key or request contents from network observers. Device IDs are routing labels, not authentication.",
    })


async def list_devices(request):
    return json_reply({"devices": [
        {"id": device_id, "mode": device.mode, "online": True,
         "url": f"/devices/{device_id}/{'mcp' if device.mode == 'mcp' else 'api/rpc'}",
         "health": f"/devices/{device_id}/health",
         "files_online": device_id in request.app[FILE_DEVICES],
         "files": f"/devices/{device_id}/files"}
        for device_id, device in sorted(request.app[DEVICES].items())
        if not device.socket.closed
    ]})


async def connect_device(request):
    device_id = request.match_info["device_id"]
    mode = request.query.get("mode")
    if not DEVICE_ID.fullmatch(device_id) or mode not in {"mcp", "rpc"}:
        return json_reply({"error": "Invalid device ID or mode"}, 400)
    if device_id in request.app[DEVICES]:
        return json_reply({"error": "Device ID is already connected"}, 409)
    socket = web.WebSocketResponse(heartbeat=20, max_msg_size=MAX_FRAME, compress=False)
    device = Device(socket, mode)
    request.app[DEVICES][device_id] = device
    try:
        await socket.prepare(request)
        async for message in socket:
            if message.type != web.WSMsgType.TEXT:
                continue
            try:
                response = json.loads(message.data)
                if not isinstance(response, dict) or not isinstance(response.get("id"), str):
                    raise ValueError("Invalid response envelope")
                future = device.pending.get(response["id"])
                if future is not None and not future.done():
                    future.set_result(response)
            except (ValueError, TypeError):
                await socket.close(code=1008, message=b"Invalid relay response")
                break
    finally:
        if request.app[DEVICES].get(device_id) is device:
            del request.app[DEVICES][device_id]
        for future in device.pending.values():
            if not future.done():
                future.set_exception(ConnectionError("Device disconnected"))
    return socket


async def connect_files(request):
    device_id = request.match_info["device_id"]
    if not DEVICE_ID.fullmatch(device_id):
        return json_reply({"error": "Invalid device ID"}, 400)
    if device_id in request.app[FILE_DEVICES]:
        return json_reply({"error": "File channel is already connected"}, 409)
    socket = web.WebSocketResponse(heartbeat=20, max_msg_size=FILE_CHUNK + 33, compress=False)
    device = Device(socket, "files")
    request.app[FILE_DEVICES][device_id] = device
    try:
        await socket.prepare(request)
        async for message in socket:
            try:
                if message.type == web.WSMsgType.BINARY:
                    if not 32 <= len(message.data) <= FILE_CHUNK + 32:
                        raise ValueError("Invalid binary frame")
                    request_id = message.data[:32].decode("ascii")
                    payload = message.data[32:]
                elif message.type == web.WSMsgType.TEXT:
                    payload = json.loads(message.data)
                    request_id = payload["id"]
                else:
                    continue
                if not isinstance(request_id, str) or not re.fullmatch(r"[a-f0-9]{32}", request_id):
                    raise ValueError("Invalid transfer ID")
                future = device.pending.get(request_id)
                if future is not None and not future.done():
                    future.set_result(payload)
            except (ValueError, TypeError, KeyError):
                await socket.close(code=1008, message=b"Invalid file response")
                break
    finally:
        if request.app[FILE_DEVICES].get(device_id) is device:
            del request.app[FILE_DEVICES][device_id]
        for future in device.pending.values():
            if not future.done():
                future.set_exception(ConnectionError("File channel disconnected"))
    return socket


async def file_exchange(device, request_id, payload, timeout):
    future = asyncio.get_running_loop().create_future()
    device.pending[request_id] = future
    try:
        async with asyncio.timeout(timeout):
            if isinstance(payload, bytes):
                await device.socket.send_bytes(request_id.encode("ascii") + payload)
            else:
                await device.socket.send_str(json.dumps({"id": request_id, **payload}, ensure_ascii=False))
            return await future
    finally:
        device.pending.pop(request_id, None)
        future.cancel()


def file_status(reply, expected=200):
    if not isinstance(reply, dict) or type(reply.get("status")) is not int:
        raise ValueError("Invalid file response")
    return reply["status"] == expected


async def transfer_file(request):
    device_id = request.match_info["device_id"]
    path = request.query.get("path", "")
    if not DEVICE_ID.fullmatch(device_id) or not path.startswith("/") or "\0" in path or len(path.encode("utf-8")) >= 4096:
        return json_reply({"error": "An absolute file path is required"}, 400)
    if request.query.get("overwrite", "0") not in {"0", "1"}:
        return json_reply({"error": "overwrite must be 0 or 1"}, 400)
    device = request.app[FILE_DEVICES].get(device_id)
    if device is None or device.socket.closed:
        return json_reply({"error": "Device file channel is offline"}, 503)
    if len(device.transfers) >= FILE_CONCURRENCY:
        logging.getLogger(__name__).warning("File transfer rejected: active transfers=%d", len(device.transfers))
        return json_reply({"error": "Device already has two active file transfers"}, 429)
    request_id = secrets.token_hex(16)
    device.transfers.add(request_id)
    stream = None
    timeout = request.app[FILE_TIMEOUT]
    transferred = 0
    stage = "open"
    try:
        reply = await file_exchange(device, request_id, {
            "op": "open", "method": request.method, "path": path,
            "authorization": request.headers.get("Authorization", ""),
            "overwrite": request.query.get("overwrite") == "1",
            "size": request.content_length if request.method == "PUT" else None,
        }, timeout)
        if not file_status(reply):
            status = reply["status"]
            logging.getLogger(__name__).warning("File open rejected by device: status=%s", status)
            if status not in {400, 401, 403, 404, 409, 413, 429, 500, 507}:
                raise ValueError("Invalid file status")
            return json_reply({"error": reply.get("error", "Device rejected file request")}, status)
        if request.method == "PUT":
            while True:
                stage = "upload-read"
                block = await asyncio.wait_for(request.content.read(FILE_CHUNK), timeout)
                if not block:
                    break
                stage = "upload-forward"
                reply = await file_exchange(device, request_id, block, timeout)
                if not file_status(reply):
                    logging.getLogger(__name__).warning("File write rejected by device: status=%s bytes=%d", reply.get("status"), transferred)
                    return json_reply({"error": reply.get("error", "Device write failed")}, 502)
                transferred += len(block)
                if reply.get("bytes") != transferred:
                    raise ValueError("File acknowledgement mismatch")
            stage = "upload-finish"
            reply = await file_exchange(device, request_id, {"op": "finish"}, timeout)
            if not file_status(reply, 201):
                logging.getLogger(__name__).warning("File publish rejected by device: status=%s bytes=%d", reply.get("status"), transferred)
                return json_reply({"error": reply.get("error", "Device could not publish file")}, 409 if reply.get("status") == 409 else 502)
            return json_reply({"ok": True, "bytes": transferred}, 201)
        size = reply.get("size")
        if type(size) is not int or not 0 <= size <= 0x7FFFFFFFFFFFFFFF:
            raise ValueError("Invalid file size")
        stream = web.StreamResponse(headers={"Content-Type": "application/octet-stream", "Content-Length": str(size), "Cache-Control": "no-store", "X-Content-Type-Options": "nosniff"})
        await stream.prepare(request)
        while transferred < size:
            stage = "download-read"
            block = await file_exchange(device, request_id, {"op": "read"}, timeout)
            if not isinstance(block, bytes) or not 0 < len(block) <= min(FILE_CHUNK, size - transferred):
                raise ValueError("Invalid download block")
            stage = "download-write"
            await asyncio.wait_for(stream.write(block), timeout)
            transferred += len(block)
        await stream.write_eof()
        return stream
    except (TimeoutError, ConnectionError, OSError, ValueError, TypeError, KeyError) as error:
        logging.getLogger(__name__).warning("File transfer interrupted: stage=%s bytes=%d error=%s", stage, transferred, type(error).__name__)
        if stream is not None and stream.prepared:
            stream.force_close()
            if request.transport is not None:
                request.transport.close()
            return stream
        return json_reply({"error": "File transfer interrupted or timed out; completion is unconfirmed"}, 502)
    finally:
        device.transfers.discard(request_id)
        if not device.socket.closed:
            try:
                await asyncio.wait_for(device.socket.send_json({"id": request_id, "op": "cancel"}), 2)
            except (TimeoutError, ConnectionError, OSError):
                pass


async def forward_request(request):
    device_id = request.match_info["device_id"]
    path = "/" + request.match_info["path"]
    if not DEVICE_ID.fullmatch(device_id) or path not in {"/mcp", "/api/rpc", "/health"}:
        return json_reply({"error": "Unknown device path"}, 404)
    device = request.app[DEVICES].get(device_id)
    if device is None or device.socket.closed:
        return json_reply({"error": "Device is offline"}, 503)
    if len(device.pending) >= MAX_PENDING:
        return json_reply({"error": "Device request queue is full"}, 429)
    request_id = secrets.token_hex(16)
    future = asyncio.get_running_loop().create_future()
    device.pending[request_id] = future
    try:
        async with asyncio.timeout(request.app[TIMEOUT]):
            body = await request.read()
            headers = forwarded_headers(request.headers)
            headers["host"] = "127.0.0.1:9494"
            await device.socket.send_json({
                "type": "request", "id": request_id, "method": request.method,
                "path": path, "headers": headers,
                "body": base64.b64encode(body).decode("ascii"),
            })
            response = await future
        status = response.get("status")
        headers = response.get("headers")
        if type(status) is not int or not 200 <= status <= 599 or not isinstance(headers, dict):
            raise ValueError("Invalid HTTP response")
        if any(not isinstance(name, str) or not isinstance(value, str) or "\r" in name + value or "\n" in name + value for name, value in headers.items()):
            raise ValueError("Invalid response headers")
        body = base64.b64decode(response["body"], validate=True)
        if len(body) > MAX_BODY:
            raise ValueError("Response is too large")
        headers = forwarded_headers(headers)
        headers["cache-control"] = "no-store"
        return web.Response(status=status, headers=headers, body=body)
    except TimeoutError:
        return json_reply({"error": "Device response timed out; the operation may still be running. Do not blindly retry mutating requests."}, 504)
    except (ConnectionError, OSError):
        return json_reply({"error": "Device disconnected; the operation may already have executed"}, 502)
    except (ValueError, TypeError, KeyError, binascii.Error):
        return json_reply({"error": "Invalid device response"}, 502)
    finally:
        device.pending.pop(request_id, None)
        future.cancel()


async def shutdown(app):
    devices = list(app[DEVICES].values()) + list(app[FILE_DEVICES].values())
    await asyncio.gather(*(device.socket.close(code=1001, message=b"Server shutdown") for device in devices))


def create_app(request_timeout=210.0, file_timeout=60.0):
    app = web.Application(client_max_size=MAX_BODY)
    app[DEVICES] = {}
    app[FILE_DEVICES] = {}
    app[TIMEOUT] = request_timeout
    app[FILE_TIMEOUT] = file_timeout
    app.router.add_get("/", help_request)
    app.router.add_get("/help", help_request)
    app.router.add_get("/devices", list_devices)
    app.router.add_get("/connect/{device_id}", connect_device)
    app.router.add_get("/connect/{device_id}/files", connect_files)
    app.router.add_route("GET", "/devices/{device_id}/files", transfer_file)
    app.router.add_route("PUT", "/devices/{device_id}/files", transfer_file)
    app.router.add_route("*", "/devices/{device_id}/{path:.*}", forward_request)
    app.on_shutdown.append(shutdown)
    return app


if __name__ == "__main__":
    web.run_app(create_app(), host=os.getenv("LS_RELAY_HOST", "0.0.0.0"), port=int(os.getenv("LS_RELAY_PORT", "9494")), access_log=None)