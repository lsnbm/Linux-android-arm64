import asyncio
import os
import re
import sys

import aiohttp
from aiohttp import web

from relay import create_app, DEVICES


DIRECTORY = "/data/local/tmp/ls_relay_test_20270101"
BINARY = DIRECTORY + "/LS_KTool"
DEVICE_ID = "relay-integration-test"


async def adb(serial, *arguments):
    process = await asyncio.create_subprocess_exec("adb", "-s", serial, *arguments, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE)
    output, errors = await process.communicate()
    if process.returncode:
        raise RuntimeError("ADB command failed: " + errors.decode(errors="replace"))
    return output.decode("utf-8", errors="replace")


async def root(serial, command):
    return await adb(serial, "shell", "su -c '" + command + "'")


async def stop_device(serial):
    for process_id in (await root(serial, "pidof LS_KTool || true")).split():
        command = await root(serial, f"cat /proc/{int(process_id)}/cmdline 2>/dev/null || true")
        if command.split("\0")[0] == BINARY:
            await root(serial, f"kill {int(process_id)}")


async def wait_connected(app, relay_url, connected=True):
    async with asyncio.timeout(45), aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=10)) as client:
        while True:
            if app is not None:
                online = DEVICE_ID in app[DEVICES]
            else:
                async with client.get(relay_url + "/devices") as response:
                    response.raise_for_status()
                    online = any(device["id"] == DEVICE_ID for device in (await response.json())["devices"])
            if online == connected:
                return
            await asyncio.sleep(0.1)


async def start_device(serial, app, relay_url):
    await root(serial, f"cd {DIRECTORY}; export LS_RELAY_URL={relay_url} LS_DEVICE_ID={DEVICE_ID}; printf 5 | {BINARY}")
    await wait_connected(app, relay_url)
    text = await root(serial, f"cat {DIRECTORY}/log.txt")
    match = re.search(r"Authorization: Bearer ([a-f0-9]{64})", text)
    if match is None:
        raise RuntimeError("Device did not produce a startup key")
    return match[1]


async def verify(serial, binary, relay_url=None):
    app = None
    runner = None
    if relay_url is None:
        relay_url = "http://127.0.0.1:19494"
        app = create_app()
        runner = web.AppRunner(app, access_log=None)
        await runner.setup()
        await web.TCPSite(runner, "127.0.0.1", 19494).start()
    elif not re.fullmatch(r"http://[A-Za-z0-9.-]+:[0-9]{1,5}", relay_url):
        raise ValueError("Expected an HTTP host and port without a path")
    installed_reverse = False
    owns_test_instance = False
    try:
        listeners = await root(serial, "ss -lnt | grep :9494 || true")
        if listeners.strip():
            raise RuntimeError("Device port 9494 is already occupied; existing service was not changed")
        if app is not None:
            mappings = await adb(serial, "reverse", "--list")
            if "tcp:19494" in mappings:
                raise RuntimeError("ADB reverse port 19494 is already in use")
            await adb(serial, "reverse", "tcp:19494", "tcp:19494")
            installed_reverse = True
        await root(serial, f"mkdir -p {DIRECTORY}")
        temporary = "/data/local/tmp/ls_relay_upload_20270101"
        await adb(serial, "push", os.path.abspath(binary), temporary)
        await root(serial, f"cp {temporary} {BINARY} && chmod 755 {BINARY} && rm {temporary}")
        owns_test_instance = True
        key = await start_device(serial, app, relay_url)
        base = f"{relay_url}/devices/{DEVICE_ID}"
        async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=20)) as client:
            for headers in ({}, {"Authorization": "Bearer invalid"}):
                async with client.get(base + "/health", headers=headers) as response:
                    assert response.status == 401, "Missing or wrong key was not rejected"
            headers = {"Authorization": "Bearer " + key}
            async with client.get(base + "/health", headers=headers) as response:
                assert response.status == 200, "Authorized health failed"
                assert (await response.json())["ok"]
            async with client.get(base + "/api/rpc", headers=headers) as response:
                assert response.status == 200
                assert "shell.execute" in (await response.json())["operations"]
            async with client.post(base + "/api/rpc", headers=headers, json={"operation": "shell.execute", "params": {"command": "printf relay-ok"}}) as response:
                result = await response.json()
                assert response.status == 200 and result["ok"]
                assert result["data"]["stdout"] == "relay-ok", "RPC response body mismatch"
            print("Android relay: missing/wrong key 401, authorized health/help/RPC: PASS")
            if app is not None:
                await app[DEVICES][DEVICE_ID].socket.close()
                await wait_connected(app, relay_url)
                async with client.get(base + "/health", headers=headers) as response:
                    assert response.status == 200, "Automatic reconnection failed"
                print("Android relay: automatic reconnection preserves current startup key: PASS")
            await stop_device(serial)
            await wait_connected(app, relay_url, connected=False)
            next_key = await start_device(serial, app, relay_url)
            assert next_key != key, "Startup key was reused"
            async with client.get(base + "/health", headers=headers) as response:
                assert response.status == 401, "Previous startup key remained valid"
            async with client.get(base + "/health", headers={"Authorization": "Bearer " + next_key}) as response:
                assert response.status == 200
            print("Android relay: restart rotates the key and rejects the previous key: PASS")
    finally:
        if owns_test_instance:
            await stop_device(serial)
        if installed_reverse:
            await adb(serial, "reverse", "--remove", "tcp:19494")
        if runner is not None:
            await runner.cleanup()


if __name__ == "__main__":
    asyncio.run(verify(sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else None))