import asyncio
import base64
import io
import json
import unittest

from aiohttp.test_utils import AioHTTPTestCase

from copy_file import copy_file
from relay import create_app, DEVICES, FILE_CHUNK


class RelayTest(AioHTTPTestCase):
    async def get_application(self):
        return create_app(request_timeout=0.2)

    async def test_help_and_offline(self):
        response = await self.client.get("/")
        help_data = await response.json()
        self.assertIn("authorization", help_data)
        self.assertEqual(help_data["mcp_config"]["url"], "http://114.66.36.210:9494/devices/<device_id>/mcp")
        self.assertIn("http://114.66.36.210:9494/", help_data["example"])
        usage = help_data["file_transfer"]["network_usage"]
        self.assertIn("dedicated file channel", usage["public_internet"])
        self.assertIn("Choose any suitable transfer method", usage["lan"])
        self.assertIn("does not expose /files", usage["lan"])
        response = await self.client.get("/devices/missing/health")
        self.assertEqual(response.status, 503)

    async def test_device_routing_and_authorization_passthrough(self):
        first = await self.client.ws_connect("/connect/phone-a?mode=rpc")
        second = await self.client.ws_connect("/connect/phone-b?mode=mcp")
        response = await self.client.get("/devices")
        devices = (await response.json())["devices"]
        self.assertEqual([entry["id"] for entry in devices], ["phone-a", "phone-b"])
        self.assertNotIn("key", str(devices))
        request = asyncio.create_task(self.client.post("/devices/phone-a/api/rpc", data=b'{"op":"test"}', headers={"Authorization": "Bearer test-only-key"}))
        envelope = await first.receive_json()
        self.assertEqual(envelope["headers"]["authorization"], "Bearer test-only-key")
        self.assertEqual(envelope["path"], "/api/rpc")
        self.assertEqual(base64.b64decode(envelope["body"]), b'{"op":"test"}')
        await first.send_json({"id": envelope["id"], "status": 401, "headers": {"WWW-Authenticate": "Bearer"}, "body": base64.b64encode(b"denied").decode()})
        response = await request
        self.assertEqual(response.status, 401)
        self.assertEqual(response.headers["WWW-Authenticate"], "Bearer")
        self.assertEqual(await response.read(), b"denied")
        await first.close()
        await second.close()

    async def test_timeout_disconnect_and_duplicate(self):
        socket = await self.client.ws_connect("/connect/phone-a?mode=rpc")
        duplicate = await self.client.get("/connect/phone-a?mode=rpc")
        self.assertEqual(duplicate.status, 409)
        response = await self.client.get("/devices/phone-a/health")
        self.assertEqual(response.status, 504)
        await socket.receive_json()
        self.assertEqual(len(self.app[DEVICES]["phone-a"].pending), 0)
        request = asyncio.create_task(self.client.get("/devices/phone-a/health"))
        await socket.receive_json()
        await socket.close()
        response = await request
        self.assertEqual(response.status, 502)

    async def test_no_key_is_still_forwarded_to_device(self):
        socket = await self.client.ws_connect("/connect/phone-a?mode=rpc")
        request = asyncio.create_task(self.client.get("/devices/phone-a/health"))
        envelope = await socket.receive_json()
        self.assertNotIn("authorization", envelope["headers"])
        await socket.send_json({"id": envelope["id"], "status": 401, "headers": {}, "body": ""})
        self.assertEqual((await request).status, 401)
        await socket.close()

    async def test_mcp_headers_and_notification_response(self):
        socket = await self.client.ws_connect("/connect/phone-mcp?mode=mcp")
        request = asyncio.create_task(self.client.post(
            "/devices/phone-mcp/mcp",
            headers={"Authorization": "Bearer test-only-key", "MCP-Protocol-Version": "2025-06-18"},
            json={"jsonrpc": "2.0", "method": "notifications/initialized"},
        ))
        envelope = await socket.receive_json()
        self.assertEqual(envelope["path"], "/mcp")
        self.assertEqual(envelope["headers"]["mcp-protocol-version"], "2025-06-18")
        self.assertNotIn("origin", envelope["headers"])
        await socket.send_json({"id": envelope["id"], "status": 202, "headers": {}, "body": ""})
        response = await request
        self.assertEqual(response.status, 202)
        self.assertEqual(await response.read(), b"")
        await socket.close()

    async def test_raw_file_upload_and_download(self):
        socket = await self.client.ws_connect("/connect/phone-files/files")
        content = bytes(range(256)) * 66000
        path = "/devices/phone-files/files?path=%2Ftmp%2Fbinary.bin"
        request = asyncio.create_task(self.client.put(path, data=io.BytesIO(content), headers={"Authorization": "Bearer device-key"}))
        opened = await socket.receive_json()
        self.assertEqual(opened["authorization"], "Bearer device-key")
        self.assertEqual(opened["size"], len(content))
        await socket.send_json({"id": opened["id"], "status": 200})
        received = bytearray()
        while True:
            message = await socket.receive()
            if isinstance(message.data, str):
                self.assertEqual(json.loads(message.data)["op"], "finish")
                break
            self.assertLessEqual(len(message.data), FILE_CHUNK + 32)
            self.assertEqual(message.data[:32].decode(), opened["id"])
            received.extend(message.data[32:])
            await socket.send_json({"id": opened["id"], "status": 200, "bytes": len(received)})
        self.assertEqual(received, content)
        await socket.send_json({"id": opened["id"], "status": 201})
        response = await request
        self.assertEqual(response.status, 201)
        self.assertEqual((await response.json())["bytes"], len(content))
        self.assertEqual((await socket.receive_json())["op"], "cancel")
        request = asyncio.create_task(self.client.get(path))
        opened = await socket.receive_json()
        self.assertEqual(opened["authorization"], "")
        await socket.send_json({"id": opened["id"], "status": 200, "size": len(content)})
        response = await request
        reading = asyncio.create_task(response.read())
        for offset in range(0, len(content), FILE_CHUNK):
            self.assertEqual((await socket.receive_json())["op"], "read")
            await socket.send_bytes(opened["id"].encode() + content[offset:offset + FILE_CHUNK])
        self.assertEqual(await reading, content)
        await socket.close()

    async def test_file_auth_rejection_and_empty_upload(self):
        socket = await self.client.ws_connect("/connect/phone-files/files")
        path = "/devices/phone-files/files?path=/tmp/empty.bin"
        request = asyncio.create_task(self.client.put(path, data=b""))
        opened = await socket.receive_json()
        await socket.send_json({"id": opened["id"], "status": 401, "error": "Device key required"})
        self.assertEqual((await request).status, 401)
        await socket.receive_json()
        request = asyncio.create_task(self.client.put(path, data=b""))
        opened = await socket.receive_json()
        await socket.send_json({"id": opened["id"], "status": 200})
        self.assertEqual((await socket.receive_json())["op"], "finish")
        await socket.send_json({"id": opened["id"], "status": 201})
        response = await request
        self.assertEqual((await response.json())["bytes"], 0)
        await socket.close()

    async def test_copy_between_device_ids(self):
        sender = await self.client.ws_connect("/connect/sender/files")
        receiver = await self.client.ws_connect("/connect/receiver/files")
        content = bytes(range(256)) * 5000

        async def send_file():
            opened = await sender.receive_json()
            self.assertEqual(opened["authorization"], "Bearer sender-key")
            await sender.send_json({"id": opened["id"], "status": 200, "size": len(content)})
            for offset in range(0, len(content), FILE_CHUNK):
                self.assertEqual((await sender.receive_json())["op"], "read")
                await sender.send_bytes(opened["id"].encode() + content[offset:offset + FILE_CHUNK])

        async def receive_file():
            opened = await receiver.receive_json()
            self.assertEqual(opened["authorization"], "Bearer receiver-key")
            self.assertEqual(opened["size"], len(content))
            await receiver.send_json({"id": opened["id"], "status": 200})
            received = bytearray()
            while True:
                message = await receiver.receive()
                if isinstance(message.data, str):
                    self.assertEqual(json.loads(message.data)["op"], "finish")
                    break
                received.extend(message.data[32:])
                await receiver.send_json({"id": opened["id"], "status": 200, "bytes": len(received)})
            self.assertEqual(received, content)
            await receiver.send_json({"id": opened["id"], "status": 201})

        results = await asyncio.gather(
            send_file(), receive_file(),
            asyncio.to_thread(copy_file,
                str(self.client.make_url("/devices/sender/files?path=/tmp/source.bin")),
                str(self.client.make_url("/devices/receiver/files?path=/tmp/destination.bin")),
                "sender-key", "receiver-key"),
        )
        self.assertEqual(results[2], len(content))
        await sender.close()
        await receiver.close()


if __name__ == "__main__":
    unittest.main()